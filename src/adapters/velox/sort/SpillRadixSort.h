/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: velox adapter for the spill radix sort micro-operator
 *
 * OmniSubOperator Velox adapter for omni_subop_radix_sort_lsd.
 *
 * Integrates with velox's SpillRadixSort::sort (velox/exec/SpillRadixSort.h)
 * -- the stable LSD radix sort used in the spill-merge path when
 * SpillRadixSortConfig::enabled is true (default) and the spill run has
 * >= minRows (default 1024) rows.
 *
 * The adapter reproduces the four stages of velox's SpillRadixSort:
 *   1. encode: normalized-key prefix per row (PrefixSortEncoder rules)
 *   2. buffer: [prefix | rowPointer] records, 8-byte aligned
 *   3. sort:   stable LSD radix on the prefix bytes  <- kernel core
 *   4. residual: full-row comparison within equal-prefix groups
 *      (insertion sort up to kResidualInsertionSortThreshold rows, stable
 *      bottom-up merge sort above it; velox uses gfx::timsort here)
 *
 * Stages 1, 2, 4 are velox-specific and live here; stage 3 delegates
 * to the kernel's omni_subop_radix_sort_lsd.
 *
 * Allocation / fallback
 * ---------------------
 * The kernel never allocates: its scratch buffer is caller-provided. The two
 * buffers required here (records + scratch, numRows * rowWidth bytes each) are
 * therefore obtained through RadixBufferAllocator, which the engine binds to
 * its own memory pool. velox passes memory::spillMemoryPool() so that
 *
 *   - the memory is accounted and capped by the engine, and
 *   - exhaustion raises the engine's own error (VeloxRuntimeError with
 *     kMemAllocError), which the existing catch in SpillRadixSort::sort turns
 *     into the gfx::timsort fallback.
 *
 * Without an allocator (standalone tests) the built-in std::vector path is
 * used.
 */

#ifndef OMNI_SUBOP_ADAPTER_VELOX_SPILL_RADIX_SORT_H
#define OMNI_SUBOP_ADAPTER_VELOX_SPILL_RADIX_SORT_H

