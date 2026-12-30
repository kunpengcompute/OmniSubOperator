/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: radix sort micro-operator implementation
 *
 * OmniSubOperator sort micro-operator: radix sort implementation.
 * LSD and MSD radix sort over big-endian key bytes (byte 0 = most
 * significant). The MSD variant carries the two optimizations of Omni's
 * RadixSortMSD:
 *
 *   1. a byte that is constant across the current range is skipped without
 *      a scatter pass (and without a copy), and
 *   2. a bucket that is smaller than kMsdSizeThreshold is finished with a
 *      stable LSD pass sequence instead of deeper recursion.
 */

#include "radix_sort.h"

#include <algorithm>
#include <cstring>

namespace {

constexpr uint32_t kRadixBuckets = 256;
constexpr uint32_t kMsdSizeThreshold = 1 << 20; /* Omni's MSD_RADIX_SORT_SIZE_THRESHOLD */

/*
 * One LSD pass: counting sort by the byte at offset `bytePos`.
 * Reads from src, writes to dst, and preserves the relative order of equal
 * bytes (stable). Returns false without touching dst when every record has the
 * same byte at `bytePos`, i.e. when this pass cannot change the order.
 */
bool LsdPass(
    uint8_t *src, uint8_t *dst,
    uint32_t numRows, uint32_t bytePos,
    uint32_t rowWidth, int32_t ascending)
{
    uint32_t counts[kRadixBuckets] = {0};

    /* Count. Descending sorts by the complemented bucket index, which turns
     * the ascending counting sort into a descending one. */
    for (uint32_t i = 0; i < numRows; ++i) {
        const uint32_t b = src[static_cast<uint64_t>(i) * rowWidth + bytePos];
        ++counts[ascending ? b : kRadixBuckets - 1 - b];
    }

    uint32_t maxCount = 0;
    for (uint32_t v = 0; v < kRadixBuckets; ++v) {
        maxCount = std::max(maxCount, counts[v]);
    }
    if (maxCount == numRows) {
        return false;
    }

    /* Prefix sums -> bucket start offsets. */
    uint32_t offsets[kRadixBuckets];
    uint32_t running = 0;
    for (uint32_t v = 0; v < kRadixBuckets; ++v) {
        offsets[v] = running;
        running += counts[v];
    }

    /* Scatter FORWARD, consuming each bucket from its start: that preserves
     * the relative order of equal bytes, which is what makes the multi-pass
     * LSD radix sort stable (and therefore correct). */
    for (uint32_t i = 0; i < numRows; ++i) {
        const uint8_t *row = src + static_cast<uint64_t>(i) * rowWidth;
        const uint32_t b = row[bytePos];
        const uint32_t idx = ascending ? b : kRadixBuckets - 1 - b;
        std::memcpy(dst + static_cast<uint64_t>(offsets[idx]) * rowWidth, row,
                    rowWidth);
        ++offsets[idx];
    }
    return true;
}

/*
 * Stable LSD over the remaining bytes [firstByte, sortingBytes): byte
 * sortingBytes-1 is the least significant byte of the whole key, so the passes
 * run from sortingBytes-1 down to firstByte. Leaves the sorted records in
 * `data`.
 */
void LsdSortRange(
    uint8_t *data, uint8_t *temp,
    uint32_t numRows, uint32_t firstByte, uint32_t sortingBytes,
    uint32_t rowWidth, int32_t ascending)
{
    uint8_t *src = data;
    uint8_t *dst = temp;
    int swapped = 0;
    for (uint32_t b = sortingBytes; b-- > firstByte;) {
        if (LsdPass(src, dst, numRows, b, rowWidth, ascending)) {
            uint8_t *t = src;
            src = dst;
            dst = t;
            swapped = !swapped;
        }
    }
    if (swapped) {
        std::memcpy(data, src, static_cast<size_t>(numRows) * rowWidth);
    }
}

/*
 * MSD recursive bucketing on the byte at bytePos; used by
 * omni_subop_radix_sort_msd.
 */
void MsdSort(
    uint8_t *data, uint8_t *temp,
    uint32_t numRows, uint32_t bytePos, uint32_t sortingBytes,
    uint32_t rowWidth, int32_t ascending)
{
    if (numRows <= 1 || bytePos >= sortingBytes) {
        return;
    }

    uint32_t counts[kRadixBuckets] = {0};
    for (uint32_t i = 0; i < numRows; ++i) {
        const uint32_t b =
            data[static_cast<uint64_t>(i) * rowWidth + bytePos];
        ++counts[ascending ? b : kRadixBuckets - 1 - b];
    }

    uint32_t maxCount = 0;
    for (uint32_t v = 0; v < kRadixBuckets; ++v) {
        maxCount = std::max(maxCount, counts[v]);
    }

    /* Constant byte: the scatter is a no-op, so descend into the next byte
     * without copying anything. This is what makes a long common prefix (a
     * partition key, a shared date, the leading keys of a composite sort)
     * cheap. */
    if (maxCount == numRows) {
        MsdSort(data, temp, numRows, bytePos + 1, sortingBytes,
                rowWidth, ascending);
        return;
    }

    uint32_t offsets[kRadixBuckets + 1];
    uint32_t running = 0;
    offsets[0] = 0;
    for (uint32_t v = 0; v < kRadixBuckets; ++v) {
        running += counts[v];
        offsets[v + 1] = running;
    }

    /* Scatter into temp. */
    for (uint32_t i = 0; i < numRows; ++i) {
        uint8_t *row = data + static_cast<uint64_t>(i) * rowWidth;
        const uint32_t b = row[bytePos];
        const uint32_t idx = ascending ? b : kRadixBuckets - 1 - b;
        std::memcpy(temp + static_cast<uint64_t>(offsets[idx]) * rowWidth, row,
                    rowWidth);
        ++offsets[idx];
    }
    /* Recompute bucket start offsets (they were consumed). */
    running = 0;
    for (uint32_t v = 0; v < kRadixBuckets; ++v) {
        offsets[v] = running;
        running += counts[v];
    }
    offsets[kRadixBuckets] = running;

    std::memcpy(data, temp, static_cast<size_t>(numRows) * rowWidth);

    /* Recurse into each bucket: large buckets keep descending (MSD), small
     * ones are finished with stable LSD over the bytes left, an equal-size
     * bucket is already ordered. */
    const uint32_t nextByte = bytePos + 1;
    if (nextByte >= sortingBytes) {
        return;
    }
    for (uint32_t v = 0; v < kRadixBuckets; ++v) {
        const uint32_t start = offsets[v];
        const uint32_t count = offsets[v + 1] - start;
        if (count <= 1) {
            continue;
        }
        uint8_t *subData = data + static_cast<uint64_t>(start) * rowWidth;
        uint8_t *subTemp = temp + static_cast<uint64_t>(start) * rowWidth;
        if (count > kMsdSizeThreshold) {
            MsdSort(subData, subTemp, count, nextByte, sortingBytes,
                    rowWidth, ascending);
        } else {
            LsdSortRange(subData, subTemp, count, nextByte, sortingBytes,
                         rowWidth, ascending);
        }
    }
}

} // namespace

