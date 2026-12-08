// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/context.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "index/b_plus_tree.h"
#include "index/index_manager.h"
#include "record/rm_defs.h"
#include "record/rm_file_handle.h"
#include "system/sm_manager.h"
#include "system/sm_meta.h"

class UpdateExecutor : public AbstractExecutor {
private:
    TabMeta tab_;
    std::vector<Condition> conds_;
    RmFileHandle* fh_;
    std::vector<Rid> rids_;
    std::string tab_name_;
    std::vector<SetClause> set_clauses_;
    SmManager* sm_manager_;

public:
    UpdateExecutor(SmManager* sm_manager,
                   const std::string& tab_name,
                   std::vector<SetClause> set_clauses,
                   std::vector<Condition> conds,
                   std::vector<Rid> rids,
                   Context* context) {
        sm_manager_ = sm_manager;
        tab_name_ = tab_name;
        set_clauses_ = std::move(set_clauses);
        tab_ = sm_manager_->db_.get_table(tab_name);
        fh_ = sm_manager_->fhs_.at(tab_name).get();
        conds_ = std::move(conds);
        rids_ = std::move(rids);
        context_ = context;
    }
    /**
     * @brief 按 rids_ 逐条更新记录，并维护表上的全部索引。
     * @throws DuplicateKeyError 新值与某个唯一索引中已有的 key 冲突。抛出前，发生冲突的这一行
     *         （记录本身以及它在所有索引中的项）必须恢复原状。
     * @note 把一行的唯一键更新为它原来的值不算冲突。
     */
    std::unique_ptr<RmRecord> next() override {
        struct IndexChange {
            const IndexMeta* index;
            BPlusTree* handle;
            std::vector<char> old_key;
            std::vector<char> new_key;
        };

        Transaction* transaction = context_ == nullptr ? nullptr : context_->transaction();
        for (const Rid& rid : rids_) {
            std::unique_ptr<RmRecord> old_record = fh_->get_record(rid, context_);
            RmRecord new_record(*old_record);

            for (auto& clause : set_clauses_) {
                auto column = tab_.get_col(clause.lhs.col_name);
                if (column->type != clause.rhs.type) {
                    throw IncompatibleTypeError(coltype2str(column->type), coltype2str(clause.rhs.type));
                }
                if (!clause.rhs.raw) {
                    clause.rhs.init_raw(column->len);
                } else if (clause.rhs.raw->size != column->len) {
                    throw InternalError("update value raw size does not match column length");
                }
                std::memcpy(new_record.data + column->offset, clause.rhs.raw->data, column->len);
            }

            std::vector<IndexChange> changes;
            changes.reserve(tab_.indexes.size());
            for (const auto& index : tab_.indexes) {
                const std::string index_name = sm_manager_->get_index_manager()->make_index_name(tab_name_, index.cols);
                BPlusTree* handle = sm_manager_->indexes_.at(index_name).get();
                auto old_key = index.make_key(old_record->data);
                auto new_key = index.make_key(new_record.data);
                if (old_key == new_key) {
                    continue;
                }
                if (index.unique) {
                    std::vector<Rid> existing;
                    if (handle->get_value(new_key.data(), &existing, transaction) && !existing.empty()) {
                        throw DuplicateKeyError();
                    }
                }
                changes.push_back({.index = &index,
                                   .handle = handle,
                                   .old_key = std::move(old_key),
                                   .new_key = std::move(new_key)});
            }

            std::vector<IndexChange*> deleted;
            try {
                for (auto& change : changes) {
                    change.handle->delete_entry(change.old_key.data(), rid, transaction);
                    deleted.push_back(&change);
                }
                fh_->update_record(rid, new_record.data, context_);
            } catch (...) {
                for (auto position = deleted.rbegin(); position != deleted.rend(); ++position) {
                    (*position)->handle->insert_entry((*position)->old_key.data(), rid, transaction);
                }
                throw;
            }

            std::vector<IndexChange*> inserted;
            try {
                for (auto& change : changes) {
                    change.handle->insert_entry(change.new_key.data(), rid, transaction);
                    inserted.push_back(&change);
                }
            } catch (...) {
                for (auto position = inserted.rbegin(); position != inserted.rend(); ++position) {
                    (*position)->handle->delete_entry((*position)->new_key.data(), rid, transaction);
                }
                fh_->update_record(rid, old_record->data, context_);
                for (auto& change : changes) {
                    change.handle->insert_entry(change.old_key.data(), rid, transaction);
                }
                throw;
            }
        }
        return nullptr;
    }

    Rid& rid() override { return abstract_rid_; }
};
