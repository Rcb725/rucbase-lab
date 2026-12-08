// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "sm_manager.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <ranges>
#include <sstream>
#include <system_error>
#include <utility>

#include <unistd.h>

#include "common/context.h"
#include "common/wire_result.h"
#include "index/index_manager.h"
#include "record/rm_manager.h"
#include "record/rm_scan.h"
#include "storage/buffer_pool_manager.h"
#include "storage/disk_manager.h"

namespace {

namespace fs = std::filesystem;

/**
 * @brief 将数据库名约束为当前目录下的单个路径分量。
 * @throws RMDBError 名称为空、包含父目录或包含路径分隔符。
 */
fs::path database_path(const std::string& db_name) {
    fs::path path(db_name);
    if (path.empty() || path != path.filename() || path == "." || path == "..") {
        throw RMDBError("Invalid database name: " + db_name);
    }
    return path;
}

/**
 * @brief 序列化后再覆盖元数据文件，避免序列化失败时提前清空旧文件。
 * @throws InternalError 序列化、打开或写入失败。
 */
void write_meta_file(const fs::path& path, const DbMeta& db) {
    std::ostringstream serialized;
    serialized << db;
    if (!serialized) {
        throw InternalError("cannot serialize database metadata");
    }

    std::ofstream output(path, std::ios::out | std::ios::trunc);
    if (!output) {
        throw InternalError("cannot open database metadata: " + path.string());
    }
    output << serialized.str();
    output.flush();
    if (!output) {
        throw InternalError("cannot write database metadata: " + path.string());
    }
}

/**
 * @brief 将系统命令的字符串结果转换成统一的 WireResultSet。
 * @throws InternalError 上下文为空、行列不匹配或结果超过教学版缓存上限。
 */
void set_string_result(Context* context,
                       std::vector<std::string> column_names,
                       std::vector<std::vector<std::string>> row_values) {
    if (context == nullptr) {
        throw InternalError("utility result requires a request context");
    }

    std::vector<WireResultColumn> columns;
    columns.reserve(column_names.size());
    for (auto& name : column_names) {
        columns.push_back({.name = std::move(name), .type = TYPE_STRING});
    }
    context->result().set_columns(std::move(columns));

    for (auto& values : row_values) {
        std::vector<WireResultCell> row;
        row.reserve(values.size());
        for (auto& value : values) {
            row.push_back({.type = TYPE_STRING, .str_val = std::move(value)});
        }
        context->result().add_row(std::move(row));
    }
}

}  // namespace

bool SmManager::is_dir(const std::string& db_name) const { return fs::is_directory(database_path(db_name)); }

void SmManager::create_db(const std::string& db_name) const {
    const fs::path db_path = database_path(db_name);
    if (fs::exists(db_path)) {
        throw DatabaseExistsError(db_name);
    }

    if (!fs::create_directory(db_path)) {
        throw DatabaseExistsError(db_name);
    }

    try {
        DbMeta new_db;
        new_db.name_ = db_name;
        write_meta_file(db_path / DB_META_NAME, new_db);
        disk_manager_->create_file((db_path / LOG_FILE_NAME).string());
    } catch (...) {
        // 只回滚本次刚创建的目录，不触碰任何既有路径。
        std::error_code ignored;
        fs::remove_all(db_path, ignored);
        throw;
    }
}

void SmManager::drop_db(const std::string& db_name) {
    const fs::path db_path = database_path(db_name);
    if (!fs::is_directory(db_path) || !fs::is_regular_file(db_path / DB_META_NAME)) {
        throw DatabaseNotFoundError(db_name);
    }
    if (db_.name_ == db_name) {
        throw InternalError("cannot drop an open database: " + db_name);
    }
    if (fs::remove_all(db_path) == 0) {
        throw DatabaseNotFoundError(db_name);
    }
}

