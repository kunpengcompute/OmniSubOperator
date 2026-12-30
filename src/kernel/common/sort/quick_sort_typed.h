/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: per-datatype quicksort micro-operator C ABI
 *
 * OmniSubOperator sort micro-operator: per-datatype quicksort entry points.
 *
 * These are the "typed" fast paths of the quicksort algorithm: each one
 * inlines its datatype's comparison and swap (no function pointers), which
 * is what OmniOperator's QuickSortFloat / QuickSortDouble / QuickSortVarChar
 * / QuickSortDecimal128 do in-tree. The generic callback entry
 * (omni_subop_quick_sort in QuickSort.h) stays as the extension point for
 * custom semantics and composite keys.
 *
 * Slot convention (matches OmniOperator's `int64_t values[]` layout, so no
 * projection or copy is needed):
 *
 *   f32      槽低 4 字节为 float 位模式（高 4 字节为 0）
 *   f64      槽内 8 字节为 double 位模式
 *   dec128   槽内为指针，指向 16 字节值 { uint64_t low; int64_t high; }
 *            （小端、二进制补码，对应 OmniOperator Decimal128 的
 *              { lowBits, highBits }）
 *   varchar  槽内为指针，指向字符串字节；lengths[i] 为长度（与 keys 平行）
 *
 * Comparison semantics are fixed to the Spark-aligned set that the two
 * engines converged on after the null/NaN/epsilon fixes:
 *   - integers and Decimal128: exact
 *   - float/double: NaN is the maximum, NaN == NaN, -0 == +0, exact
 *     (no epsilon)
 *   - varchar: memcmp over the common prefix, then length
 *     (trailing spaces are significant)
 *
 * NULL handling is NOT part of these entry points: callers must have moved
 * NULL rows out of [from, to) already (OmniOperator's SortNullAndGetValue /
 * SortNullAndGetVarcharValue do exactly that).
 */

#ifndef OMNI_SUBOP_QUICK_SORT_TYPED_H
#define OMNI_SUBOP_QUICK_SORT_TYPED_H

#include <stdint.h>

#include "kernel/common/export.h"
#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Sorts keys[from..to) together with addresses[from..to) in ascending
 * (ascending != 0) or descending order.
 *
 * keys:       8-byte key slots, see the slot convention above.
 * addresses:  payload addresses, swapped together with the keys.
 * from/to:    half-open range; NULL rows must already be excluded.
 *
 * Returns OMNI_SUBOP_OK or a negative error code.
 */
OMNI_SUBOP_API int32_t omni_subop_quick_sort_f32(
    int64_t *keys, uint64_t *addresses,
    int32_t from, int32_t to, int32_t ascending);

OMNI_SUBOP_API int32_t omni_subop_quick_sort_f64(
    int64_t *keys, uint64_t *addresses,
    int32_t from, int32_t to, int32_t ascending);

/* keys[i] points at a 16-byte { uint64_t low; int64_t high; } value. */
OMNI_SUBOP_API int32_t omni_subop_quick_sort_dec128(
    int64_t *keys, uint64_t *addresses,
    int32_t from, int32_t to, int32_t ascending);

/* keys[i] points at the string bytes; lengths[i] is its length.
 * keys, lengths and addresses are all permuted by the sort, so none of them
 * may be const. */
OMNI_SUBOP_API int32_t omni_subop_quick_sort_varchar(
    int64_t *keys, uint32_t *lengths, uint64_t *addresses,
    int32_t from, int32_t to, int32_t ascending);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // OMNI_SUBOP_QUICK_SORT_TYPED_H
