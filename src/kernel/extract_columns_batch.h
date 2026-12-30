/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: multi-column batch string extraction micro-operator C ABI
 *
 * OmniSubOperator micro-operator: batch extraction of several string columns
 * from row-oriented containers into flat/offsets-based string output vectors.
 *
 * `omni_subop_extract_strings_batch` extracts one column per call, so an
 * engine that needs several columns of the same rows resolves the rows and
 * classifies them once per column. This entry extracts every column in one
 * call: the engine adapter walks each row once and reports all columns
 * together, including which ones are null.
 *
 * The sinks are the ones of the single-column micro-operator (one per
 * column); see extract_strings_batch.h and string_types.h for their
 * contracts. Only the out-of-line kinds are produced: the engine adapter
 * decodes its own row format into CONTIGUOUS or BLOCKED refs.
 */

#ifndef OMNI_SUBOP_COLUMNS_BATCH_H
#define OMNI_SUBOP_COLUMNS_BATCH_H

#include <stdint.h>

#include "kernel/common/error_code.h"
#include "kernel/common/export.h"
#include "kernel/common/string_types.h"
#include "kernel/extract_strings_batch.h"

#ifdef __cplusplus
extern "C" {
#endif

/* C ABI version of this micro-operator. The multi-column entry shares the
 * string types (OmniSubOpStringRef/Sink/Accessor) with ExtractStringsBatch and
 * is shipped in the same library, so its version is the library ABI version
 * (and moves together with the library SOVERSION). */
#define OMNI_SUBOP_COLUMNS_ABI_VERSION OMNI_SUBOP_ABI_VERSION

typedef struct OmniSubOpExtractColumnsArgs {
    /* Row pointers. Entries may be NULL (a row that is null in every
     * column). */
    const char *const *rows;
    /* Optional gather map, as in OmniSubOpExtractStringsArgs. */
    const int32_t *rowNumbers;
    /* Number of output rows. */
    int32_t numRows;
    /* Number of string columns extracted per row; must be positive. */
    int32_t numColumns;

    void *ctx;
    /* Locates every column of a run of rows.
     *
     * `rows` holds `numRows` non-NULL row pointers and `indices` the result
     * index of each; for the k-th row the callback writes `numColumns` refs
     * to out[indices[k] * numColumns .. indices[k] * numColumns + numColumns),
     * one per column in column order.
     *
     * There is no separate null callback: nulls are reported here, in the
     * refs. Two rules tell a null apart from a failure, and every adapter
     * has to follow both:
     *
     * - a ref whose kind is OMNI_SUBOP_STRING_INVALID is a null value of
     *   that row and column; its other fields are ignored;
     * - the return value reports errors only: 0 on success, a negative
     *   value when the row could not be read. It must never be used to
     *   report a null.
     *
     * Every non-null ref must be a CONTIGUOUS or a BLOCKED ref (see
     * OmniSubOpStringKind). Must not allocate or block. */
    int32_t (*locateRun)(
            void *ctx,
            const char *const *rows,
            const int32_t *indices,
            int32_t numRows,
            int32_t numColumns,
            OmniSubOpStringRef *out);

    /* One sink per column, in column order. */
    OmniSubOpStringSink *sinks;
    /* OMNI_SUBOP_FLAG_* bits, as in OmniSubOpExtractStringsArgs. */
    uint32_t flags;
} OmniSubOpExtractColumnsArgs;

/*
 * Extracts `numRows` rows and `numColumns` string columns into the sinks,
 * with the same two-pass strategy as omni_subop_extract_strings_batch: one
 * scan pass that classifies every (row, column) and sums the bytes of each
 * column, then one emit pass per column, after that column's single
 * reservation.
 *
 * On success the output is complete. `results`, when not NULL, receives one
 * OmniSubOpExtractStringsResult per column; its counters describe that
 * column. On error the output may be partially written: callers must treat
 * the whole call as failed.
 */
OMNI_SUBOP_API int32_t omni_subop_extract_columns_batch(
        const OmniSubOpExtractColumnsArgs *args,
        OmniSubOpExtractStringsResult *results);

#ifdef __cplusplus
} // extern "C"
#endif

#endif /* OMNI_SUBOP_COLUMNS_BATCH_H */