void SmManager::open_db(const std::string& db_name) {
    if (!db_.name_.empty() || !fhs_.empty() || !indexes_.empty()) {
        throw InternalError("a database is already open: " + db_.name_);
    }

    const fs::path db_path = database_path(db_name);
    if (!fs::is_directory(db_path) || !fs::is_regular_file(db_path / DB_META_NAME)) {
        throw DatabaseNotFoundError(db_name);
    }

    const fs::path parent_path = fs::current_path();
    DbMeta loaded_db;
    std::unordered_map<std::string, std::unique_ptr<RmFileHandle>> loaded_handles;
    std::unordered_map<std::string, std::unique_ptr<BPlusTree>> loaded_indexes;

    try {
        fs::current_path(db_path);

        std::ifstream input(DB_META_NAME);
        if (!input) {
            throw InternalError("cannot open database metadata: " + std::string(DB_META_NAME));
        }
        input >> loaded_db;
        if (!input || loaded_db.name_ != db_name) {
            throw InternalError("database metadata does not match directory: " + db_name);
        }

        for (const auto& [tab_name, tab] : loaded_db.tabs_) {
            loaded_handles.emplace(tab_name, rm_manager_->open_file(tab.name));
        }
        for (const auto& [tab_name, tab] : loaded_db.tabs_) {
            for (const auto& index : tab.indexes) {
                const std::string index_name = index_manager_->make_index_name(tab.name, index.cols);
                loaded_indexes.emplace(index_name, index_manager_->open_index(tab.name, index.cols));
            }
        }
    } catch (...) {
        for (const auto& [_, index] : loaded_indexes) {
            try {
                index_manager_->close_index(index.get());
            } catch (...) {
            }
        }
        for (const auto& [_, handle] : loaded_handles) {
            try {
                rm_manager_->close_file(handle.get());
            } catch (...) {
            }
        }
        fs::current_path(parent_path);
        throw;
    }

    db_ = std::move(loaded_db);
    fhs_ = std::move(loaded_handles);
    indexes_ = std::move(loaded_indexes);
}

void SmManager::flush_meta() const { write_meta_file(DB_META_NAME, db_); }

void SmManager::show_database(Context* context) const { set_string_result(context, {"Database"}, {{db_.name_}}); }

void SmManager::close_db() {
    if (db_.name_.empty()) {
        throw InternalError("no database is open");
    }

    flush_meta();
    for (const auto& [_, index] : indexes_) {
        index_manager_->close_index(index.get());
    }
    for (const auto& [_, handle] : fhs_) {
        rm_manager_->close_file(handle.get());
    }

    indexes_.clear();
    fhs_.clear();
    db_ = DbMeta{};
    fs::current_path("..");
}

void SmManager::show_tables(Context* context) {
    std::vector<std::vector<std::string>> rows;
    rows.reserve(db_.tabs_.size());
    // C++20：`map | std::views::values` 只遍历 value（表元数据），不关心 key。
    // 等价于 for (const auto& [name, tab] : db_.tabs_) { ... 使用 tab ... }
    for (const auto& tab : db_.tabs_ | std::views::values) {
        rows.push_back({tab.name});
    }
    set_string_result(context, {"Tables"}, std::move(rows));
}

void SmManager::desc_table(const std::string& tab_name, Context* context) {
    const TabMeta& tab = db_.get_table(tab_name);

    std::vector<std::vector<std::string>> rows;
    rows.reserve(tab.cols.size());
    for (const auto& col : tab.cols) {
        rows.push_back({col.name, coltype2str(col.type), col.index ? "YES" : "NO"});
    }
    set_string_result(context, {"Field", "Type", "Index"}, std::move(rows));
}

