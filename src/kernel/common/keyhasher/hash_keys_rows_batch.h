/*
 * OmniSubOperator - Micro-operator library for OmniRuntime and Velox
 * keyHasher micro-operator: row-form C ABI (v1).
 *
 * This entry shares the same packing + XXH3 core as the column-form
 * entry; it reads values from RowContainer rows via RowColInfo
 * (offset/nullByte/nullMask) instead of column arrays.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_HASH_KEYS_ROWS_BATCH_H
#define OMNI_SUBOP_HASH_KEYS_ROWS_BATCH_H

#include <stddef.h>
#include <stdint.h>

#include "kernel/common/export.h"
#include "version.h"
#include "hash_keys_batch.h"  /* Shares ColType, Algo, Combine, Result */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Row-form column metadata (ref: opDev XXHashRowColInfo,
 *       HashTable.cpp:1351) ----
 * Describes each key column's physical position within a RowContainer row. */
typedef struct OmniSubOpRowColInfo {
    OmniSubOpColType  col_type;      /* FIXED / VARLEN / PREHASHED */
    int32_t           element_size;  /* FIXED only */
    int32_t           offset;        /* Column value's byte offset within the row.
                                        VARLEN: StringView position (adapter
                                        normalizes + pre-hashes into the
                                        prehashed matrix before hashing).
                                        PREHASHED: complex value position
                                        (adapter pre-hashes into the matrix). */
    int32_t           null_byte;     /* Null flag's byte offset within the row */
    uint8_t           null_mask;     /* Bit mask for the null flag */
} OmniSubOpRowColInfo;

/* ---- Row-form call arguments ---- */
typedef struct OmniSubOpHashRowsArgs {
    const char* const*         rows;     /* Row pointer array (RowContainer rows) */
    int32_t                    num_rows;
    int32_t                    num_keys;
    const OmniSubOpRowColInfo* cols;     /* Per-column row layout */
    /* Pre-hash matrix for non-FIXED columns (row-major num_rows x num_keys).
     * The ADAPTER fills entries for VARLEN and complex columns: varlen via
     * contiguous normalization + XXH3 over the string bytes, complex via the
     * engine serde hash — both identical to the column-form PER_COLUMN math
     * for the same key (design doc §6.4.3: engine behavior stays in the
     * adapter, kernel has zero callbacks). Entries for null rows are unused
     * (the kernel null-checks the row itself). Required whenever any column
     * is not OMNI_SUBOP_COL_FIXED. */
    const uint64_t*            prehashed;
    OmniSubOpHashAlgo          algo;     /* Same table-level state as column-form */
    uint64_t*                  hashes;   /* Output: at least num_rows */
} OmniSubOpHashRowsArgs;

/*
 * Row-form entry: same packing + XXH3 as column-form, reading values
 * from RowContainer rows. Shares the same core; identical outputs to
 * the column-form entry for the same table (locked by tests).
 *
 * Variable-length data: adapter normalizes to contiguous (via
 * HashStringAllocator::contiguousString) before hashing — the kernel
 * never sees non-contiguous strings.
 *
 * Returns OMNI_SUBOP_OK or a negative error code.
 */
OMNI_SUBOP_API int32_t omni_subop_hash_keys_rows_batch(
    const OmniSubOpHashRowsArgs* args,
    OmniSubOpHashKeysResult* result);

#ifdef __cplusplus
}
#endif

#endif /* OMNI_SUBOP_HASH_KEYS_ROWS_BATCH_H */
