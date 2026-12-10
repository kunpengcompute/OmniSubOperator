/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: quicksort inline core
 *
 * OmniSubOperator sort micro-operator: inline core of the Bentley–McIlroy
 * 3-way quicksort + insertion sort.
 *
 * Template-parameterized so engines that inline this header get
 * devirtualized (zero-overhead) calls. The C ABI wrapper
 * (QuickSort.cpp) instantiates the same templates with function
 * pointers.
 *
 * Algorithm structure extracted from:
 *   Omni pages_index.cpp QuickSort *Internal (pivot value-copy, a/b/c/d
 *   partition, equal-elements-to-middle, VectorSwap, recursion)
 *   velox PrefixSortAlgorithm.h quickSort (same structure with
 *   iterator-based pivot position tracking; the kernel's value-copy
 *   pivot model makes position tracking unnecessary).
 */

#ifndef OMNI_SUBOP_SORT_QUICK_CORE_H
#define OMNI_SUBOP_SORT_QUICK_CORE_H

#include <algorithm>
#include <cstdlib>

#include "common.h"
#include "quick_sort.h"

namespace omni {
namespace subop {
namespace sort {

/*
 * Functor contracts (all must be cheap to call, no exceptions):
 *   GetKey(i, buf)            - copy key of element i into buf
 *   CompareKey(i, buf) -> int  - compare element i against buf key
 *   Compare(i, j) -> int       - compare element i against element j
 *   Swap(i, j)                 - exchange elements i and j
 *   RangeSwap(i, j, n)         - exchange [i,i+n) with [j,j+n)
 *   PivotBuf() -> void *- pointer to a key_buf_size scratch area
 */

template <typename Compare, typename Swap>
inline void InsertionSortCore(
    int32_t from, int32_t to, Compare cmp, Swap swp)
{
    for (int32_t i = from + 1; i < to; ++i) {
        for (int32_t j = i; j > from &&cmp(j, j - 1) < 0; --j) {
            swp(j, j - 1);
        }
    }
}

template <typename Compare>
inline int32_t Median3Core(
    int32_t a, int32_t b, int32_t c, Compare cmp)
{
    /* Same decision tree as velox PrefixSortRunner::median3 and
     * Omni GetMedian *Value: 2-3 comparisons, returns the median index. */
    return cmp(a, b) < 0
        ? (cmp(b, c) < 0 ? b : (cmp(a, c) < 0 ? c : a))
        : (cmp(b, c) > 0 ? b : (cmp(a, c) > 0 ? c : a));
}

/*
 * The full 3-way quicksort. Recursive, like both engines' originals.
 *
 * Pivot model: value-copy (as in Omni). getKey copies the median
 * element's key into pivotBuf once; partition compares against it.
 * This is safe because pivotBuf is engine-owned scratch and never
 * participates in swaps, unlike velox's in-place pivot tracking.
 */
template <typename GetKey, typename CompareKey, typename Compare,
          typename Swap, typename RangeSwap>
inline void QuickSort3WayCore(
    int32_t from, int32_t to,
    GetKey getKey, CompareKey cmpKey, Compare cmp,
    Swap swp, RangeSwap rangeSwp,
    void *pivotBuf)
{
    const int32_t len = to - from;
    if (len <= 0) {
        return;
    }

    /* Insertion sort for the smallest ranges. */
    if (len < OMNI_SUBOP_SORT_SMALL_THRESHOLD) {
        InsertionSortCore(from, to, cmp, swp);
        return;
    }

    /* --- pivot selection --- */
    int32_t m = from + len / 2;
    if (len > OMNI_SUBOP_SORT_SMALL_THRESHOLD) {
        int32_t l = from;
        int32_t n = to - 1;
        if (len > OMNI_SUBOP_SORT_MEDIUM_THRESHOLD) {
            const int32_t s = len / 8;
            l = Median3Core(l, from + s, from + 2 * s, cmp);
            m = Median3Core(m - s, m, m + s, cmp);
            n = Median3Core(n - 2 * s, n - s, n, cmp);
        }
        m = Median3Core(l, m, n, cmp);
    }

    /* Value-copy the pivot key. */
    getKey(m, pivotBuf);

    /* --- Bentley–McIlroy 3-way partition ---
     * Invariant: [from, a) == pivot | [a, b) < pivot | [b, c] unknown |
     *             (c, d] > pivot | (d, to) == pivot
     */
    int32_t a = from;
    int32_t b = from;
    int32_t c = to - 1;
    int32_t d = to - 1;

    while (true) {
        int32_t comparison;
        while (b <= c && (comparison = cmpKey(b, pivotBuf)) <= 0) {
            if (comparison == 0) {
                swp(a++, b);
            }
            ++b;
        }
        while (c >= b && (comparison = cmpKey(c, pivotBuf)) >= 0) {
            if (comparison == 0) {
                swp(c, d);
                --d;
            }
            --c;
        }
        if (b > c) {
            break;
        }
        swp(b++, c--);
    }

    /* --- move equal-to-pivot blocks to the middle --- */
    int32_t s = std::min(a - from, b - a);
    if (s > 0) {
        rangeSwp(from, b - s, s);
    }
    s = std::min(d - c, to - 1 - d);
    if (s > 0) {
        rangeSwp(b, to - s, s);
    }

    /* --- recurse on the < and > partitions --- */
    s = b - a;
    if (s > 1) {
        QuickSort3WayCore(from, from + s, getKey, cmpKey, cmp,
                          swp, rangeSwp, pivotBuf);
    }
    s = d - c;
    if (s > 1) {
        QuickSort3WayCore(to - s, to, getKey, cmpKey, cmp,
                          swp, rangeSwp, pivotBuf);
    }
}

/*
 * Optional batch-comparison variant of the partition inner loop,
 * mirroring Omni's GetNextCompareDoubleLeft/Right SIMD optimization.
 * The batch callback fills results[from..to) once per partition side;
 * the loop then reads pre-computed values with zero callback overhead.
 */
template <typename GetKey, typename CompareKey, typename Compare,
          typename Swap, typename RangeSwap, typename BatchCompareKey>
inline void QuickSort3WayBatchCore(
    int32_t from, int32_t to,
    GetKey getKey, CompareKey cmpKey, Compare cmp,
    Swap swp, RangeSwap rangeSwp,
    BatchCompareKey batchCmp, int8_t *batch_results,
    void *pivotBuf)
{
    const int32_t len = to - from;
    if (len <= 0) {
        return;
    }
    if (len < OMNI_SUBOP_SORT_SMALL_THRESHOLD) {
        InsertionSortCore(from, to, cmp, swp);
        return;
    }

    int32_t m = from + len / 2;
    if (len > OMNI_SUBOP_SORT_SMALL_THRESHOLD) {
        int32_t l = from;
        int32_t n = to - 1;
        if (len > OMNI_SUBOP_SORT_MEDIUM_THRESHOLD) {
            const int32_t s = len / 8;
            l = Median3Core(l, from + s, from + 2 * s, cmp);
            m = Median3Core(m - s, m, m + s, cmp);
            n = Median3Core(n - 2 * s, n - s, n, cmp);
        }
        m = Median3Core(l, m, n, cmp);
    }
    getKey(m, pivotBuf);

    /* Pre-compute ALL comparison results for [from, to) in one call. */
    batchCmp(from, to, pivotBuf, batch_results);

    int32_t a = from, b = from, c = to - 1, d = to - 1;
    while (true) {
        int32_t comparison;
        while (b <= c && (comparison = batch_results[b]) <= 0) {
            if (comparison == 0) {
                swp(a++, b);
            }
            ++b;
        }
        while (c >= b && (comparison = batch_results[c]) >= 0) {
            if (comparison == 0) {
                swp(c, d);
                --d;
            }
            --c;
        }
        if (b > c) {
            break;
        }
        swp(b++, c--);
        /* After the b/c swap the pre-computed results for positions b-1
         * and c+1 are stale; re-compute the single entries. This is the
         * same trade-off as Omni's compareTmp invalidation. */
        batch_results[b - 1] = static_cast<int8_t>(cmpKey(b - 1, pivotBuf));
        batch_results[c + 1] = static_cast<int8_t>(cmpKey(c + 1, pivotBuf));
    }

    int32_t s = std::min(a - from, b - a);
    if (s > 0) {
        rangeSwp(from, b - s, s);
    }
    s = std::min(d - c, to - 1 - d);
    if (s > 0) {
        rangeSwp(b, to - s, s);
    }

    s = b - a;
    if (s > 1) {
        QuickSort3WayBatchCore(from, from + s, getKey, cmpKey, cmp,
                               swp, rangeSwp, batchCmp, batch_results, pivotBuf);
    }
    s = d - c;
    if (s > 1) {
        QuickSort3WayBatchCore(to - s, to, getKey, cmpKey, cmp,
                               swp, rangeSwp, batchCmp, batch_results, pivotBuf);
    }
}

/* ------------------------------------------------------------------ */
/* C-ABI bridge: function pointers -> functors                         */
/*                                                                     */
/* Lives in this header (not in QuickSort.cpp) so that                */
/* OMNI_SUBOP_INLINE_CORE consumers get a fully inline implementation, */
/* matching the ExtractStringsBatchCore.h pattern. QuickSort.cpp   */
/* is a thin wrapper over QuickSort() below.                           */
/* ------------------------------------------------------------------ */


struct QuickSortFnCtx {
    const OmniSubOpQuickSortArgs *args;
    uint64_t *compareCount;
    uint64_t *swapCount;
};

struct QuickSortFnGetKey {
    QuickSortFnCtx *c;
    void operator()(int32_t i, void *buf) const
    {
        c->args->get_key(c->args->ctx, i, buf);
    }
};

struct QuickSortFnCompareKey {
    QuickSortFnCtx *c;
    int32_t operator()(int32_t i, const void *buf) const
    {
        ++(*c->compareCount);
        return c->args->compare_key(c->args->ctx, i, buf);
    }
};

struct QuickSortFnCompare {
    QuickSortFnCtx *c;
    int32_t operator()(int32_t i, int32_t j) const
    {
        ++(*c->compareCount);
        return c->args->compare(c->args->ctx, i, j);
    }
};

struct QuickSortFnSwap {
    QuickSortFnCtx *c;
    void operator()(int32_t i, int32_t j) const
    {
        ++(*c->swapCount);
        c->args->swap(c->args->ctx, i, j);
    }
};

struct QuickSortFnRangeSwap {
    QuickSortFnCtx *c;
    void operator()(int32_t i, int32_t j, int32_t n) const
    {
        c->args->range_swap(c->args->ctx, i, j, n);
    }
};

struct QuickSortFnBatchCompareKey {
    QuickSortFnCtx *c;
    void operator()(int32_t from, int32_t to, const void *buf, int8_t *out) const
    {
        c->args->batch_compare_key(c->args->ctx, from, to, buf, out);
    }
};


/* Inline implementation of omni_subop_quick_sort (C ABI wrapper in
 * QuickSort.cpp forwards here). */
inline int32_t QuickSort(const OmniSubOpQuickSortArgs *args)
{
    if (args == nullptr || args->num_elements < 0 || args->ctx == nullptr
        || args->get_key == nullptr || args->compare_key == nullptr
        || args->compare == nullptr || args->swap == nullptr
        || args->range_swap == nullptr || args->key_buf_size <= 0) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    /* Empty and single-element ranges are already sorted. */
    if (args->num_elements <= 1) {
        return OMNI_SUBOP_OK;
    }

    /* Pivot scratch buffer (stack for small keys, heap for large). */
    uint8_t stackBuf[64];
    uint8_t *pivotBuf = nullptr;
    if (args->key_buf_size <= 64) {
        pivotBuf = stackBuf;
    } else {
        pivotBuf = static_cast<uint8_t *>(std::malloc(args->key_buf_size));
        if (pivotBuf == nullptr) {
            return OMNI_SUBOP_ERR_ENOMEM;
        }
    }

    uint64_t compareCount = 0;
    uint64_t swapCount = 0;
    QuickSortFnCtx fnCtx{args, &compareCount, &swapCount};

    QuickSortFnGetKey getKey{&fnCtx};
    QuickSortFnCompareKey cmpKey{&fnCtx};
    QuickSortFnCompare cmp{&fnCtx};
    QuickSortFnSwap swp{&fnCtx};
    QuickSortFnRangeSwap rangeSwp{&fnCtx};

    const bool hasBatch = args->batch_compare_key != nullptr
                           &&args->batch_results != nullptr;

    if (hasBatch) {
        QuickSortFnBatchCompareKey batchCmp{&fnCtx};
        QuickSort3WayBatchCore(
            0, args->num_elements,
            getKey, cmpKey, cmp, swp, rangeSwp,
            batchCmp, args->batch_results, pivotBuf);
    } else {
        QuickSort3WayCore(
            0, args->num_elements,
            getKey, cmpKey, cmp, swp, rangeSwp, pivotBuf);
    }

    if (pivotBuf != stackBuf) {
        std::free(pivotBuf);
    }
    return OMNI_SUBOP_OK;
}

} // namespace sort
} // namespace subop
} // namespace omni

#endif // OMNI_SUBOP_SORT_QUICK_CORE_H
