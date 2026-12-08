// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#include "common/common.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "record/rm_defs.h"
#include "system/sm_meta.h"

namespace executor_utils {

/** @brief 比较同类型字段；字符串按实际长度比较，不受 char(n) 填充长度影响。 */
inline int compare_fields(const char* lhs,
                          int lhs_len,
                          ColType type,
                          const char* rhs,
                          int rhs_len) {
    if (lhs == nullptr || rhs == nullptr) {
        throw InternalError("cannot compare a null field");
    }

    switch (type) {
        case TYPE_INT: {
            int lhs_value = 0;
            int rhs_value = 0;
            std::memcpy(&lhs_value, lhs, sizeof(lhs_value));
            std::memcpy(&rhs_value, rhs, sizeof(rhs_value));
            return (lhs_value > rhs_value) - (lhs_value < rhs_value);
        }
        case TYPE_FLOAT: {
            float lhs_value = 0;
            float rhs_value = 0;
            std::memcpy(&lhs_value, lhs, sizeof(lhs_value));
            std::memcpy(&rhs_value, rhs, sizeof(rhs_value));
            return (lhs_value > rhs_value) - (lhs_value < rhs_value);
        }
        case TYPE_STRING: {
            const size_t lhs_size = strnlen(lhs, static_cast<size_t>(lhs_len));
            const size_t rhs_size = strnlen(rhs, static_cast<size_t>(rhs_len));
            const size_t common_size = std::min(lhs_size, rhs_size);
            const int bytes = std::memcmp(lhs, rhs, common_size);
            if (bytes != 0) {
                return bytes < 0 ? -1 : 1;
            }
            return (lhs_size > rhs_size) - (lhs_size < rhs_size);
        }
    }
    throw InternalError("unexpected field type");
}

/** @brief 将三路比较结果映射为 SQL 比较运算符的结果。 */
inline bool compare_result(int comparison, CompOp op) {
    switch (op) {
        case OP_EQ:
            return comparison == 0;
        case OP_NE:
            return comparison != 0;
        case OP_LT:
            return comparison < 0;
        case OP_GT:
            return comparison > 0;
        case OP_LE:
            return comparison <= 0;
        case OP_GE:
            return comparison >= 0;
    }
    throw InternalError("unexpected comparison operator");
}

/** @brief 在一条（可能由连接拼成的）记录上计算一个条件。 */
inline bool condition_holds(const char* record, const std::vector<ColMeta>& cols, const Condition& condition) {
    const ColMeta& lhs = *AbstractExecutor::get_col(cols, condition.lhs_col);
    const char* rhs_data = nullptr;
    int rhs_len = 0;
    ColType rhs_type = lhs.type;

    int int_storage = 0;
    float float_storage = 0.0F;
    if (condition.is_rhs_val) {
        rhs_type = condition.rhs_val.type;
        if (condition.rhs_val.raw) {
            rhs_data = condition.rhs_val.raw->data;
            rhs_len = condition.rhs_val.raw->size;
        } else {
            switch (condition.rhs_val.type) {
                case TYPE_INT:
                    int_storage = condition.rhs_val.int_val;
                    rhs_data = reinterpret_cast<const char*>(&int_storage);
                    rhs_len = sizeof(int_storage);
                    break;
                case TYPE_FLOAT:
                    float_storage = condition.rhs_val.float_val;
                    rhs_data = reinterpret_cast<const char*>(&float_storage);
                    rhs_len = sizeof(float_storage);
                    break;
                case TYPE_STRING:
                    rhs_data = condition.rhs_val.str_val.data();
                    rhs_len = static_cast<int>(condition.rhs_val.str_val.size());
                    break;
            }
        }
    } else {
        const ColMeta& rhs = *AbstractExecutor::get_col(cols, condition.rhs_col);
        rhs_data = record + rhs.offset;
        rhs_len = rhs.len;
        rhs_type = rhs.type;
    }

    if (rhs_data == nullptr || lhs.type != rhs_type) {
        throw InternalError("condition operands have incompatible types");
    }
    const int comparison = compare_fields(record + lhs.offset, lhs.len, lhs.type, rhs_data, rhs_len);
    return compare_result(comparison, condition.op);
}

/** @brief 计算一组 AND 条件。空条件组视为真。 */
inline bool conditions_hold(const char* record,
                            const std::vector<ColMeta>& cols,
                            const std::vector<Condition>& conditions) {
    return std::ranges::all_of(conditions,
                               [&](const Condition& condition) { return condition_holds(record, cols, condition); });
}

}  // namespace executor_utils