extern "C" {

OMNI_SUBOP_API int32_t omni_subop_radix_sort_lsd(
    uint8_t *data, uint8_t *temp,
    uint32_t numRows, uint32_t sortingBytes,
    uint32_t rowWidth, int32_t ascending)
{
    if (data == nullptr || temp == nullptr || sortingBytes == 0
        || rowWidth < sortingBytes) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (numRows <= 1) {
        return OMNI_SUBOP_OK;
    }

    /* Omni's original: alternate between data and temp per pass,
     * tracking `swap` to know where the result ended up. A pass over a
     * constant byte is skipped (and does not swap the buffers). */
    uint8_t *src = data;
    uint8_t *dst = temp;
    int swapped = 0;
    for (uint32_t b = 0; b < sortingBytes; ++b) {
        /* LSD goes least-significant first; the caller's key is
         * big-endian (byte 0 most significant), so the first pass
         * uses the LAST byte. */
        if (LsdPass(src, dst, numRows, sortingBytes - 1 - b, rowWidth,
                    ascending)) {
            uint8_t *t = src;
            src = dst;
            dst = t;
            swapped = !swapped;
        }
    }

    /* After all passes the result is in src. If an odd number of passes ran,
     * src == temp, so copy back to data. */
    if (swapped && src != data) {
        std::memcpy(data, src, static_cast<size_t>(numRows) * rowWidth);
    }
    return OMNI_SUBOP_OK;
}

OMNI_SUBOP_API int32_t omni_subop_radix_sort_msd(
    uint8_t *data, uint8_t *temp,
    uint32_t numRows, uint32_t sortingBytes,
    uint32_t rowWidth, int32_t ascending)
{
    if (data == nullptr || temp == nullptr || sortingBytes == 0
        || rowWidth < sortingBytes) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (numRows <= 1) {
        return OMNI_SUBOP_OK;
    }
    /* MSD sorts most-significant byte first, recursing per bucket. The result
     * stays in data throughout (temp is scratch). */
    MsdSort(data, temp, numRows, 0, sortingBytes, rowWidth, ascending);
    return OMNI_SUBOP_OK;
}

} // extern "C"
