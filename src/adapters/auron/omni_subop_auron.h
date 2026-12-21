/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: C++ half of the Auron (arrow-row) adapter for the string
 *              micro-operator
 *
 * The kernel reads rows and writes its output through callbacks. For Auron
 * those callbacks used to be Rust functions called through the C ABI; this
 * header is the alternative: the callbacks are written in C++ and compiled
 * together with the kernel, so a batch costs one call from Rust instead of
 * two callback invocations per 64 rows, and the per-row parsing runs as a
 * plain C++ loop.
 *
 * `omni_subop_auron_extract_keys()` decodes every column of a grouping key in
 * one call: string columns through the kernel, fixed-width columns (integers,
 * dates, timestamps, booleans) directly while each row is walked once. For
 * every column it hands out the buffers the matching arrow array is made of.
 * The caller wraps them into arrow arrays and releases them with
 * `omni_subop_auron_free()`.
 *
 * Rows must come from a `RowConverter` whose sort options are the defaults
 * (ascending, nulls first) or descending with nulls first; `descending`
 * selects between the two. The layout of the key is described by one
 * `OmniSubOpAuronColumnSpec` per column, in column order.
 */

#ifndef OMNI_SUBOP_AURON_ADAPTER_H
#define OMNI_SUBOP_AURON_ADAPTER_H

#include <stdint.h>

#include "kernel/common/export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Values of the `kind` field of OmniSubOpAuronColumnSpec. */
/* A string column decoded with 32-bit offsets (arrow Utf8 / Binary). */
#define OMNI_SUBOP_AURON_STRING32 0
/* A string column decoded with 64-bit offsets (arrow LargeUtf8 / LargeBinary). */
#define OMNI_SUBOP_AURON_STRING64 (-1)
/* A signed integer of `width` bytes (1, 2, 4 or 8). Dates, times and
 * timestamps are stored in rows as integers and use this kind as well. */
#define OMNI_SUBOP_AURON_SIGNED 1
/* An unsigned integer of `width` bytes (1, 2, 4 or 8). */
#define OMNI_SUBOP_AURON_UNSIGNED 2
/* A boolean; `width` is 1. */
#define OMNI_SUBOP_AURON_BOOL 3

/* How one column of the key is encoded in the rows and decoded. */
typedef struct OmniSubOpAuronColumnSpec {
    /* One of the OMNI_SUBOP_AURON_* kind values. */
    int32_t kind;
    /* Value bytes per row: 0 for strings, 1 for booleans, the byte count of
     * the integer for the other kinds. */
    int32_t width;
} OmniSubOpAuronColumnSpec;

/* Decoded output of one column. Every buffer is aligned to 64 bytes and was
 * allocated by this adapter: release it with `omni_subop_auron_free`.
 *
 * String columns fill `values`, `offsets` and `nulls`. Fixed-width columns
 * fill `values` with `num_rows * width` bytes in the machine's byte order
 * (`offsets` stays NULL); booleans fill it with a bitmap of `num_rows` bits,
 * set for true, the rest of the last byte being zero. The bytes of a null
 * row are undefined. */
typedef struct OmniSubOpAuronColumn {
    /* Decoded bytes of all rows, back to back. NULL when there are none. */
    char *values;
    /* Number of bytes in `values`. */
    uint64_t values_len;
    /* `num_rows + 1` entries, int32_t or int64_t as requested: row i is
     * `values[offsets[i]..offsets[i + 1]]`. NULL for fixed-width columns. */
    void *offsets;
    /* Arrow validity bitmap (first row in the least significant bit, set bit
     * = valid), `num_rows` bits rounded up to a multiple of 64 bytes. NULL
     * when the column has no nulls. */
    uint8_t *nulls;
    /* Number of rows, also the length of the arrow array. */
    int32_t num_rows;
    /* Number of null rows. */
    uint32_t null_count;
} OmniSubOpAuronColumn;

/*
 * Decodes every column of `num_rows` grouping keys.
 *
 * `columns` has `num_columns` entries describing the columns of the key in
 * order. `rows[i]` holds one encoded row of `row_lengths[i]` bytes; a NULL row
 * pointer is a row that is null in every column. When `row_lengths` is not
 * NULL the adapter checks every read against it, for fixed-width values as
 * well as string sentinels and block chains. A NULL `row_lengths` is accepted
 * only when every column is a string (the 1 MiB per-column scan cap still
 * bounds the walk). `out` receives one entry per column, in column order; the
 * entries are zeroed first. `out` must not be NULL when `num_columns > 0`.
 *
 * On success the output is complete. On an error code nothing in `out` may be
 * used: everything allocated for the call has been released.
 *
 * Returns OMNI_SUBOP_OK, OMNI_SUBOP_ERR_INVALID_ARG for bad arguments (NULL
 * arrays, a negative count, an unknown kind or width), OMNI_SUBOP_ERR_ACCESSOR
 * for a row that is not a valid encoding (including one too short for its
 * columns), or OMNI_SUBOP_ERR_SINK_UNSUPPORTED when memory could not be
 * allocated.
 */
OMNI_SUBOP_API int32_t omni_subop_auron_extract_keys(
        const char *const *rows,
        const int32_t *row_lengths,
        int32_t num_rows,
        const OmniSubOpAuronColumnSpec *columns,
        int32_t num_columns,
        int32_t descending,
        OmniSubOpAuronColumn *out);

/*
 * Trusted fast path. Semantically identical to the checked entry with
 * `row_lengths == NULL`, but accepted for every column type without per-row
 * bounds checks. The caller must guarantee that every row is a valid
 * arrow-row encoding for `columns` (for example, bytes produced by Arrow's
 * `RowConverter`), including well-formed string block chains and enough bytes
 * for every fixed-width column. Passing arbitrary or truncated bytes is
 * undefined behavior; use omni_subop_auron_extract_keys for untrusted input.
 *
 * `input_bytes_hint` is an allocation hint for the decoded string bytes of the
 * batch, normally the sum of the encoded row lengths. It is not a safety invariant:
 * a single-string schema uses it to size the output buffer and decode/copy in one
 * pass without a temporary per-row slot array. A too-small hint makes the fused
 * path fail and fall back; 0 keeps the generic two-pass kernel.
 */
OMNI_SUBOP_API int32_t omni_subop_auron_extract_keys_trusted(
        const char *const *rows,
        int32_t num_rows,
        const OmniSubOpAuronColumnSpec *columns,
        int32_t num_columns,
        int32_t descending,
        uint64_t input_bytes_hint,
        OmniSubOpAuronColumn *out);

/* Releases a buffer obtained from the functions above. NULL is ignored. */
OMNI_SUBOP_API void omni_subop_auron_free(void *ptr);

#ifdef __cplusplus
} // extern "C"
#endif

#endif /* OMNI_SUBOP_AURON_ADAPTER_H */