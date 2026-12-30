/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: velox adapter for the quicksort micro-operator
 *
 * OmniSubOperator Velox adapter for omni_subop_quick_sort.
 *
 * Include this header from the Velox plugin translation unit
 * (plugins/velox/SortVeloxPlugin.cpp). Maps velox's contiguous-record
 * model ([prefix | payload] rows of entrySize bytes) to the kernel's
 * callback-based 3-way quicksort, replacing PrefixSortRunner::quickSort.
 *
 * Comparison is memcmp over the first prefixSize bytes of each row
 * (velox's normalized key); swap is a 3-memcpy record exchange, identical
 * to PrefixSortRunner::swap.
 */

#ifndef OMNI_SUBOP_ADAPTER_VELOX_QUICK_SORT_H
#define OMNI_SUBOP_ADAPTER_VELOX_QUICK_SORT_H

#include "kernel/common/sort/quick_sort.h"

#if defined(OMNI_SUBOP_INLINE_CORE)
#include "kernel/common/sort/QuickSortCore.h"
#endif

#include <cstring>
#include <utility>

namespace omni {
namespace subop {
namespace sort {

struct PrefixRecordCtx {
    char *base;           /* first record */
    uint64_t entrySize;   /* bytes per record */
    uint32_t prefixSize;  /* memcmp prefix bytes */
    char *swapBuf;        /* >= entrySize bytes */
};

inline void PrefixRecordGetKey(void *ctx, int32_t i, void *buf)
{
    auto *c = static_cast<PrefixRecordCtx *>(ctx);
    std::memcpy(buf, c->base + i * c->entrySize, c->prefixSize);
}

inline int32_t PrefixRecordCompareKey(void *ctx, int32_t i, const void *buf)
{
    auto *c = static_cast<PrefixRecordCtx *>(ctx);
    return std::memcmp(c->base + i * c->entrySize, buf, c->prefixSize);
}

inline int32_t PrefixRecordCompare(void *ctx, int32_t i, int32_t j)
{
    auto *c = static_cast<PrefixRecordCtx *>(ctx);
    return std::memcmp(c->base + i * c->entrySize,
                       c->base + j * c->entrySize,
                       c->prefixSize);
}

inline void PrefixRecordSwap(void *ctx, int32_t i, int32_t j)
{
    auto *c = static_cast<PrefixRecordCtx *>(ctx);
    char *a = c->base + i * c->entrySize;
    char *b = c->base + j * c->entrySize;
    std::memcpy(c->swapBuf, a, c->entrySize);
    std::memcpy(a, b, c->entrySize);
    std::memcpy(b, c->swapBuf, c->entrySize);
}

inline void PrefixRecordRangeSwap(void *ctx, int32_t i, int32_t j, int32_t n)
{
    auto *c = static_cast<PrefixRecordCtx *>(ctx);
    for (int32_t k = 0; k < n; ++k) {
        char *a = c->base + (i + k) * c->entrySize;
        char *b = c->base + (j + k) * c->entrySize;
        std::memcpy(c->swapBuf, a, c->entrySize);
        std::memcpy(a, b, c->entrySize);
        std::memcpy(b, c->swapBuf, c->entrySize);
    }
}


/*
 * Sorts numRows contiguous records in-place. Drop-in replacement for
 * PrefixSortRunner::quickSort(start, end, compare):
 *
 *   QuickSortPrefix(start, end, entrySize, swapBuffer, prefixSize);
 */
inline int32_t QuickSortPrefix(
    char *start, char *end,
    uint64_t entrySize, char *swapBuffer,
    uint32_t prefixSize)
{
    const int64_t totalBytes = end - start;
    if (totalBytes <= 0 || entrySize == 0 || prefixSize == 0
        || prefixSize > entrySize || swapBuffer == nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    const int32_t numRows = static_cast<int32_t>(totalBytes / entrySize);
    if (numRows <= 1) {
        return OMNI_SUBOP_OK;
    }

    PrefixRecordCtx ctx{start, entrySize, prefixSize, swapBuffer};

    OmniSubOpQuickSortArgs args{};
    args.ctx = &ctx;
    args.num_elements = numRows;
    args.key_buf_size = prefixSize;
    args.get_key = &PrefixRecordGetKey;
    args.compare_key = &PrefixRecordCompareKey;
    args.compare = &PrefixRecordCompare;
    args.swap = &PrefixRecordSwap;
    args.range_swap = &PrefixRecordRangeSwap;
    args.batch_compare_key = nullptr;
    args.batch_results = nullptr;
#if defined(OMNI_SUBOP_INLINE_CORE)
    return QuickSort(&args);
#else
    return omni_subop_quick_sort(&args);
#endif
}

} // namespace sort
} // namespace subop
} // namespace omni

#endif // OMNI_SUBOP_ADAPTER_VELOX_QUICK_SORT_H
