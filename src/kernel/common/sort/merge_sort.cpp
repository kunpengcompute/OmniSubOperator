/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: loser tree k-way merge implementation
 *
 * OmniSubOperator sort micro-operator: LoserTree implementation.
 *
 * Direct port of Omni spill/loser_tree.h:11-243. The tree is a complete
 * binary tournament: leaves are streams, each internal node stores the
 * LOSER of its subtree; the winner propagates to the root implicitly.
 * After consuming the winner, only its leaf-to-root path (O(log k)) is
 * re-evaluated.
 */

#include "merge_sort.h"

#include <cstring>
#include <vector>

constexpr uint16_t kEmpty = 0xFFFF; /* matches Omni's EMPTY sentinel */

/* Definition of the opaque handle declared in MergeSort.h. It must live at
 * global scope: the header's typedef names a global type, so defining it
 * inside an anonymous namespace would create an unrelated type. */
struct OmniSubOpMergeTree {
    OmniSubOpMergeStreamOps ops;
    int32_t numStreams;
    int32_t firstStream;         /* index of the first leaf */
    std::vector<uint16_t> values; /* internal nodes: loser stream index or kEmpty */
    std::vector<uint8_t> equals;  /* per-node: winner == loser flag (WithEqual variant) */
    uint16_t lastIdx = kEmpty;
};

namespace {

inline uint16_t Parent(uint16_t node)
{
    return static_cast<uint16_t>((node - 1) / 2);
}

inline uint16_t LeftChild(uint16_t node)
{
    return static_cast<uint16_t>(node * 2 + 1);
}

inline uint16_t RightChild(uint16_t node)
{
    return static_cast<uint16_t>(node * 2 + 2);
}

/* Leaf check: stream index <-> leaf index conversion. */
inline int32_t LeafToStream(uint16_t node, int32_t firstStream)
{
    return node - firstStream;
}

inline uint16_t StreamToLeaf(int32_t stream, int32_t firstStream)
{
    return static_cast<uint16_t>(stream + firstStream);
}

int32_t CompareStreams(OmniSubOpMergeTree *t, int32_t a, int32_t b)
{
    return t->ops.compare(t->ops.ctx, a, b);
}

bool HasData(OmniSubOpMergeTree *t, int32_t stream)
{
    return t->ops.has_data(t->ops.ctx, stream) != 0;
}

/* --- initial build (Omni LoserTree::First) --- */
uint16_t BuildFirst(OmniSubOpMergeTree *t, uint16_t node)
{
    if (node >= t->firstStream) {
        int32_t s = LeafToStream(node, t->firstStream);
        return (s < t->numStreams &&HasData(t, s)) ? static_cast<uint16_t>(s) : kEmpty;
    }
    uint16_t left = BuildFirst(t, LeftChild(node));
    uint16_t right = BuildFirst(t, RightChild(node));
    if (left == kEmpty) {
        return right;
    }
    if (right == kEmpty) {
        return left;
    }
    /* Winner advances; loser is stored at this node. */
    if (CompareStreams(t, left, right) <= 0) {
        t->values[node] = right;
        return left;
    }
    t->values[node] = left;
    return right;
}

/* --- initial build with equal tracking (Omni FirstWithEqual) --- */
uint16_t BuildFirstWithEqual(OmniSubOpMergeTree *t, uint16_t node, bool &isEqual)
{
    if (node >= t->firstStream) {
        isEqual = false;
        int32_t s = LeafToStream(node, t->firstStream);
        return (s < t->numStreams &&HasData(t, s)) ? static_cast<uint16_t>(s) : kEmpty;
    }
    bool le = false, re = false;
    uint16_t left = BuildFirstWithEqual(t, LeftChild(node), le);
    uint16_t right = BuildFirstWithEqual(t, RightChild(node), re);
    if (left == kEmpty) {
        isEqual = re;
        return right;
    }
    if (right == kEmpty) {
        isEqual = le;
        return left;
    }
    int32_t r = CompareStreams(t, left, right);
    if (r == 0) {
        t->values[node] = right;
        t->equals[node] = re;
        isEqual = true;
        return left;
    }
    if (r < 0) {
        t->values[node] = right;
        t->equals[node] = re;
        isEqual = le;
        return left;
    }
    t->values[node] = left;
    t->equals[node] = le;
    isEqual = re;
    return right;
}

/* --- path update after winner consumed (Omni Propagate) --- */
uint16_t Propagate(OmniSubOpMergeTree *t, uint16_t node, uint16_t value)
{
    while (t->values[node] == kEmpty) {
        if (node == 0) {
            return value;
        }
        node = Parent(node);
    }
    for (;;) {
        if (t->values[node] == kEmpty) {
            /* do nothing */
        } else if (value == kEmpty) {
            value = t->values[node];
            t->values[node] = kEmpty;
        } else if (CompareStreams(t, t->values[node], value) < 0) {
            std::swap(value, t->values[node]);
        } else {
            /* do nothing */
        }
        if (node == 0) {
            return value;
        }
        node = Parent(node);
    }
}

/* --- path update with equal tracking (Omni PropagateWithEqual) --- */
uint16_t PropagateWithEqual(OmniSubOpMergeTree *t, uint16_t node, uint16_t value, bool &isEqual)
{
    isEqual = false;
    while (t->values[node] == kEmpty) {
        if (node == 0) {
            return value;
        }
        node = Parent(node);
    }
    for (;;) {
        if (t->values[node] == kEmpty) {
            /* do nothing */
        } else if (value == kEmpty) {
            value = t->values[node];
            isEqual = t->equals[node] != 0;
            t->values[node] = kEmpty;
            t->equals[node] = 0;
        } else {
            int32_t r = CompareStreams(t, t->values[node], value);
            if (r == 0) {
                isEqual = true;
            } else if (r < 0) {
                uint16_t tmpNode = t->values[node];
                uint8_t tmpEq = t->equals[node];
                t->values[node] = value;
                t->equals[node] = isEqual ? 1 : 0;
                value = tmpNode;
                isEqual = tmpEq != 0;
            }
        }
        if (node == 0) {
            return value;
        }
        node = Parent(node);
    }
}

} // namespace