void SmManager::create_table(const std::string& tab_name, const std::vector<ColDef>& col_defs, Context* context) {
    if (db_.is_table(tab_name)) {
        throw TableExistsError(tab_name);
    }
    // C++20：unordered_map::contains，避免 find/end 比较。
    if (fhs_.contains(tab_name)) {
        throw InternalError("Record handle already exists: " + tab_name);
    }
    if (col_defs.empty()) {
        throw InvalidRecordSizeError(0);
    }

    std::vector<std::string> col_names;
    col_names.reserve(col_defs.size());
    int record_size = 0;
    // C++17 结构化绑定：ColDef 是聚合类型，可拆成 name/type/len。
    // 等价于 for (const auto& col_def : col_defs) { 使用 col_def.name 等 }
    for (const auto& [name, type, len] : col_defs) {
        // C++20 ranges::find：直接对容器查找，无需 begin()/end()。
        if (std::ranges::find(col_names, name) != col_names.end()) {
            throw ColumnExistsError(name);
        }
        col_names.push_back(name);

        const bool fixed_length_mismatch = (type == TYPE_INT && len != static_cast<int>(sizeof(int))) ||
                                           (type == TYPE_FLOAT && len != static_cast<int>(sizeof(float)));
        if (len <= 0 || fixed_length_mismatch) {
            throw InvalidColLengthError(len);
        }
        if (len > RM_MAX_RECORD_SIZE) {
            throw InvalidRecordSizeError(len);
        }
        const int next_record_size = record_size + len;
        if (next_record_size > RM_MAX_RECORD_SIZE) {
            throw InvalidRecordSizeError(next_record_size);
        }
        record_size = next_record_size;
    }

    // 字段按声明顺序连续存放，offset 是字段在一条记录中的起始位置。
    int curr_offset = 0;
    TabMeta tab;
    tab.name = tab_name;
    tab.cols.reserve(col_defs.size());
    // 同上：结构化绑定展开 ColDef 的三个成员。
    for (const auto& [name, type, len] : col_defs) {
        ColMeta col;
        col.tab_name = tab_name;
        col.name = name;
        col.type = type;
        col.len = len;
        col.offset = curr_offset;
        curr_offset += len;
        tab.cols.push_back(std::move(col));
    }

    // 先构造候选目录，只有文件句柄和 db.meta 都准备成功后才替换当前目录。
    DbMeta next_db = db_;
    next_db.tabs_[tab_name] = tab;
    rm_manager_->create_file(tab_name, record_size);

    try {
        fhs_.emplace(tab_name, rm_manager_->open_file(tab_name));
        write_meta_file(DB_META_NAME, next_db);
        db_ = std::move(next_db);
    } catch (...) {
        // 只清理本次建表产生的句柄和文件，再保留原目录供调用者继续使用。
        if (auto handle = fhs_.find(tab_name); handle != fhs_.end()) {
            rm_manager_->close_file(handle->second.get());
            fhs_.erase(handle);
        }
        rm_manager_->destroy_file(tab_name);
        throw;
    }
}

void SmManager::drop_table(const std::string& tab_name, Context* context) {
    (void)context;
    if (!db_.is_table(tab_name)) {
        throw TableNotFoundError(tab_name);
    }

    const auto handle = fhs_.find(tab_name);
    if (handle == fhs_.end()) {
        throw InternalError("record handle not found for table: " + tab_name);
    }

    const TabMeta& tab = db_.get_table(tab_name);
    for (const auto& index : tab.indexes) {
        const std::string index_name = index_manager_->make_index_name(tab_name, index.cols);
        const auto index_handle = indexes_.find(index_name);
        if (index_handle == indexes_.end()) {
            throw InternalError("index handle not found: " + index_name);
        }
        index_manager_->close_index(index_handle->second.get());
        indexes_.erase(index_handle);
        index_manager_->destroy_index(tab_name, index.cols);
    }

    rm_manager_->close_file(handle->second.get());
    fhs_.erase(handle);
    rm_manager_->destroy_file(tab_name);

    DbMeta next_db = db_;
    next_db.tabs_.erase(tab_name);
    write_meta_file(DB_META_NAME, next_db);
    db_ = std::move(next_db);
}

