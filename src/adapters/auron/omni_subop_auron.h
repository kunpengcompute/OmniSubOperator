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
 * `omni_subop_auron_extract_strings()` decodes every string column of an
 * arrow-row batch in one call and hands out, per column, the three buffers an
 * arrow string array is made of. The caller wraps them into an arrow array
 * and releases them with `omni_subop_auron_free()`.
 *
 * Rows must come from a `RowConverter` whose sort options are the defaults
 * (ascending, nulls first) or descending with nulls first; `descending`
 * selects between the two. The layout of the grouping key is described by
 * one `column_specs` entry per column.
 */

#ifndef OMNI_SUBOP_AURON_ADAPTER_H
#define OMNI_SUBOP_AURON_ADAPTER_H

#include <stdint.h>

#include "kernel/common/export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Values of a `column_specs` entry. */
/* A string column decoded with 32-bit offsets (arrow Utf8 / Binary). */
#define OMNI_SUBOP_AURON_STRING32 0
/* A string column decoded with 64-bit offsets (arrow LargeUtf8 / LargeBinary). */
#define OMNI_SUBOP_AURON_STRING64 (-1)
/* A fixed-width column of that many payload bytes (primitives, boolean,
 * fixed-size binary, null): it is skipped. */

/* Decoded output of one string column. Every buffer is aligned to 64 bytes
 * and was allocated by this adapter: release it with `omni_subop_auron_free`. */
typedef struct OmniSubOpAuronColumn {
    /* Decoded bytes of all rows, back to back. NULL when there are none. */
    char *values;
    /* Number of bytes in `values`. */
    uint64_t values_len;
    /* `num_rows + 1` entries, int32_t or int64_t as requested: row i is
     * `values[offsets[i]..offsets[i + 1]]`. */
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
 * Decodes every string column of `num_rows` arrow-row rows.
 *
 * `column_specs` has `num_columns` entries describing the columns of the row
 * in order (see the OMNI_SUBOP_AURON_* values above); `rows[i]` holds one
 * encoded row, or NULL for a row that is null in every column. `out` receives
 * one entry per string column, in column order; the entries are zeroed first.
 *
 * On success the output is complete. On an error code nothing in `out` may be
 * used: everything allocated for the call has been released.
 *
 * Returns OMNI_SUBOP_OK, OMNI_SUBOP_ERR_INVALID_ARG for bad arguments (NULL
 * arrays, a negative count, an unknown column spec), OMNI_SUBOP_ERR_ACCESSOR
 * for a row that is not a valid encoding, or OMNI_SUBOP_ERR_SINK_UNSUPPORTED
 * when memory could not be allocated.
 */
OMNI_SUBOP_API int32_t omni_subop_auron_extract_strings(
        const char *const *rows,
        int32_t num_rows,
        const int32_t *column_specs,
        int32_t num_columns,
        int32_t descending,
        OmniSubOpAuronColumn *out);

/* Releases a buffer obtained from the function above. NULL is ignored. */
OMNI_SUBOP_API void omni_subop_auron_free(void *ptr);

#ifdef __cplusplus
} // extern "C"
#endif

#endif /* OMNI_SUBOP_AURON_ADAPTER_H */