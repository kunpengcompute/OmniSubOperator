/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: batch string extraction micro-operator C ABI
 *
 * OmniSubOperator micro-operator: batch extraction of string columns from
 * row-oriented containers into flat/offsets-based string output vectors.
 *
 * This header is the engine-agnostic C ABI. Engines must not implement it
 * directly; use the provided adapters:
 *   - adapters/velox/ExtractStringsBatch.h        (facebook velox)
 *   - adapters/omniruntime/ExtractStringsBatch.h  (OmniOperator / omniruntime)
 */

#ifndef OMNI_SUBOP_STRINGS_BATCH_H
#define OMNI_SUBOP_STRINGS_BATCH_H

#include <stdint.h>

#include "kernel/common/error_code.h"
#include "kernel/common/export.h"
#include "kernel/common/string_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* C ABI version of this micro-operator. Bumped whenever the layout or the
 * contract of the types below changes, and kept in sync with the library
 * SOVERSION so a mismatched header/library pairing fails at link or load time
 * instead of corrupting memory. v5: BLOCKED string kind, isNull/isNullRun
 * accessor callbacks, args.flags and result.blockedRows. */
#define OMNI_SUBOP_ABI_VERSION 5u

/* args.flags bits */
/* The OMNI_SUBOP_STRING_BLOCKED payloads of this batch are bit-inverted, which
 * is how arrow-row stores descending sort options. The flag is per batch
 * because every row of a batch shares one RowConverter / SortOptions. */
#define OMNI_SUBOP_FLAG_BLOCKED_DESCENDING (1u << 0)

typedef struct OmniSubOpExtractStringsArgs {
    /* Row pointers. Entries may be NULL (null row). */
    const char *const *rows;
    /* Optional gather map. When non-NULL, rows[rowNumbers[i]] is extracted and
     * the array must hold `numRows` entries; a negative entry selects a null
     * output row. */
    const int32_t *rowNumbers;
    /* Number of output rows. */
    int32_t numRows;
    /* Byte offset of the string field inside a row. */
    int32_t offset;
    /* Byte offset of the row's null flags and the bit mask (low 8 bits used). */
    int32_t nullByte;
    uint32_t nullMask;
    /* When 0, null flag bytes are not inspected (callers guarantee no nulls);
     * NULL row pointers are always treated as null. */
    int32_t hasNulls;
    /* First result index to write. Indices before it are left untouched. */
    int32_t resultOffset;
    OmniSubOpStringAccessor accessor;
    OmniSubOpStringSink sink;
    /* v5: bit flags, see OMNI_SUBOP_FLAG_*. Appended at the end of the struct,
     * so source that zero-initializes the args keeps working; binaries must be
     * rebuilt, which the SOVERSION bump enforces. */
    uint32_t flags;
} OmniSubOpExtractStringsArgs;

/* Optional execution counters; may be NULL. */
typedef struct OmniSubOpExtractStringsResult {
    int32_t numRows;
    uint32_t nullRows;
    uint64_t totalBytes;
    uint32_t inlineRows;
    uint32_t contiguousRows;
    uint32_t multiPieceRows;
    /* v5: rows decoded from OMNI_SUBOP_STRING_BLOCKED payloads. */
    uint32_t blockedRows;
} OmniSubOpExtractStringsResult;

/*
 * Extracts `args->numRows` strings into the sink using a two-pass strategy:
 *   1. scan: resolve rows, apply null semantics, classify strings and sum the
 *      total out-of-line byte count;
 *   2. emit: reserve the buffer once, then copy (memcpy or NEON for long
 *      strings) and emit each result slot in index order.
 *
 * Returns OMNI_SUBOP_OK or a negative error code. On error the output may be
 * partially written; callers should treat it as fatal.
 */
OMNI_SUBOP_API int32_t omni_subop_extract_strings_batch(
    const OmniSubOpExtractStringsArgs *args,
    OmniSubOpExtractStringsResult *result);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // OMNI_SUBOP_STRINGS_BATCH_H
