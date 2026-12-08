// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "executor_utils.h"
#include "record/rm_defs.h"
#include "system/sm_meta.h"

/**
 * @brief 按单个字段对子算子的输出排序。
 *
 * 用于 ORDER BY，也作为排序归并连接两侧的输入。输出记录的字段布局与子算子完全相同。
 * 框架只支持单个排序键；如需多键排序，可自行扩展数据结构。
 */
class SortExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> prev_;  // 子算子
    ColMeta sort_col_;                        // 排序字段在子算子输出记录中的位置和类型
    bool is_desc_;                            // 是否降序
    // 提示：排序算子需要先读完子算子的全部输出，再按顺序返回。
    // 请自行添加保存记录和迭代位置所需的成员。
    std::vector<std::unique_ptr<RmRecord>> records_;
    size_t position_ = 0;

public:
    SortExecutor(std::unique_ptr<AbstractExecutor> prev, const TabCol& sel_cols, bool is_desc) {
        prev_ = std::move(prev);
        sort_col_ = *get_col(prev_->cols(), sel_cols);
        is_desc_ = is_desc;
    }

    void begin_tuple() override {
        records_.clear();
        position_ = 0;
        prev_->begin_tuple();
        while (!prev_->is_end()) {
            records_.push_back(prev_->next());
            prev_->next_tuple();
        }

        std::stable_sort(records_.begin(), records_.end(), [&](const auto& lhs, const auto& rhs) {
            const int comparison = executor_utils::compare_fields(lhs->data + sort_col_.offset, sort_col_.len,
                                                                  sort_col_.type, rhs->data + sort_col_.offset,
                                                                  sort_col_.len);
            return is_desc_ ? comparison > 0 : comparison < 0;
        });
    }

    void next_tuple() override {
        if (position_ < records_.size()) {
            ++position_;
        }
    }

    std::unique_ptr<RmRecord> next() override {
        if (is_end()) {
            throw InternalError("SortExecutor::next called after the end");
        }
        return std::make_unique<RmRecord>(*records_[position_]);
    }

    bool is_end() const override { return position_ >= records_.size(); }

    size_t tuple_len() const override { return prev_->tuple_len(); }

    const std::vector<ColMeta>& cols() const override { return prev_->cols(); }

    ColMeta get_col_offset(const TabCol& target) override { return *get_col(cols(), target); }

    Rid& rid() override { return abstract_rid_; }
};
