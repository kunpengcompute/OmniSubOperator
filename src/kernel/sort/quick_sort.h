/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: quicksort micro-operator C ABI
 *
 * OmniSubOperator sort micro-operator: Bentley–McIlroy 3-way quicksort
 * with insertion sort for small ranges.
 *
 * Extracted from the two engines' implementations of the same algorithm
 * (both reference "Engineering a Sort Function", J.L.Bentley & M.McIlroy):
 *   - OmniOperator pages_index.cpp: QuickSortDoubleInternal /
 *     QuickSortFloatInternal / QuickSortDecimal128Internal /
 *     QuickSortVarcharInternal (parallel-array model)
 *   - velox PrefixSortAlgorithm.h: PrefixSortRunner::quickSort /
 *     insertSort (contiguous-record model)
 *
 * The kernel is engine-agnostic: it operates on element INDICES and
 * delegates all data access (key extraction, comparison, swap) to
 * callbacks. See docs/排序微算子设计方案.md §5.2.
 */

#ifndef OMNI_SUBOP_QUICK_SORT_H
#define OMNI_SUBOP_QUICK_SORT_H

#include <stdint.h>

#include "kernel/common/export.h"
#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Callback contracts. All indices are in [0, args->num_elements).
 *
 * Sort semantics (NULL position, NaN handling, epsilon) are determined
 * ENTIRELY by the caller's comparison callbacks -- the kernel imposes
 * none. Engines pass their own (post-fix) comparators.
 */

/*
 * Copies the sort key of element at index i into keyBuf.
 * The buffer format is opaque to the kernel (caller-defined, must be
 * stable across swaps -- i.e. a value copy, not a pointer into the data).
 */
typedef void (*OmniSubOpSortGetKeyFn)(void *ctx, int32_t i, void *keyBuf);

/*
 * Compares element at index i against the key stored in keyBuf.
 * Returns <0 (element sorts before key), 0 (equal), >0 (after).
 * This is the hot-path comparison used in the partition inner loop.
 */
typedef int32_t (*OmniSubOpSortCompareKeyFn)(void *ctx, int32_t i, const void *keyBuf);

/*
 * Compares element at index i against element at index j.
 * Returns <0 / 0 / >0. Used by insertion sort and median-of-3 pivot
 * selection.
 */
typedef int32_t (*OmniSubOpSortCompareFn)(void *ctx, int32_t i, int32_t j);

/* Exchanges elements at indices i and j. */
typedef void (*OmniSubOpSortSwapFn)(void *ctx, int32_t i, int32_t j);

/* Exchanges the count-element ranges [i, i+count) and [j, j+count). */
typedef void (*OmniSubOpSortRangeSwapFn)(void *ctx, int32_t i, int32_t j, int32_t count);

/*
 * Optional: batch comparison optimization (from Omni's SIMD path).
 * Pre-computes comparison results for elements [from, to) against the
 * key in keyBuf, writing into results[from] .. results[to-1].
 * When provided, the kernel uses it instead of per-element compareKey
 * in the partition inner loop. May be NULL.
 */
typedef void (*OmniSubOpSortBatchCompareKeyFn)(
    void *ctx, int32_t from, int32_t to, const void *keyBuf, int8_t *results);

typedef struct OmniSubOpQuickSortArgs {
    void *ctx;
    /* Number of elements to sort; indices are [0, num_elements). */
    int32_t num_elements;
    /* Size in bytes of the sort-key buffer the kernel allocates
     * internally and passes to get_key / compare_key. */
    int32_t key_buf_size;

    /* Required callbacks. The field names are part of the C ABI and keep the
     * module-wide snake_case convention (num_elements, key_buf_size, ...). */
    OmniSubOpSortGetKeyFn get_key;
    OmniSubOpSortCompareKeyFn compare_key;
    OmniSubOpSortCompareFn compare;
    OmniSubOpSortSwapFn swap;
    OmniSubOpSortRangeSwapFn range_swap;

    /* Optional batch comparison (Omni SIMD optimization). NULL = off. */
    OmniSubOpSortBatchCompareKeyFn batch_compare_key;
    /* Scratch buffer for batch results, >= num_elements bytes.
     * Required only when batch_compare_key is non-NULL. */
    int8_t *batch_results;
} OmniSubOpQuickSortArgs;

/*
 * Sorts elements [0, num_elements) in-place using the callbacks.
 * Returns OMNI_SUBOP_OK or a negative error code.
 */
OMNI_SUBOP_API int32_t omni_subop_quick_sort(const OmniSubOpQuickSortArgs *args);

/* Execution statistics (optional, for observability). */
typedef struct OmniSubOpQuickSortStats {
    uint64_t compareCount;      /* total comparisons performed */
    uint64_t swapCount;         /* total swaps performed */
    int32_t used_insertion_sort; /* 1 when the whole range went to insertion sort */
} OmniSubOpQuickSortStats;

OMNI_SUBOP_API int32_t omni_subop_quick_sort_get_stats(
    const OmniSubOpQuickSortArgs *args, OmniSubOpQuickSortStats *out);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // OMNI_SUBOP_QUICK_SORT_H
