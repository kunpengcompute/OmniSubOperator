/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: LSD/MSD radix sort micro-operator C ABI
 *
 * OmniSubOperator sort micro-operator: LSD and MSD radix sort.
 *
 * Extracted from Omni's RadixSort.h (RadixSortLSD / RadixSortMSD).
 * The algorithm operates on raw byte arrays where each record is
 * rowWidth bytes and the sort key occupies the first sortingBytes
 * bytes - engine-independent by construction. The sort is STABLE
 * (LSD) and moves whole records (the caller's row content).
 *
 * Omni currently ships this behind adaptivityThreshold=-1 (disabled);
 * the kernel makes it available to both engines without further porting.
 */

#ifndef OMNI_SUBOP_RADIX_SORT_H
#define OMNI_SUBOP_RADIX_SORT_H

#include <stdint.h>

#include "kernel/common/export.h"
#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * LSD radix sort: sortingBytes passes of 256-bucket counting sort,
 * least-significant byte first. Stable.
 *
 *   data:        numRows records of rowWidth bytes each; the first
 *                sortingBytes of each record form the sort key
 *                (big-endian comparison semantics: byte 0 is the
 *                most significant).
 *   temp:        scratch of at least numRows * rowWidth bytes.
 *   ascending:   1 = ascending key order, 0 = descending.
 *
 * After the call, data holds the sorted records. Returns
 * OMNI_SUBOP_OK or a negative error code.
 */
OMNI_SUBOP_API int32_t omni_subop_radix_sort_lsd(
    uint8_t *data,
    uint8_t *temp,
    uint32_t numRows,
    uint32_t sortingBytes,
    uint32_t rowWidth,
    int32_t ascending);

/*
 * MSD radix sort: buckets by the most-significant byte of the range, then
 * recurses per bucket. Mirrors the two optimizations of Omni's RadixSortMSD:
 *
 *   - a byte that is constant across the range is skipped without a scatter
 *     pass (long common prefixes are cheap), and
 *   - a bucket smaller than 1M rows is finished with a stable LSD pass
 *     sequence instead of deeper recursion.
 *
 * Same parameter contract as LSD: byte 0 of the key is the most significant.
 * The implementation scatters stably, so records with equal keys keep their
 * relative order.
 */
OMNI_SUBOP_API int32_t omni_subop_radix_sort_msd(
    uint8_t *data,
    uint8_t *temp,
    uint32_t numRows,
    uint32_t sortingBytes,
    uint32_t rowWidth,
    int32_t ascending);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // OMNI_SUBOP_RADIX_SORT_H
