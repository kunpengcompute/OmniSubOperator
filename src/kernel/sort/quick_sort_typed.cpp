/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: per-datatype quicksort library entry point
 *
 * OmniSubOperator sort micro-operator: per-datatype quicksort C ABI.
 *
 * Thin wrappers over TypedQuickSort() (QuickSortTypedCore.h). The
 * ascending flag is turned into a compile-time template argument at the
 * entry, so the partition loop is specialized for each direction instead of
 * branching per comparison.
 */

#include "quick_sort_typed.h"

#include "QuickSortTypedCore.h"

namespace {

inline bool RangeIsValid(const int64_t *keys, const uint64_t *addresses,
                        int32_t from, int32_t to)
{
    return keys != nullptr &&addresses != nullptr &&from >= 0 &&to >= from;
}

} // namespace

extern "C" {

OMNI_SUBOP_API int32_t omni_subop_quick_sort_f32(
    int64_t *keys, uint64_t *addresses,
    int32_t from, int32_t to, int32_t ascending)
{
    if (!RangeIsValid(keys, addresses, from, to)) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (to - from <= 1) {
        return OMNI_SUBOP_OK;
    }
    const omni::subop::sort::F32Access acc{keys, addresses};
    if (ascending != 0) {
        omni::subop::sort::TypedQuickSort<true>(from, to, acc);
    } else {
        omni::subop::sort::TypedQuickSort<false>(from, to, acc);
    }
    return OMNI_SUBOP_OK;
}

OMNI_SUBOP_API int32_t omni_subop_quick_sort_f64(
    int64_t *keys, uint64_t *addresses,
    int32_t from, int32_t to, int32_t ascending)
{
    if (!RangeIsValid(keys, addresses, from, to)) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (to - from <= 1) {
        return OMNI_SUBOP_OK;
    }
    const omni::subop::sort::F64Access acc{keys, addresses};
    if (ascending != 0) {
        omni::subop::sort::TypedQuickSort<true>(from, to, acc);
    } else {
        omni::subop::sort::TypedQuickSort<false>(from, to, acc);
    }
    return OMNI_SUBOP_OK;
}

OMNI_SUBOP_API int32_t omni_subop_quick_sort_dec128(
    int64_t *keys, uint64_t *addresses,
    int32_t from, int32_t to, int32_t ascending)
{
    if (!RangeIsValid(keys, addresses, from, to)) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (to - from <= 1) {
        return OMNI_SUBOP_OK;
    }
    const omni::subop::sort::Dec128Access acc{keys, addresses};
    if (ascending != 0) {
        omni::subop::sort::TypedQuickSort<true>(from, to, acc);
    } else {
        omni::subop::sort::TypedQuickSort<false>(from, to, acc);
    }
    return OMNI_SUBOP_OK;
}

OMNI_SUBOP_API int32_t omni_subop_quick_sort_varchar(
    int64_t *keys, uint32_t *lengths, uint64_t *addresses,
    int32_t from, int32_t to, int32_t ascending)
{
    if (!RangeIsValid(keys, addresses, from, to) || lengths == nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (to - from <= 1) {
        return OMNI_SUBOP_OK;
    }
    const omni::subop::sort::VarCharAccess acc{keys, lengths, addresses};
    if (ascending != 0) {
        omni::subop::sort::TypedQuickSort<true>(from, to, acc);
    } else {
        omni::subop::sort::TypedQuickSort<false>(from, to, acc);
    }
    return OMNI_SUBOP_OK;
}

} // extern "C"
