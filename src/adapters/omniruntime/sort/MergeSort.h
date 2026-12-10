/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: OmniOperator adapter for the merge sort micro-operator
 *
 * OmniSubOperator OmniOperator adapter for merge_sort (LoserTree).
 *
 * OmniOperator calls this adapter DIRECTLY from SpillMerger
 * (spill_merger.cpp / loser_tree.h), replacing LoserTree<MergeStream>.
 * No hook, no plugin — static linkage via OMNI_SUBOP_ENABLED.
 *
 * The adapter maps SpillMergeStream's operations onto the kernel's stream
 * callbacks, plus the explicit advancement step:
 *   SpillMergeStream::HasData()     → has_data(ctx, i)
 *   SpillMergeStream::CompareTo(o)  → compare(ctx, i, j)
 *   SpillMergeStream::Pop()         → MergeSortAdvance(h, i)
 *
 * The kernel only selects the winner; advancement stays with the engine
 * because Pop() may read the next spill batch (and fail). MergeSortAdvance
 * is therefore an adapter-side step, not a kernel callback.
 *
 * Engine-side wiring (mirrors spill_merger.h:327, where LoserTree is a
 * SpillMerger member created in the ctor and deleted in ~SpillMerger):
 *
 *   SpillMerger (members):
 *     #ifdef OMNI_SUBOP_ENABLED
 *         omni::subop::sort::MergeSortHandle<SpillMergeStream *> *tree_ = nullptr;
 *     #endif
 *
 *   SpillMerger::SpillMerger(...)         // once, when the streams are ready
 *     : tree_(omni::subop::sort::MergeSortInit(streams_)) {}
 *
 *   SpillMerger::CurrentBatch()           // once per output batch
 *     int32_t idx = omni::subop::sort::MergeSortNext(tree_, &isEqual);
 *
 *   ~SpillMerger()
 *     omni::subop::sort::MergeSortDestroy(tree_);
 *
 * The handle is OPERATOR-scoped, not call-scoped: the loser tree keeps the
 * tournament state between CurrentBatch() calls, so it must be created once
 * per merge group. Creating it inside CurrentBatch() would rebuild the tree
 * from the (already advanced) streams on every call and restart the merge.
 *
 * Ownership: the kernel never frees ops.ctx (C ABI convention), so the
 * adapter owns both the context and the kernel tree and releases them in
 * MergeSortDestroy. The engine's stream vector is referenced, never copied,
 * and must be a member whose address stays stable for the handle's lifetime
 * (SpillMerger's `streams_` satisfies this; a local vector does not).
 */

#ifndef OMNI_SUBOP_ADAPTER_OMNIRUNTIME_MERGE_SORT_H
#define OMNI_SUBOP_ADAPTER_OMNIRUNTIME_MERGE_SORT_H

#include "kernel/common/sort/merge_sort.h"

#include <type_traits>
#include <vector>

namespace omni {
namespace subop {
namespace sort {

/* Adapter context wrapping a vector of merge streams.
 *
 * MergeStream may be a value type (standalone tests: MockMergeStream) or a
 * pointer type (the engine wiring: std::vector<SpillMergeStream *>). The
 * callbacks dispatch with if constexpr so both shapes compile. */
template <typename MergeStream>
struct MergeSortCtx {
    /* Engine-owned streams; referenced so that advancement stays visible to
     * both sides. */
    std::vector<MergeStream> &streams;

    static int32_t HasDataCb(void *ctx, int32_t i)
    {
        auto *c = static_cast<MergeSortCtx<MergeStream> *>(ctx);
        if constexpr (std::is_pointer_v<MergeStream>) {
            return c->streams[i]->HasData() ? 1 : 0;
        } else {
            return c->streams[i].HasData() ? 1 : 0;
        }
    }

    static int32_t CompareCb(void *ctx, int32_t i, int32_t j)
    {
        auto *c = static_cast<MergeSortCtx<MergeStream> *>(ctx);
        if constexpr (std::is_pointer_v<MergeStream>) {
            return c->streams[i]->CompareTo(*c->streams[j]);
        } else {
            return c->streams[i].CompareTo(c->streams[j]);
        }
    }
};

/*
 * Adapter handle: owns the kernel tree and the adapter context so that a
 * single MergeSortDestroy releases both. Engines hold this pointer instead of
 * the opaque kernel tree, so they never include the kernel C ABI directly.
 */
template <typename MergeStream>
struct MergeSortHandle {
    OmniSubOpMergeTree *tree;       /* kernel loser tree */
    MergeSortCtx<MergeStream> *ctx; /* adapter callback context */
};

/*
 * Creates a kernel loser tree over Omni's spill streams. Returns NULL on
 * invalid args or allocation failure.
 *
 * The handle is operator-scoped; the authoritative usage is the engine wiring
 * sketch at the top of this file (init once -> Next/Advance per output call ->
 * destroy at teardown). Two consumption shapes are both valid with it:
 *   - incremental: one winner per engine call (SpillMerger::CurrentBatch);
 *   - drain:       loop until Next() returns -1 when the consumer
 *                  materializes the whole merge at once.
 * Neither shape creates or destroys the handle per call.
 */
template <typename MergeStream>
inline MergeSortHandle<MergeStream> *MergeSortInit(
    std::vector<MergeStream> &streams)
{
    auto *ctx = new MergeSortCtx<MergeStream>{streams};

    OmniSubOpMergeStreamOps ops{};
    ops.ctx = ctx;
    ops.has_data = &MergeSortCtx<MergeStream>::HasDataCb;
    ops.compare = &MergeSortCtx<MergeStream>::CompareCb;

    OmniSubOpMergeTree *tree = omni_subop_merge_sort_init(
        &ops, static_cast<int32_t>(streams.size()));
    if (tree == nullptr) {
        delete ctx;
        return nullptr;
    }
    return new MergeSortHandle<MergeStream>{tree, ctx};
}

/*
 * Returns the index of the stream whose current element is the global
 * minimum, or -1 when all streams are exhausted.
 *
 * isEqual (optional, may be NULL): when non-NULL, *isEqual is set to 1 when
 * another stream's current element ties with the winner, i.e. the next
 * emitted row will carry the same key (Omni's NextWithEqual semantics).
 *
 * The caller must advance the winner (MergeSortAdvance) before the next call.
 */
template <typename MergeStream>
inline int32_t MergeSortNext(
    MergeSortHandle<MergeStream> *handle, int32_t *isEqual = nullptr)
{
    return omni_subop_merge_sort_next(handle->tree, isEqual);
}

/*
 * Advances the winning stream past the element just returned by Next().
 *
 * Mirrors Omni's SpillMergeStream::Pop() (SpillMerger::Pop() calls it after
 * each consumed row). It must be called before the next Next(), otherwise the
 * tree keeps selecting the same element. Advancement is not a kernel callback:
 * it can read the next spill batch and fail, which is engine I/O that the
 * engine-free kernel must not perform. The engine wiring advances through its
 * own SpillMerger::Pop() path instead; this helper exists for standalone
 * consumption (value types use their own Advance(); the engine's pointer
 * types use Pop()).
 */
template <typename MergeStream>
inline void MergeSortAdvance(
    MergeSortHandle<MergeStream> *handle, int32_t streamIdx)
{
    if constexpr (std::is_pointer_v<MergeStream>) {
        handle->ctx->streams[streamIdx]->Pop();
    } else {
        handle->ctx->streams[streamIdx].Advance();
    }
}

/* Releases the kernel tree, the adapter context and the handle. */
template <typename MergeStream>
inline void MergeSortDestroy(MergeSortHandle<MergeStream> *handle)
{
    if (handle == nullptr) {
        return;
    }
    omni_subop_merge_sort_destroy(handle->tree);
    delete handle->ctx;
    delete handle;
}

/*
 * Destroying a null handle is a no-op, so callers may pass nullptr directly
 * without spelling out the handle type (the template above cannot deduce
 * MergeStream from nullptr).
 */
inline void MergeSortDestroy(std::nullptr_t)
{
}

} // namespace sort
} // namespace subop
} // namespace omni

#endif // OMNI_SUBOP_ADAPTER_OMNIRUNTIME_MERGE_SORT_H
