/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: OmniOperator adapter for the TopN sort micro-operator
 *
 * OmniSubOperator OmniOperator adapter for topn_sort (bounded heap).
 *
 * OmniOperator calls this adapter DIRECTLY from TopN::AddInput
 * (topn.cpp), replacing the CompareVectorBatch-driven heap maintenance.
 * No hook, no plugin — static linkage via OMNI_SUBOP_ENABLED.
 *
 * Engine-side wiring (the heap spans every AddInput, like Omni's priority
 * queue member in TopNOperator):
 *
 *   TopNOperator (members):
 *     #ifdef OMNI_SUBOP_ENABLED
 *         omni::subop::sort::TopNSortHandle<Cmp, Swap> *heap_ = nullptr;
 *     #endif
 *
 *   TopNOperator::TopNOperator(...)   // once, once the slot storage exists
 *     heap_ = omni::subop::sort::TopNSortInit(cmp, swap, limit, isMaxHeap);
 *
 *   TopNOperator::AddInput(...)       // per incoming batch / per row
 *     TopNSortOffer(heap_);
 *
 *   TopNOperator::GetOutput(...)      // once, at the end
 *     TopNSortSize(heap_);
 *     TopNSortPopSorted(heap_);
 *
 *   ~TopNOperator()
 *     omni::subop::sort::TopNSortDestroy(heap_);
 *
 * The handle is OPERATOR-scoped, not call-scoped: the heap carries the kept
 * top-N rows between AddInput calls, so it must be created once per operator
 * instance. Creating it inside AddInput would restart the heap on every batch
 * and keep only the last batch's candidates.
 *
 * Ownership: the kernel never frees ops.ctx (C ABI convention), so the
 * adapter owns both the context and the kernel heap and releases them in
 * TopNSortDestroy. Engines hold the adapter handle, not the opaque kernel
 * heap, so they never include the kernel C ABI directly.
 */

#ifndef OMNI_SUBOP_ADAPTER_OMNIRUNTIME_TOPN_SORT_H
#define OMNI_SUBOP_ADAPTER_OMNIRUNTIME_TOPN_SORT_H

#include "kernel/common/sort/topn_sort.h"

#include <cstdint>

namespace omni {
namespace subop {
namespace sort {

/* Adapter context holding the engine's slot compare/swap functors. */
template <typename CompareBatch, typename SwapBatch>
struct TopNSortCtx {
    CompareBatch compareBatch;
    SwapBatch swapBatch;
};

/* Adapter handle: owns the kernel heap and the adapter context. */
template <typename CompareBatch, typename SwapBatch>
struct TopNSortHandle {
    OmniSubOpTopNHeap *heap;                              /* kernel heap */
    TopNSortCtx<CompareBatch, SwapBatch> *ctx;            /* callback ctx */
};

/*
 * Creates a kernel bounded heap over Omni's TopN slots.
 *
 *   CompareBatch: int32_t(int32_t slotI, int32_t slotJ) — delegates
 *                 to CompareVectorBatch(i, left, j, right, ...).
 *   SwapBatch:    void(int32_t slotI, int32_t slotJ) — exchanges the
 *                 VectorBatch rows held at the given heap slots.
 *   isMaxHeap:  1 for Top-N smallest (ORDER BY ASC LIMIT n),
 *                 0 for Top-N largest.
 *
 * Returns NULL on invalid args or allocation failure.
 *
 * The handle is operator-scoped; the authoritative usage is the engine wiring
 * sketch at the top of this file (init once -> Build once after pre-filling ->
 * Offer per incoming row -> Size/PopSorted in GetOutput -> destroy at
 * teardown).
 */
template <typename CompareBatch, typename SwapBatch>
inline TopNSortHandle<CompareBatch, SwapBatch> *TopNSortInit(
    CompareBatch compareBatch, SwapBatch swapBatch,
    int32_t capacity, int32_t isMaxHeap)
{
    auto *ctx = new TopNSortCtx<CompareBatch, SwapBatch>{
        compareBatch, swapBatch};

    OmniSubOpTopNOps ops{};
    ops.ctx = ctx;
    ops.compare = [](void *c, int32_t i, int32_t j) -> int32_t {
        auto *x = static_cast<TopNSortCtx<CompareBatch, SwapBatch> *>(c);
        return x->compareBatch(i, j);
    };
    ops.swap = [](void *c, int32_t i, int32_t j) {
        auto *x = static_cast<TopNSortCtx<CompareBatch, SwapBatch> *>(c);
        x->swapBatch(i, j);
    };

    OmniSubOpTopNHeap *heap = omni_subop_topn_sort_init(&ops, capacity, isMaxHeap);
    if (heap == nullptr) {
        delete ctx;
        return nullptr;
    }
    return new TopNSortHandle<CompareBatch, SwapBatch>{heap, ctx};
}

/* Heapifies slots [0, size); size <= capacity. */
template <typename CompareBatch, typename SwapBatch>
inline void TopNSortBuild(
    TopNSortHandle<CompareBatch, SwapBatch> *handle, int32_t size)
{
    omni_subop_topn_sort_build(handle->heap, size);
}

/*
 * Offers the element the caller has written to slot `capacity`.
 * Returns 1 when it was inserted (evicting the previous root), 0 when
 * rejected.
 */
template <typename CompareBatch, typename SwapBatch>
inline int32_t TopNSortOffer(
    TopNSortHandle<CompareBatch, SwapBatch> *handle)
{
    return omni_subop_topn_sort_offer(handle->heap);
}

/* Number of valid slots, [0, size). */
template <typename CompareBatch, typename SwapBatch>
inline int32_t TopNSortSize(
    const TopNSortHandle<CompareBatch, SwapBatch> *handle)
{
    return omni_subop_topn_sort_size(handle->heap);
}

/*
 * Pops all elements: afterwards the heap is empty and slots [0, originalSize)
 * hold the ascending (compare-callback) order.
 */
template <typename CompareBatch, typename SwapBatch>
inline void TopNSortPopSorted(
    TopNSortHandle<CompareBatch, SwapBatch> *handle)
{
    omni_subop_topn_sort_pop_sorted(handle->heap);
}

/* Releases the kernel heap, the adapter context and the handle. */
template <typename CompareBatch, typename SwapBatch>
inline void TopNSortDestroy(
    TopNSortHandle<CompareBatch, SwapBatch> *handle)
{
    if (handle == nullptr) {
        return;
    }
    omni_subop_topn_sort_destroy(handle->heap);
    delete handle->ctx;
    delete handle;
}

/*
 * Destroying a null handle is a no-op, so callers may pass nullptr directly
 * without spelling out the handle type (the template above cannot deduce the
 * two functor types from nullptr).
 */
inline void TopNSortDestroy(std::nullptr_t)
{
}

} // namespace sort
} // namespace subop
} // namespace omni

#endif // OMNI_SUBOP_ADAPTER_OMNIRUNTIME_TOPN_SORT_H