#include "kernel/common/sort/radix_sort.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace omni {
namespace subop {
namespace sort {

/*
 * Buffer allocator for the two temporary buffers the radix path needs
 * (record buffer + scratch, each numRows * rowWidth bytes).
 *
 * The adapter never touches an engine memory pool directly; the engine passes
 * two function pointers so that
 *   - the buffers are accounted by the engine's own pool (velox:
 *     memory::spillMemoryPool()->allocate(bytes), which raises
 *     VeloxRuntimeError with kMemAllocError when the pool is exhausted), and
 *   - the failure *type* stays the engine's, so the engine's existing fallback
 *     keeps working unchanged (velox: the catch in SpillRadixSort::sort that
 *     falls back to gfx::timsort).
 *
 * allocate == nullptr selects the built-in std::vector path, used by the
 * standalone tests and by engines that have no memory pool.
 */
struct RadixBufferAllocator {
    void *ctx = nullptr;
    uint8_t *(*allocate)(void *ctx, uint64_t bytes) = nullptr;
    void (*free)(void *ctx, uint8_t *p, uint64_t bytes) = nullptr;
};

/*
 * Builds the [prefix | rowPointer] record buffer for the radix sort.
 *
 *   rows:          row pointers from the spill run (input, unsorted)
 *   prefixBytes:  size of the normalized key prefix per row
 *   encodeRow:    caller-provided encoder: writes the normalized key
 *                  bytes for row[i] into dst (exactly prefixBytes).
 *                  The caller applies PrefixSortEncoder rules
 *                  (sign-flip for ints, total-order for floats,
 *                  null byte with absolute position, DESC inversion).
 *   buffer:        output, numRows * rowWidth bytes, caller-allocated.
 *
 * rowWidth = align8(prefixBytes) + 8. Each record is
 * [normalizedPrefix (prefixBytes) | padding | rowPointer (8)].
 * The radix sort keys on the first prefixBytes (big-endian memcmp order).
 */
inline void BuildRadixRecords(
    const std::vector<char *> &rows,
    uint32_t prefixBytes,
    void (*encodeRow)(void *ctx, char *row, uint8_t *dst),
    void *encodeCtx,
    uint8_t *buffer)
{
    const uint32_t rowWidth = ((prefixBytes + 7) / 8) * 8 + 8;

    for (size_t i = 0; i < rows.size(); ++i) {
        uint8_t *rec = buffer + i * rowWidth;
        encodeRow(encodeCtx, rows[i], rec);
        /* Zero padding between prefix and pointer. */
        std::memset(rec + prefixBytes, 0, rowWidth - prefixBytes - 8);
        /* Row pointer as the trailing 8 bytes (little-endian is fine;
         * it is payload, not part of the sort key). */
        std::memcpy(rec + rowWidth - 8, &rows[i], 8);
    }
}

/*
 * Extracts the sorted row pointers from the record buffer after the
 * kernel's radix sort has run.
 */
inline void ExtractSortedRows(
    const uint8_t *buffer,
    uint32_t prefixBytes,
    uint32_t numRows,
    std::vector<char *> &rows /* out, resized to numRows */)
{
    const uint32_t rowWidth = ((prefixBytes + 7) / 8) * 8 + 8;
    rows.resize(numRows);
    for (uint32_t i = 0; i < numRows; ++i) {
        const uint8_t *rec = buffer + i * rowWidth;
        std::memcpy(&rows[i], rec + rowWidth - 8, 8);
    }
}

/* ------------------------------------------------------------------ */
/* Stage 4 helpers: residual ordering inside an equal-prefix group     */
/* ------------------------------------------------------------------ */

/*
 * Groups up to this size use insertion sort: below the crossover its lower
 * constant factor wins, and it is stable. Larger groups switch to a stable
 * bottom-up merge sort (O(k log k)) so that a pathological run (many rows
 * sharing one prefix, e.g. a long common VARCHAR prefix) does not degrade to
 * O(k^2). velox's own SpillRadixSort resolves the same step with gfx::timsort.
 *
 * The crossover was measured on the residual comparator (16-byte records,
 * random order): k=64 1us/2us, k=256 9us/11us, k=1024 115us/46us,
 * k=4096 1.9ms/0.22ms, k=65536 598ms/4.7ms (insertion/merge).
 */
constexpr uint32_t kResidualInsertionSortThreshold = 256;

inline char *RecordRowPtr(const uint8_t *record, uint32_t rowWidth)
{
    char *row = nullptr;
    std::memcpy(&row, record + rowWidth - 8, 8);
    return row;
}

inline void SortResidualGroupInsertion(
    uint8_t *buffer, uint32_t rowWidth, uint32_t begin, uint32_t end,
    int32_t (*residualCompare)(void *ctx, char *a, char *b), void *residualCtx)
{
    std::vector<uint8_t> keyRec(rowWidth);
    for (uint32_t j = begin + 1; j < end; ++j) {
        std::memcpy(keyRec.data(), buffer + static_cast<uint64_t>(j) * rowWidth,
                    rowWidth);
        char *keyRow = RecordRowPtr(keyRec.data(), rowWidth);

        int32_t k = static_cast<int32_t>(j) - 1;
        while (k >= static_cast<int32_t>(begin)) {
            char *prevRow = RecordRowPtr(
                buffer + static_cast<uint64_t>(k) * rowWidth, rowWidth);
            if (residualCompare(residualCtx, prevRow, keyRow) <= 0) {
                break;
            }
            std::memcpy(buffer + static_cast<uint64_t>(k + 1) * rowWidth,
                        buffer + static_cast<uint64_t>(k) * rowWidth, rowWidth);
            --k;
        }
        std::memcpy(buffer + static_cast<uint64_t>(k + 1) * rowWidth,
                    keyRec.data(), rowWidth);
    }
}

inline void SortResidualGroupMerge(
    uint8_t *buffer, uint32_t rowWidth, uint32_t begin, uint32_t end,
    std::vector<uint8_t> &scratch,
    int32_t (*residualCompare)(void *ctx, char *a, char *b), void *residualCtx)
{
    const uint32_t count = end - begin;
    const uint64_t groupBytes = static_cast<uint64_t>(count) * rowWidth;
    scratch.resize(groupBytes);

    uint8_t *src = buffer + static_cast<uint64_t>(begin) * rowWidth;
    uint8_t *dst = scratch.data();

    /* Bottom-up merge: run width 1, 2, 4, ... Buffer roles alternate between
     * the record buffer and the scratch until one run covers the group. */
    for (uint32_t width = 1; width < count; width *= 2) {
        for (uint32_t start = 0; start < count; start += 2 * width) {
            const uint32_t mid = std::min(start + width, count);
            const uint32_t stop = std::min(start + 2 * width, count);
            uint32_t left = start;
            uint32_t right = mid;
            uint32_t out = start;
            while (left < mid && right < stop) {
                char *a = RecordRowPtr(
                    src + static_cast<uint64_t>(left) * rowWidth, rowWidth);
                char *b = RecordRowPtr(
                    src + static_cast<uint64_t>(right) * rowWidth, rowWidth);
                /* Stable: ties keep the left run's record first. */
                const bool takeLeft =
                    residualCompare(residualCtx, a, b) <= 0;
                const uint32_t from = takeLeft ? left : right;
                std::memcpy(dst + static_cast<uint64_t>(out) * rowWidth,
                            src + static_cast<uint64_t>(from) * rowWidth,
                            rowWidth);
                if (takeLeft) {
                    ++left;
                } else {
                    ++right;
                }
                ++out;
            }
            while (left < mid) {
                std::memcpy(dst + static_cast<uint64_t>(out) * rowWidth,
                            src + static_cast<uint64_t>(left) * rowWidth,
                            rowWidth);
                ++left;
                ++out;
            }
            while (right < stop) {
                std::memcpy(dst + static_cast<uint64_t>(out) * rowWidth,
                            src + static_cast<uint64_t>(right) * rowWidth,
                            rowWidth);
                ++right;
                ++out;
            }
        }
        std::swap(src, dst);
    }

    /* The final pass may have landed in the scratch buffer. */
    uint8_t *groupStart = buffer + static_cast<uint64_t>(begin) * rowWidth;
    if (src != groupStart) {
        std::memcpy(groupStart, src, groupBytes);
    }
}

/*
 * Full SpillRadixSort replacement using the kernel.
 *
 *   rows:           input row pointers (will be sorted in-place)
 *   prefixBytes:   normalized key prefix size
 *   encodeRow:     per-row key encoder (PrefixSortEncoder rules)
 *   encodeCtx:     context for encodeRow
 *   ascending:      1 = ascending
 *   residualCompare: optional; when non-NULL, called for consecutive
 *                     rows with identical prefixes to determine the
 *                     true ordering (maps to RowContainer::compare in
 *                     the velox integration). Signature:
 *                     int32_t(void *ctx, char *a, char *b) -> -1/0/1.
 *   allocator:      optional; binds the temporary buffers to the engine's
 *                     memory pool. When empty, std::vector is used.
 *
 * Returns OMNI_SUBOP_OK or error. Allocation failures raised by the
 * allocator (e.g. velox's VeloxRuntimeError) propagate to the caller
 * unchanged, so the engine's own fallback stays in charge.
 */
inline int32_t SpillRadixSortViaKernel(
    std::vector<char *> &rows,
    uint32_t prefixBytes,
    void (*encodeRow)(void *ctx, char *row, uint8_t *dst),
    void *encodeCtx,
    int32_t ascending,
    int32_t (*residualCompare)(void *ctx, char *a, char *b) = nullptr,
    void *residualCtx = nullptr,
    const RadixBufferAllocator &allocator = RadixBufferAllocator{})
{
    if (rows.empty() || prefixBytes == 0) {
        return OMNI_SUBOP_OK;
    }
    const uint32_t rowWidth = ((prefixBytes + 7) / 8) * 8 + 8;
    const uint64_t bytes = static_cast<uint64_t>(rows.size()) * rowWidth;

    /* Stage 1+2 storage: engine pool when provided, std::vector otherwise. */
    uint8_t *buffer = nullptr;
    uint8_t *temp = nullptr;
    std::vector<uint8_t> ownedBuffer;
    std::vector<uint8_t> ownedTemp;
    if (allocator.allocate != nullptr) {
        buffer = allocator.allocate(allocator.ctx, bytes);
        if (buffer == nullptr) {
            return OMNI_SUBOP_ERR_ENOMEM;
        }
        temp = allocator.allocate(allocator.ctx, bytes);
        if (temp == nullptr) {
            allocator.free(allocator.ctx, buffer, bytes);
            return OMNI_SUBOP_ERR_ENOMEM;
        }
    } else {
        ownedBuffer.resize(bytes);
        ownedTemp.resize(bytes);
        buffer = ownedBuffer.data();
        temp = ownedTemp.data();
    }

    auto release = [&allocator, &buffer, &temp, bytes]() {
        if (allocator.free != nullptr) {
            if (temp != nullptr) {
                allocator.free(allocator.ctx, temp, bytes);
                temp = nullptr;
            }
            if (buffer != nullptr) {
                allocator.free(allocator.ctx, buffer, bytes);
                buffer = nullptr;
            }
        }
    };

    BuildRadixRecords(rows, prefixBytes, encodeRow, encodeCtx, buffer);

    /* Stage 3: kernel stable LSD radix sort (no allocation inside). */
    int32_t rc = omni_subop_radix_sort_lsd(
        buffer, temp,
        static_cast<uint32_t>(rows.size()),
        prefixBytes, rowWidth, ascending);
    if (rc != OMNI_SUBOP_OK) {
        release();
        return rc;
    }

    /* Stage 4: residual comparison for equal-prefix groups. */
    if (residualCompare != nullptr) {
        const uint32_t n = static_cast<uint32_t>(rows.size());
        /* Grown on demand by the merge path; empty while only small groups
         * are seen. */
        std::vector<uint8_t> mergeScratch;
        uint32_t groupStart = 0;
        for (uint32_t i = 1; i <= n; ++i) {
            bool isEqual = false;
            if (i < n) {
                const uint8_t *prev = buffer + static_cast<uint64_t>(i - 1) * rowWidth;
                const uint8_t *curr = buffer + static_cast<uint64_t>(i) * rowWidth;
                isEqual = std::memcmp(prev, curr, prefixBytes) == 0;
            }
            if (!isEqual) {
                const uint32_t groupSize = i - groupStart;
                if (groupSize > 1) {
                    if (groupSize <= kResidualInsertionSortThreshold) {
                        SortResidualGroupInsertion(
                            buffer, rowWidth, groupStart, i, residualCompare,
                            residualCtx);
                    } else {
                        SortResidualGroupMerge(
                            buffer, rowWidth, groupStart, i, mergeScratch,
                            residualCompare, residualCtx);
                    }
                }
                groupStart = i;
            }
        }
    }

    /* Write back the sorted row pointers. */
    ExtractSortedRows(buffer, prefixBytes, static_cast<uint32_t>(rows.size()),
                      rows);
    release();
    return OMNI_SUBOP_OK;
}

} // namespace sort
} // namespace subop
} // namespace omni

#endif // OMNI_SUBOP_ADAPTER_VELOX_SPILL_RADIX_SORT_H
