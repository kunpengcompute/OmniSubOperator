/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: TopN bounded heap implementation
 *
 * OmniSubOperator sort micro-operator: TopN bounded heap implementation.
 * Standard binary heap (sift-up / sift-down) with callback-driven
 * comparison and swap. The heap orientation (max or min) is fixed at
 * init time so the same code serves ASC and DESC Top-N.
 */

#include "topn_sort.h"

#include <new>

/* Definition of the opaque handle declared in TopNSort.h. It must live at
 * global scope: the header's typedef names a global type, so defining it
 * inside an anonymous namespace would create an unrelated type. */
struct OmniSubOpTopNHeap {
    OmniSubOpTopNOps ops;
    int32_t capacity;
    int32_t isMaxHeap;
    int32_t size = 0;

    int32_t Cmp(int32_t i, int32_t j) const
    {
        int32_t r = ops.compare(ops.ctx, i, j);
        /* Positive when element i belongs above element j in the heap:
         *   isMaxHeap = 1 -> max-heap, the LARGEST kept element at the root
         *                    (Top-N smallest, ORDER BY ASC LIMIT n);
         *   isMaxHeap = 0 -> min-heap, the SMALLEST kept element at the root
         *                    (Top-N largest, ORDER BY DESC LIMIT n). */
        return isMaxHeap ? r : -r;
    }
    void DoSwap(int32_t i, int32_t j) const
    {
        ops.swap(ops.ctx, i, j);
    }

    void SiftDown(int32_t start)
    {
        int32_t root = start;
        for (;;) {
            int32_t child = root * 2 + 1;
            if (child >= size) break;
            int32_t swapIdx = root;
            if (Cmp(child, swapIdx) > 0) swapIdx = child;
            int32_t right = child + 1;
            if (right < size &&Cmp(right, swapIdx) > 0) swapIdx = right;
            if (swapIdx == root) break;
            DoSwap(root, swapIdx);
            root = swapIdx;
        }
    }

    void SiftUp(int32_t start)
    {
        int32_t child = start;
        while (child > 0) {
            int32_t parent = (child - 1) / 2;
            if (Cmp(child, parent) > 0) {
                DoSwap(child, parent);
                child = parent;
            } else {
                break;
            }
        }
    }
};

extern "C" {

OMNI_SUBOP_API OmniSubOpTopNHeap *omni_subop_topn_sort_init(
    const OmniSubOpTopNOps *ops, int32_t capacity, int32_t isMaxHeap)
{
    if (ops == nullptr || ops->ctx == nullptr || capacity <= 0
        || ops->compare == nullptr || ops->swap == nullptr) {
        return nullptr;
    }
    auto *h = new (std::nothrow) OmniSubOpTopNHeap();
    if (h == nullptr) {
        return nullptr;
    }
    h->ops = *ops;
    h->capacity = capacity;
    h->isMaxHeap = isMaxHeap;
    h->size = 0;
    return h;
}

OMNI_SUBOP_API void omni_subop_topn_sort_build(OmniSubOpTopNHeap *heap, int32_t size)
{
    if (heap == nullptr || size < 0 || size > heap->capacity) {
        return;
    }
    heap->size = size;
    /* Floyd's heapify: O(n). */
    for (int32_t i = size / 2 - 1; i >= 0; --i) {
        heap->SiftDown(i);
    }
}

OMNI_SUBOP_API int32_t omni_subop_topn_sort_offer(OmniSubOpTopNHeap *heap)
{
    if (heap == nullptr || heap->size < 0) {
        return 0;
    }
    const int32_t newSlot = heap->capacity; /* caller's staging slot */

    if (heap->size < heap->capacity) {
        /* Heap not yet full: always accept. */
        if (heap->size == 0) {
            heap->size = 1;
            return 1;
        }
        /* Caller stages at capacity; treat it as appended then sift up.
         * We temporarily use (size) as the target -- the caller's swap
         * callback exchanges slot (size) with slot (capacity) first. */
        heap->DoSwap(heap->size, newSlot);
        heap->size++;
        heap->SiftUp(heap->size - 1);
        return 1;
    }

    /* Heap full: the new element enters by evicting the root when it ranks
     * BELOW the root in heap order (i.e. it is "better" for the Top-N that is
     * being kept). */
    if (heap->Cmp(newSlot, 0) < 0) {
        /* New element beats the root -- replace it. */
        heap->DoSwap(0, newSlot);
        heap->SiftDown(0);
        return 1;
    }
    return 0;
}

OMNI_SUBOP_API int32_t omni_subop_topn_sort_size(const OmniSubOpTopNHeap *heap)
{
    return heap != nullptr ? heap->size : -1;
}

OMNI_SUBOP_API void omni_subop_topn_sort_pop_sorted(OmniSubOpTopNHeap *heap)
{
    if (heap == nullptr || heap->size <= 0) {
        return;
    }
    /* Heapsort-style pop: move root to the end of the valid region,
     * shrink, sift down. After the loop, slots [0, originalSize)
     * hold elements in ASCENDING compare-callback order. */
    while (heap->size > 1) {
        heap->DoSwap(0, heap->size - 1);
        heap->size--;
        heap->SiftDown(0);
    }
    heap->size = 0;
    /* Note: size is now 0 but the data still occupies slots
     * [0, originalSize); the caller reads them directly. */
}

OMNI_SUBOP_API void omni_subop_topn_sort_destroy(OmniSubOpTopNHeap *heap)
{
    delete heap;
}

} // extern "C"