void SmManager::create_index(const std::string& tab_name,
                             const std::vector<std::string>& col_names,
                             bool unique,
                             Context* context) {
    const TabMeta& tab = db_.get_table(tab_name);
    if (col_names.empty() || tab.is_index(col_names)) {
        throw IndexExistsError(tab_name, col_names);
    }

    std::vector<ColMeta> columns;
    columns.reserve(col_names.size());
    for (const auto& col_name : col_names) {
        const auto column = tab.get_col(col_name);
        if (std::ranges::find_if(columns, [&](const ColMeta& col) { return col.name == col_name; }) != columns.end()) {
            throw ColumnExistsError(col_name);
        }
        columns.push_back(*column);
    }

    const IndexMeta index = IndexMeta::make(tab_name, std::move(columns), unique);
    const std::string index_name = index_manager_->make_index_name(tab_name, index.cols);
    if (index_manager_->exists(tab_name, index.cols)) {
        throw IndexExistsError(tab_name, col_names);
    }

    std::unique_ptr<BPlusTree> index_handle;
    try {
        index_manager_->create_index(index);
        index_handle = index_manager_->open_index(tab_name, index.cols);

        Transaction* transaction = context == nullptr ? nullptr : context->transaction();
        RmFileHandle* file_handle = fhs_.at(tab_name).get();
        for (RmScan scan(file_handle); !scan.is_end(); scan.next()) {
            auto record = file_handle->get_record(scan.rid(), context);
            const auto key = index.make_key(record->data);
            index_handle->insert_entry(key.data(), scan.rid(), transaction);
        }

        DbMeta next_db = db_;
        TabMeta& next_tab = next_db.tabs_.at(tab_name);
        next_tab.indexes.push_back(index);
        for (auto& column : next_tab.cols) {
            if (std::ranges::find(col_names, column.name) != col_names.end()) {
                column.index = true;
            }
        }
        indexes_.emplace(index_name, std::move(index_handle));
        write_meta_file(DB_META_NAME, next_db);
        db_ = std::move(next_db);
    } catch (...) {
        if (auto created = indexes_.find(index_name); created != indexes_.end()) {
            try {
                index_manager_->close_index(created->second.get());
            } catch (...) {
            }
            indexes_.erase(created);
        } else if (index_handle) {
            try {
                index_manager_->close_index(index_handle.get());
            } catch (...) {
            }
        }
        try {
            if (index_manager_->exists(tab_name, index.cols)) {
                index_manager_->destroy_index(tab_name, index.cols);
            }
        } catch (...) {
        }
        throw;
    }
}

void SmManager::drop_index(const std::string& tab_name, const std::vector<std::string>& col_names, Context* context) {
    const TabMeta& tab = db_.get_table(tab_name);
    const IndexMeta& index = *tab.get_index_meta(col_names);
    drop_index(tab_name, index.cols, context);
}

void SmManager::drop_index(const std::string& tab_name, const std::vector<ColMeta>& cols, Context* context) {
    (void)context;
    const TabMeta& tab = db_.get_table(tab_name);
    std::vector<std::string> names;
    names.reserve(cols.size());
    for (const auto& col : cols) {
        names.push_back(col.name);
    }
    (void)tab.get_index_meta(names);

    const std::string index_name = index_manager_->make_index_name(tab_name, cols);
    const auto index_handle = indexes_.find(index_name);
    if (index_handle == indexes_.end()) {
        throw IndexNotFoundError(tab_name, names);
    }

    index_manager_->close_index(index_handle->second.get());
    indexes_.erase(index_handle);
    index_manager_->destroy_index(tab_name, cols);

    DbMeta next_db = db_;
    TabMeta& next_tab = next_db.tabs_.at(tab_name);
    const auto position = std::ranges::find_if(next_tab.indexes, [&](const IndexMeta& index) {
        return index.cols.size() == cols.size() &&
               std::ranges::equal(index.cols, cols, [](const ColMeta& lhs, const ColMeta& rhs) {
                   return lhs.name == rhs.name;
               });
    });
    if (position == next_tab.indexes.end()) {
        throw IndexNotFoundError(tab_name, names);
    }
    next_tab.indexes.erase(position);
    for (auto& column : next_tab.cols) {
        column.index = false;
    }
    for (const auto& index : next_tab.indexes) {
        for (const auto& index_column : index.cols) {
            next_tab.get_col(index_column.name)->index = true;
        }
    }
    write_meta_file(DB_META_NAME, next_db);
    db_ = std::move(next_db);
}
