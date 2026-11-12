/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: TopN bounded heap micro-operator C ABI
 *
 * OmniSubOperator sort micro-operator: TopN bounded heap.
 *
 * Extracted from Omni's topn/topn.cpp bounded-heap logic: the engine
 * maintains a capacity-N max-heap (for ASC TopN) or min-heap (DESC),
 * comparing each incoming row against the heap root and replacing it
 * when the new row sorts earlier. The kernel holds the heap structure
 * (array indices, sift-up/sift-down); the comparison and data movement
 * are callbacks.
 */

#ifndef OMNI_SUBOP_TOPN_SORT_H
#define OMNI_SUBOP_TOPN_SORT_H

#include <stdint.h>

#include "kernel/common/export.h"
#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Element slot semantics: the heap maintains indices [0, capacity).
 * The caller stores its own element representation at each slot and
 * implements compare/swap over those slots.
 */
typedef struct OmniSubOpTopNOps {
    void *ctx;
    /*
     * Compares heap slots i and j.
     * Returns <0 when slot i's element should sort BEFORE slot j's
     * in the final output, 0 when equal, >0 when after.
     *
     * IMPORTANT: this must already encode the TopN direction:
     * - Top-N smallest (ORDER BY ... ASC LIMIT n): the heap is a
     *   MAX-heap on the sort key (root = worst element kept). The
     *   caller's compare should return the RAW key comparison.
     *   The kernel handles the max-heap orientation.
     * - Top-N largest (DESC): MIN-heap, same rule.
     *
     * The caller only provides the natural ascending comparison of
     * the sort key; the heap orientation is chosen via
     * omni_subop_topn_sort_init's isMaxHeap parameter.
     */
    int32_t (*compare)(void *ctx, int32_t i, int32_t j);
    /* Exchanges the elements stored at heap slots i and j. */
    void (*swap)(void *ctx, int32_t i, int32_t j);
} OmniSubOpTopNOps;

typedef struct OmniSubOpTopNHeap OmniSubOpTopNHeap;

/*
 * Creates a bounded heap with the given capacity.
 *   isMaxHeap = 1: root is the LARGEST kept element
 *                 (used for Top-N smallest / ORDER BY ASC LIMIT n);
 *   isMaxHeap = 0: root is the SMALLEST kept
 *                 (Top-N largest / ORDER BY DESC LIMIT n).
 *
 * The caller pre-fills slots [0, capacity) with its initial elements
 * (typically the first N rows, or sentinel "empty" markers the compare
 * callback understands) and then calls topn_build to heapify.
 */
OMNI_SUBOP_API OmniSubOpTopNHeap *omni_subop_topn_sort_init(
    const OmniSubOpTopNOps *ops, int32_t capacity, int32_t isMaxHeap);

/*
 * Heapifies slots [0, size). Call once after filling the initial
 * elements (size = number of pre-filled slots, <= capacity).
 */
OMNI_SUBOP_API void omni_subop_topn_sort_build(OmniSubOpTopNHeap *heap, int32_t size);

/*
 * Attempts to insert the element at slot `capacity` (the caller writes
 * the new element there first).
 *
 * Returns 1 when inserted: the new element replaced the root
 * (previous root was evicted to slot `capacity`).
 * Returns 0 when rejected: the new element does not qualify
 * (it is "worse" than the current root; slot `capacity` is untouched
 * by the heap but the caller should not use the slot as a heap member).
 *
 * Internally: compares slot[capacity] against slot[0] (root); when the
 * new element qualifies, swaps it with the root and sifts down.
 */
OMNI_SUBOP_API int32_t omni_subop_topn_sort_offer(OmniSubOpTopNHeap *heap);

/*
 * Returns the current heap size (number of valid slots, [0, size)).
 * Starts at 0; grows with each successful offer() up to capacity.
 * When the caller pre-fills and calls build(), it is the built size.
 */
OMNI_SUBOP_API int32_t omni_subop_topn_sort_size(const OmniSubOpTopNHeap *heap);

/*
 * Pops all elements into sorted order in slots [0, size):
 * repeatedly removes the root and places it at the end of the valid
 * region. After this call the heap is empty (size = 0) and slots
 * [0, originalSize) hold the ascending (compare-callback) order.
 */
OMNI_SUBOP_API void omni_subop_topn_sort_pop_sorted(OmniSubOpTopNHeap *heap);

OMNI_SUBOP_API void omni_subop_topn_sort_destroy(OmniSubOpTopNHeap *heap);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // OMNI_SUBOP_TOPN_SORT_H
