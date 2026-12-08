// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstddef>
#include <cstring>
#include <iterator>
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
 * @brief 排序归并连接（Sort-Merge Join）。
 *
 * 左右孩子的输出都已按各自的连接键升序排列（Planner 会在两侧放置 SortExecutor）。
 * 算子同时推进左右两侧，只输出连接键相等、且满足其余连接条件的记录对。
 * 输出记录的布局与嵌套循环连接相同：左孩子记录在前，右孩子记录在后。
 *
 * @note 两侧都可能出现连接键重复的记录。火山模型的孩子算子只能向前迭代，不能回退。
 */
class MergeJoinExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> left_;   // 左孩子，按 left_key_ 升序输出
    std::unique_ptr<AbstractExecutor> right_;  // 右孩子，按 right_key_ 升序输出
    size_t len_;                               // 连接后每条记录的长度
    std::vector<ColMeta> cols_;                // 连接后记录的字段；右孩子字段的 offset 已加上左记录长度

    Condition merge_cond_;                   // 归并键：left_key_ = right_key_
    ColMeta left_key_;                       // 连接键在左孩子记录中的位置
    ColMeta right_key_;                      // 连接键在右孩子记录中的位置
    std::vector<Condition> residual_conds_;  // 其余连接条件，在连接键相等后继续检查
    // 请自行添加归并过程所需的状态。

    struct InputState {
        std::unique_ptr<RmRecord> next_record;
        std::vector<std::unique_ptr<RmRecord>> group;
        size_t group_position = 0;
    };

    InputState left_state_;
    InputState right_state_;
    std::unique_ptr<RmRecord> current_output_;

    static void load_next(InputState& state, AbstractExecutor& child) {
        if (state.next_record == nullptr && !child.is_end()) {
            state.next_record = child.next();
        }
    }

    int compare_keys(const RmRecord& left_record,
                     const ColMeta& left_key,
                     const RmRecord& right_record,
                     const ColMeta& right_key) const {
        if (left_key.type != right_key.type) {
            throw InternalError("merge join key types differ");
        }
        return executor_utils::compare_fields(left_record.data + left_key.offset, left_key.len, left_key.type,
                                              right_record.data + right_key.offset, right_key.len);
    }

    int compare_keys(const RmRecord& left_record, const RmRecord& right_record) const {
        return compare_keys(left_record, left_key_, right_record, right_key_);
    }

    /** @brief 消费一个完整键分组，并把下一条尚未处理的记录留在 next_record 中。 */
    void load_group(InputState& state, AbstractExecutor& child, bool is_left) {
        state.group.clear();
        state.group_position = 0;
        load_next(state, child);
        if (state.next_record == nullptr) {
            return;
        }

        state.group.push_back(std::move(state.next_record));
        child.next_tuple();
        while (!child.is_end()) {
            auto candidate = child.next();
            const int comparison =
                is_left ? compare_keys(*candidate, left_key_, *state.group.front(), left_key_)
                        : compare_keys(*state.group.front(), right_key_, *candidate, right_key_);
            if (comparison != 0) {
                state.next_record = std::move(candidate);
                break;
            }
            state.group.push_back(std::move(candidate));
            child.next_tuple();
        }
    }

    /** @brief 找到一个左右键相等、尚未被消费的分组对。 */
    bool prepare_matching_groups() {
        while (true) {
            if (left_state_.group.empty()) {
                load_group(left_state_, *left_, true);
            }
            if (right_state_.group.empty()) {
                load_group(right_state_, *right_, false);
            }
            if (left_state_.group.empty() || right_state_.group.empty()) {
                return false;
            }

            const int comparison = compare_keys(*left_state_.group.front(), *right_state_.group.front());
            if (comparison < 0) {
                left_state_.group.clear();
                continue;
            }
            if (comparison > 0) {
                right_state_.group.clear();
                continue;
            }
            return true;
        }
    }

    /** @brief 在当前等键分组中生成下一个满足附加条件的笛卡尔组合。 */
    void find_next_output() {
        current_output_.reset();
        while (prepare_matching_groups()) {
            while (left_state_.group_position < left_state_.group.size()) {
                while (right_state_.group_position < right_state_.group.size()) {
                    const RmRecord& left_record = *left_state_.group[left_state_.group_position];
                    const RmRecord& right_record = *right_state_.group[right_state_.group_position];
                    ++right_state_.group_position;

                    auto joined = std::make_unique<RmRecord>(static_cast<int>(len_));
                    std::memcpy(joined->data, left_record.data, left_->tuple_len());
                    std::memcpy(joined->data + left_->tuple_len(), right_record.data, right_->tuple_len());
                    if (executor_utils::conditions_hold(joined->data, cols_, residual_conds_)) {
                        current_output_ = std::move(joined);
                        return;
                    }
                }
                ++left_state_.group_position;
                right_state_.group_position = 0;
            }

            left_state_.group.clear();
            right_state_.group.clear();
        }
    }

public:
    /**
     * @param conds conds[0] 为归并键（列与列的 OP_EQ，lhs 来自左孩子、rhs 来自右孩子），其余为附加条件。
     * @throws InternalError conds 为空或 conds[0] 不是列与列的等值条件。
     */
    MergeJoinExecutor(std::unique_ptr<AbstractExecutor> left,
                      std::unique_ptr<AbstractExecutor> right,
                      std::vector<Condition> conds) {
        if (conds.empty() || conds.front().is_rhs_val || conds.front().op != OP_EQ) {
            throw InternalError("MergeJoinExecutor requires a column equality as its first condition");
        }
        left_ = std::move(left);
        right_ = std::move(right);
        len_ = left_->tuple_len() + right_->tuple_len();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto& col : right_cols) {
            col.offset += static_cast<int>(left_->tuple_len());
        }
        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());

        merge_cond_ = conds.front();
        left_key_ = *get_col(left_->cols(), merge_cond_.lhs_col);
        right_key_ = *get_col(right_->cols(), merge_cond_.rhs_col);
        residual_conds_.assign(std::make_move_iterator(conds.begin() + 1), std::make_move_iterator(conds.end()));
    }

    void begin_tuple() override {
        left_state_ = InputState{};
        right_state_ = InputState{};
        current_output_.reset();
        left_->begin_tuple();
        right_->begin_tuple();
        load_next(left_state_, *left_);
        load_next(right_state_, *right_);
        find_next_output();
    }

    void next_tuple() override {
        if (!is_end()) {
            find_next_output();
        }
    }

    std::unique_ptr<RmRecord> next() override {
        if (is_end()) {
            throw InternalError("MergeJoinExecutor::next called after the end");
        }
        return std::make_unique<RmRecord>(*current_output_);
    }

    bool is_end() const override { return current_output_ == nullptr; }

    size_t tuple_len() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    ColMeta get_col_offset(const TabCol& target) override { return *get_col(cols_, target); }

    Rid& rid() override { return abstract_rid_; }
};