extern "C" {

OMNI_SUBOP_API OmniSubOpMergeTree *omni_subop_merge_sort_init(
    const OmniSubOpMergeStreamOps *ops, int32_t numStreams)
{
    if (ops == nullptr || ops->ctx == nullptr || numStreams <= 0
        || ops->has_data == nullptr || ops->compare == nullptr
        || numStreams > 0xFFFE /* uint16_t stream index limit */) {
        return nullptr;
    }

    auto *t = new (std::nothrow) OmniSubOpMergeTree();
    if (t == nullptr) {
        return nullptr;
    }
    t->ops = *ops;
    t->numStreams = numStreams;

    /* Tree sizing: same as Omni LoserTree constructor. */
    int32_t mergeSize = numStreams;
    int32_t sizePerLevel = 1;
    int32_t size = 0;
    while (mergeSize > sizePerLevel) {
        size += sizePerLevel;
        sizePerLevel *= 2;
    }
    auto nextPow2 = [](int32_t n) -> int32_t {
        if (n <= 1) return n;
        int32_t p = 1;
        while (p < n) p *= 2;
        return p;
    };
    if (mergeSize == nextPow2(mergeSize)) {
        t->firstStream = size;
    } else {
        int32_t secondLast = sizePerLevel / 2;
        int32_t overflow = mergeSize - secondLast;
        t->firstStream = (size - secondLast) + overflow;
    }
    t->values.assign(t->firstStream, kEmpty);
    t->equals.assign(t->firstStream, 0);
    t->lastIdx = kEmpty;

    return t;
}

OMNI_SUBOP_API int32_t omni_subop_merge_sort_next(
    OmniSubOpMergeTree *t, int32_t *isEqual)
{
    if (t == nullptr) {
        return -1;
    }

    const bool wantEqual = isEqual != nullptr;

    if (t->lastIdx == kEmpty) {
        /* First call: build the tournament. */
        if (t->values.empty()) {
            /* Single stream: no tree needed. lastIdx stays kEmpty so that
             * every call re-checks has_data, as Omni's LoserTree does; a set
             * lastIdx would send the next call into the tournament path,
             * which indexes the (empty) node array. */
            if (t->numStreams == 1 && HasData(t, 0)) {
                if (wantEqual) *isEqual = 0;
                return 0;
            }
            if (wantEqual) *isEqual = 0;
            return -1;
        }
        if (wantEqual) {
            bool eq = false;
            t->lastIdx = BuildFirstWithEqual(t, 0, eq);
            *isEqual = eq ? 1 : 0;
        } else {
            t->lastIdx = BuildFirst(t, 0);
        }
    } else {
        /* Subsequent: propagate the consumed winner's leaf up. */
        uint16_t value = (t->lastIdx < t->numStreams &&HasData(t, t->lastIdx))
            ? t->lastIdx : kEmpty;
        if (wantEqual) {
            bool eq = false;
            t->lastIdx = PropagateWithEqual(
                t, Parent(StreamToLeaf(t->lastIdx, t->firstStream)), value, eq);
            *isEqual = eq ? 1 : 0;
        } else {
            t->lastIdx = Propagate(
                t, Parent(StreamToLeaf(t->lastIdx, t->firstStream)), value);
        }
    }

    if (t->lastIdx == kEmpty) {
        if (wantEqual) *isEqual = 0;
        return -1;
    }
    return t->lastIdx;
}

OMNI_SUBOP_API void omni_subop_merge_sort_destroy(OmniSubOpMergeTree *t)
{
    delete t;
}

} // extern "C"
