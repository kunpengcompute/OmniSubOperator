/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: loser tree k-way merge micro-operator C ABI
 *
 * OmniSubOperator sort micro-operator: LoserTree k-way merge.
 *
 * Extracted from Omni's spill/loser_tree.h:11-243
 * (LoserTree<MergeStream, StreamIdx>). The original is a C++ template
 * parameterized on a MergeStream type providing HasData() / operator< /
 * CompareTo(other); the kernel maps those onto C callbacks so both
 * engines can use the same tournament tree for spill merging.
 *
 * The velox engine does not currently use a LoserTree (its spill merge
 * lives inside OrderBy), but the kernel exposes this algorithm so it
 * is available when needed.
 */

#ifndef OMNI_SUBOP_MERGE_SORT_H
#define OMNI_SUBOP_MERGE_SORT_H

#include <stdint.h>

#include "kernel/common/export.h"
#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Stream operations. "Stream" = one sorted run in the k-way merge.
 * All indices are in [0, numStreams).
 *
 * The kernel only *selects* the winner; it never mutates the streams. After
 * each omni_subop_merge_sort_next() that returns a valid index the caller must
 * advance that stream itself (Omni: SpillMergeStream::Pop() via
 * SpillMerger::Pop(); the adapters expose this as MergeSortAdvance) before
 * calling next() again, otherwise the same winner is returned forever.
 * Advancement may read the next batch and fail, which is engine I/O and
 * therefore stays outside the kernel -- so there is no advance callback here.
 */
typedef struct OmniSubOpMergeStreamOps {
    void *ctx;
    /* Returns 1 when stream i has a current element, 0 when exhausted. */
    int32_t (*has_data)(void *ctx, int32_t streamIdx);
    /*
     * Compares stream i's current element against stream j's current
     * element. Returns <0 / 0 / >0. Called O(log k) times per merge
     * step (tournament tree path length).
     */
    int32_t (*compare)(void *ctx, int32_t i, int32_t j);
} OmniSubOpMergeStreamOps;

/* Opaque loser tree. */
typedef struct OmniSubOpMergeTree OmniSubOpMergeTree;

/*
 * Builds a loser tree over numStreams sorted runs.
 * The initial build performs O(k) comparisons via the compare callback.
 * Returns NULL on invalid args or allocation failure.
 */
OMNI_SUBOP_API OmniSubOpMergeTree *omni_subop_merge_sort_init(
    const OmniSubOpMergeStreamOps *ops, int32_t numStreams);

/*
 * Returns the index of the stream whose current element is the global
 * minimum (the tournament winner), or -1 when all streams are
 * exhausted.
 *
 * After processing the winner's element, the caller MUST advance that stream
 * itself (Omni: SpillMergeStream::Pop(); adapters wrap it as
 * MergeSortAdvance) and then call next() again. The kernel never advances:
 * doing so could require reading the next batch, which is engine I/O.
 *
 * isEqual (optional, may be NULL): when non-NULL, *isEqual is set to
 * 1 when another stream's current element ties with the winner -- i.e. the
 * next emitted row will carry the same key -- and 0 otherwise. This is
 * Omni's LoserTree::NextWithEqual semantics, which merge consumers use to
 * detect duplicate-key groups.
 */
OMNI_SUBOP_API int32_t omni_subop_merge_sort_next(
    OmniSubOpMergeTree *tree, int32_t *isEqual /* nullable */);

/* Destroys the tree. Does NOT touch the streams (caller owns them). */
OMNI_SUBOP_API void omni_subop_merge_sort_destroy(OmniSubOpMergeTree *tree);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // OMNI_SUBOP_MERGE_SORT_H
