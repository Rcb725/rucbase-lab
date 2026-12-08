// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/config.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "executor_utils.h"
#include "record/rm_defs.h"
#include "record/rm_file_handle.h"
#include "record/rm_scan.h"
#include "system/sm_manager.h"
#include "system/sm_meta.h"

class SeqScanExecutor : public AbstractExecutor {
private:
    std::string tab_name_;              // 表的名称
    std::vector<Condition> conds_;      // scan的条件
    RmFileHandle* fh_;                  // 表的数据文件句柄
    std::vector<ColMeta> cols_;         // scan后生成的记录的字段
    size_t len_;                        // scan后生成的每条记录的长度
    std::vector<Condition> fed_conds_;  // 同conds_，两个字段相同

    Rid rid_{.page_no = INVALID_PAGE_ID, .slot_no = -1};
    std::unique_ptr<RecScan> scan_;  // table_iterator

    SmManager* sm_manager_;

    void find_next_match() {
        while (scan_ != nullptr && !scan_->is_end()) {
            const Rid current_rid = scan_->rid();
            auto record = fh_->get_record(current_rid, context_);
            if (executor_utils::conditions_hold(record->data, cols_, fed_conds_)) {
                rid_ = current_rid;
                return;
            }
            scan_->next();
        }
        rid_ = {.page_no = INVALID_PAGE_ID, .slot_no = -1};
    }

public:
    SeqScanExecutor(SmManager* sm_manager, std::string tab_name, std::vector<Condition> conds, Context* context) {
        sm_manager_ = sm_manager;
        tab_name_ = std::move(tab_name);
        conds_ = std::move(conds);
        TabMeta& tab = sm_manager_->db_.get_table(tab_name_);
        fh_ = sm_manager_->fhs_.at(tab_name_).get();
        cols_ = tab.cols;
        len_ = cols_.back().offset + cols_.back().len;

        context_ = context;

        fed_conds_ = conds_;
    }

    /**
     * @brief 构建表迭代器scan_,并开始迭代扫描,直到扫描到第一个满足谓词条件的元组停止,并赋值给rid_
     *
     */
    void begin_tuple() override {
        scan_ = std::make_unique<RmScan>(fh_);
        find_next_match();
    }

    /**
     * @brief 从当前scan_指向的记录开始迭代扫描,直到扫描到第一个满足谓词条件的元组停止,并赋值给rid_
     *
     */
    void next_tuple() override {
        if (scan_ == nullptr || scan_->is_end()) {
            return;
        }
        scan_->next();
        find_next_match();
    }

    /**
     * @brief 返回下一个满足扫描条件的记录
     *
     * @return std::unique_ptr<RmRecord>
     */
    std::unique_ptr<RmRecord> next() override {
        if (is_end()) {
            throw InternalError("SeqScanExecutor::next called after the end");
        }
        return fh_->get_record(rid_, context_);
    }

    size_t tuple_len() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    bool is_end() const override { return scan_ == nullptr || scan_->is_end(); }

    ColMeta get_col_offset(const TabCol& target) override { return *get_col(cols_, target); }

    Rid& rid() override { return rid_; }
};
