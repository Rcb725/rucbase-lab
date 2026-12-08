// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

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

class NestedLoopJoinExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> left_;   // 左儿子节点（需要join的表）
    std::unique_ptr<AbstractExecutor> right_;  // 右儿子节点（需要join的表）
    size_t len_;                               // join后获得的每条记录的长度
    std::vector<ColMeta> cols_;                // join后获得的记录的字段

    std::vector<Condition> fed_conds_;             // join条件
    std::vector<std::unique_ptr<RmRecord>> right_rows_;  // 右孩子只扫描一次，供每条左记录复用
    std::unique_ptr<RmRecord> current_left_;
    size_t right_position_ = 0;
    bool is_end_ = true;

    /** @brief 在右孩子缓存中寻找下一条满足全部连接条件的组合。 */
    void find_next_match() {
        while (current_left_ != nullptr) {
            while (right_position_ < right_rows_.size()) {
                const RmRecord& right_record = *right_rows_[right_position_];
                RmRecord joined(static_cast<int>(len_));
                std::memcpy(joined.data, current_left_->data, left_->tuple_len());
                std::memcpy(joined.data + left_->tuple_len(), right_record.data, right_->tuple_len());
                if (executor_utils::conditions_hold(joined.data, cols_, fed_conds_)) {
                    is_end_ = false;
                    return;
                }
                ++right_position_;
            }

            if (left_->is_end()) {
                current_left_.reset();
                break;
            }
            left_->next_tuple();
            if (left_->is_end()) {
                current_left_.reset();
                break;
            }
            current_left_ = left_->next();
            right_position_ = 0;
        }
        is_end_ = true;
    }

public:
    NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left,
                           std::unique_ptr<AbstractExecutor> right,
                           std::vector<Condition> conds) {
        left_ = std::move(left);
        right_ = std::move(right);
        len_ = left_->tuple_len() + right_->tuple_len();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto& col : right_cols) {
            col.offset += static_cast<int>(left_->tuple_len());
        }

        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());
        fed_conds_ = std::move(conds);
    }

    void begin_tuple() override {
        right_rows_.clear();
        right_position_ = 0;
        current_left_.reset();
        is_end_ = true;

        left_->begin_tuple();
        right_->begin_tuple();
        while (!right_->is_end()) {
            right_rows_.push_back(right_->next());
            right_->next_tuple();
        }
        if (left_->is_end()) {
            return;
        }
        current_left_ = left_->next();
        find_next_match();
    }

    void next_tuple() override {
        if (is_end_) {
            return;
        }
        ++right_position_;
        find_next_match();
    }

    std::unique_ptr<RmRecord> next() override {
        if (is_end_ || current_left_ == nullptr || right_position_ >= right_rows_.size()) {
            throw InternalError("NestedLoopJoinExecutor::next called after the end");
        }
        RmRecord joined(static_cast<int>(len_));
        std::memcpy(joined.data, current_left_->data, left_->tuple_len());
        std::memcpy(joined.data + left_->tuple_len(), right_rows_[right_position_]->data, right_->tuple_len());
        return std::make_unique<RmRecord>(joined);
    }

    bool is_end() const override { return is_end_; }

    size_t tuple_len() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    ColMeta get_col_offset(const TabCol& target) override { return *get_col(cols_, target); }

    Rid& rid() override { return abstract_rid_; }
};
