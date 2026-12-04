/*
 * OmniSubOperator - Micro-operator library for OmniRuntime and Velox
 * keyHasher micro-operator: column-form C ABI (v1).
 *
 * This file is the single source of truth for the public interface.
 * Both velox and omniruntime adapters include it; future Rust FFI
 * bindings should also derive from this contract.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_HASH_KEYS_BATCH_H
#define OMNI_SUBOP_HASH_KEYS_BATCH_H

#include <stddef.h>
#include <stdint.h>

#include "kernel/common/error_code.h"
#include "kernel/common/export.h"
#include "version.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Column type classification (ref: opDev XXHashColumnInfo.colType,
 *       HashTable.cpp:702) ---- */
typedef enum OmniSubOpColType {
    OMNI_SUBOP_COL_FIXED = 0,   /* Fixed-width: pack by element_size bytes */
    OMNI_SUBOP_COL_VARLEN,      /* Variable-length: string / serialized blob */
    OMNI_SUBOP_COL_PREHASHED,   /* Complex types: pre-hashed by adapter */
} OmniSubOpColType;

/* ---- Neutral variable-length descriptor ----
 * For column-form input, each string is contiguous (StringView points to
 * a contiguous buffer or is inline). For row-form variable-length data,
 * the adapter normalizes via HashStringAllocator::contiguousString()
 * before filling this descriptor (design doc §6.4.3, App-C #2). */
typedef struct OmniSubOpStringRef {
    const char* data;
    uint32_t    size;
} OmniSubOpStringRef;

/* ---- Key column encoding (matches engine column-vector tri-form) ---- */
typedef enum OmniSubOpKeyLayout {
    OMNI_SUBOP_KEY_FLAT = 0,        /* values[i] is the i-th row's value */
    OMNI_SUBOP_KEY_DICTIONARY,      /* values = dict body, indices = row->dict */
    OMNI_SUBOP_KEY_CONSTANT,        /* entire batch has one value */
} OmniSubOpKeyLayout;

/* ---- Hash algorithm (single value this version; append-only) ---- */
typedef enum OmniSubOpHashAlgo {
    OMNI_SUBOP_HASH_XXH3 = 0,   /* The sole primitive this version (D2) */
} OmniSubOpHashAlgo;

/* ---- Combine strategy ---- */
typedef enum OmniSubOpCombine {
    OMNI_SUBOP_COMBINE_PACK_FIXED = 0,  /* All-fixed columns:
                                            pack [1B flag + value] per col
                                            then XXH3 per row */
    OMNI_SUBOP_COMBINE_PER_COLUMN,      /* Mixed columns: hash each column
                                            independently, then XXH3 the
                                            per-row hash array */
} OmniSubOpCombine;

/* ---- Key column descriptor: adapter fills after inspecting engine form;
 *       kernel reads only this struct. ---- */
typedef struct OmniSubOpKeyColumn {
    OmniSubOpColType    col_type;
    int32_t             element_size;  /* FIXED only: bytes per value */
    OmniSubOpKeyLayout  layout;
    const void*         values;        /* FIXED: value array
                                          VARLEN: OmniSubOpStringRef array
                                          PREHASHED: uint64_t array
                                          DICT: dict body
                                          CONSTANT: single value */
    const int32_t*      indices;       /* DICT only: row -> dict index */
    int32_t             dict_size;     /* DICT only: dictionary cardinality */
    const uint8_t*      nulls;         /* null bitmap (1 = null, adapter-normalized) */
    int32_t             has_nulls;     /* 0 = no nulls (fast-path switch) */
} OmniSubOpKeyColumn;

/* ---- Column-form call arguments ---- */
typedef struct OmniSubOpHashKeysArgs {
    int32_t                   num_rows;
    const uint8_t*            active_rows;  /* NULL = all rows selected */
    const OmniSubOpKeyColumn* keys;
    int32_t                   num_keys;
    OmniSubOpHashAlgo         algo;         /* From engine table-level state */
    OmniSubOpCombine          combine;
    uint64_t*                 hashes;       /* Output: at least num_rows */
} OmniSubOpHashKeysArgs;

/* ---- Result receipt (status via function return value) ---- */
typedef struct OmniSubOpHashKeysResult {
    uint32_t   abi_version;    /* Lockstep with header/library/.so */
    uint64_t   packed_rows;    /* Rows hitting the packed fast path */
    uint64_t   scalar_rows;    /* Rows hitting the scalar same-math path */
    uint32_t   constant_hits;  /* Constant-column optimization hits */
    uint32_t   dictionary_hits;/* Dictionary-cache optimization hits */
} OmniSubOpHashKeysResult;

/*
 * Hashes num_keys key columns for num_rows rows into hashes[].
 *
 * Dispatch:
 *   PACK_FIXED  -> pack [per-col 1B flag + value bytes] per row
 *                  (null = [0][zeros]) -> XXH3 per row.
 *   PER_COLUMN  -> per column: XXH3(raw fixed bytes) |
 *                  XXH3(string bytes) | take prehashed u64;
 *                  null -> OMNI_SUBOP_NULL_COLUMN_HASH(0);
 *                  then XXH3 over the per-row hash array.
 *
 * Sparse active_rows selects implementation path only (NEON vs scalar,
 * same math) — never refusal.
 *
 * No fallback semantics: coverage is decided by the adapter before the
 * call; runtime errors are FATAL for the caller (must not recompute
 * natively — native math differs, recomputing would corrupt the table).
 *
 * Returns OMNI_SUBOP_OK or a negative error code.
 */
OMNI_SUBOP_API int32_t omni_subop_hash_keys_batch(
    const OmniSubOpHashKeysArgs* args,
    OmniSubOpHashKeysResult* result);

#ifdef __cplusplus
}
#endif

#endif /* OMNI_SUBOP_HASH_KEYS_BATCH_H */
