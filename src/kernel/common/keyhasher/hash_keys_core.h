/*
 * OmniSubOperator - Micro-operator library for OmniRuntime and Velox
 * keyHasher micro-operator: shared packing + hashing core.
 *
 * This header contains the engine-independent core algorithm shared by
 * the column-form and row-form export wrappers. It can be inlined into
 * a plugin (OMNI_SUBOP_INLINE_CORE) to eliminate cross-library calls.
 *
 * The packing layout matches opDev (HashTable.cpp:702-1350):
 *   - PACK_FIXED: [per-col 1B flag + value] -> XXH3 per row
 *   - PER_COLUMN: per-col hash -> XXH3 the hash array
 *   - Null in PACK_FIXED: [0][zero-filled value bytes]
 *   - Null in PER_COLUMN: column hash = 0 (kNullColumnHash)
 *
 * v2 optimization port (opDev MR !43, "computeXXHashFromDecodedVectors
 * 向量化及分支判断循环外提", q67 +3.18%):
 *   - PACK_FIXED dense path: column-major chunk fill — per-column branch
 *     hoisting (layout/null dispatch out of the row loop), NEON 4-row
 *     offset batching for FLAT elemSize 4/8, constant-column cell
 *     replication — then a row-major XXH3 pass.
 *   - PER_COLUMN dense path: per-column specialized loops (col_type x
 *     layout hoisted), constant-column hash-once broadcast.
 *   - Sparse (active_rows) paths keep the legacy row-major loop — same
 *     math, only slower; selected by adapter-supplied bitmap.
 *   Math is bit-identical to v1: same packed bytes, same XXH3 calls.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_HASH_KEYS_CORE_H
#define OMNI_SUBOP_HASH_KEYS_CORE_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "hash_primitives.h"
#include "hash_keys_batch.h"
#include "hash_keys_rows_batch.h"

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Internal constants (match opDev values)
 * --------------------------------------------------------------------------- */
#define OMNI_SUBOP_CHUNK_TARGET_BYTES   (32 * 1024)  /* opDev kXXHashTargetChunkBytes */
#define OMNI_SUBOP_INLINE_BUF_SIZE       256          /* opDev kXXHashInlineBufSize */
#define OMNI_SUBOP_MIN_SELECTIVITY_DENOM 5            /* bolt kMinSelectivityDenominator */

/* ---------------------------------------------------------------------------
 * Selectivity helper: count set bits in active_rows bitmap.
 * Used to decide NEON vs scalar path (same math, different speed).
 * --------------------------------------------------------------------------- */
static inline int32_t omni_subop_count_active(const uint8_t* active_rows,
                                               int32_t num_rows) {
    if (!active_rows) return num_rows;
    int32_t count = 0;
    for (int32_t i = 0; i < num_rows; i++) {
        if (active_rows[i >> 3] & (1u << (i & 7))) count++;
    }
    return count;
}

/* ---------------------------------------------------------------------------
 * Shared: null-bit read (row-indexed bitmap, 1 = null — ABI contract).
 * --------------------------------------------------------------------------- */
static inline int omni_subop_is_null_row(const OmniSubOpKeyColumn* col,
                                          int32_t row) {
    return col->has_nulls && col->nulls &&
        (col->nulls[row >> 3] & (1u << (row & 7)));
}

/* ---------------------------------------------------------------------------
 * opDev !43 port: NEON-batched fill of one FLAT / no-null column's cells
 * for element_size 4 or 8. Computes 4 row offsets with one vector shift,
 * then gathers 4 values and writes [1][value] cells. Identity selection
 * (dense path only). Returns rows consumed (0 if not applicable).
 * --------------------------------------------------------------------------- */
#if defined(__ARM_NEON)
static const int32_t omni_subop_kSeq4[4] = {0, 1, 2, 3};

static inline int32_t omni_subop_fill_flat_neon4(
        uint8_t* chunk_buf,        /* chunk base (row-major packed rows) */
        int32_t cell_offset,      /* this column's [flag+value] offset in a row */
        int32_t row_stride,       /* total_row_size (packed row stride) */
        int32_t chunk_start,      /* absolute row index of chunk row 0 */
        int32_t chunk_size,
        const uint8_t* data,      /* FLAT values array */
        int32_t element_size) {
    if ((element_size != 4 && element_size != 8) || chunk_size < 8) {
        return 0;
    }
    const int32x4_t seq = vld1q_s32(omni_subop_kSeq4);
    const int shift = element_size == 4 ? 2 : 3;
    int32_t i = 0;
    for (; i + 3 < chunk_size; i += 4) {
        const int32_t base_row = chunk_start + i;
        const int32x4_t rows = vaddq_s32(vdupq_n_s32(base_row), seq);
        const int32x4_t offsets = vshlq_n_s32(rows, shift);
        if (element_size == 4) {
            int32_t src[4];
            src[0] = *(const int32_t*)(data + (size_t)vgetq_lane_s32(offsets, 0));
            src[1] = *(const int32_t*)(data + (size_t)vgetq_lane_s32(offsets, 1));
            src[2] = *(const int32_t*)(data + (size_t)vgetq_lane_s32(offsets, 2));
            src[3] = *(const int32_t*)(data + (size_t)vgetq_lane_s32(offsets, 3));
            for (int32_t j = 0; j < 4; ++j) {
                uint8_t* dst = chunk_buf + (size_t)(i + j) * row_stride + cell_offset;
                dst[0] = 1;
                memcpy(dst + 1, &src[j], 4);
            }
        } else {
            int64_t src[4];
            src[0] = *(const int64_t*)(data + (size_t)vgetq_lane_s32(offsets, 0));
            src[1] = *(const int64_t*)(data + (size_t)vgetq_lane_s32(offsets, 1));
            src[2] = *(const int64_t*)(data + (size_t)vgetq_lane_s32(offsets, 2));
            src[3] = *(const int64_t*)(data + (size_t)vgetq_lane_s32(offsets, 3));
            for (int32_t j = 0; j < 4; ++j) {
                uint8_t* dst = chunk_buf + (size_t)(i + j) * row_stride + cell_offset;
                dst[0] = 1;
                memcpy(dst + 1, &src[j], 8);
            }
        }
    }
    return i;  /* rows filled by NEON; tail handled by the scalar caller */
}
#endif

/* ---------------------------------------------------------------------------
 * Column-form: PACK_FIXED path
 * Packs each row [per-col 1B flag + element_size value bytes].
 * Null cell = [0][zero-filled value bytes]. Then XXH3 each packed row.
 *
 * Dense path (active_rows == NULL): opDev !43 structure — column-major
 * chunk fill (per-column branch hoisting + NEON4 for FLAT/4|8/no-null),
 * then a row-major XXH3 pass. Sparse path: legacy row-major loop.
 * --------------------------------------------------------------------------- */
static int32_t omni_subop_hash_pack_fixed(
        const OmniSubOpHashKeysArgs* args,
        OmniSubOpHashKeysResult* result) {
    const int32_t num_rows = args->num_rows;
    const int32_t num_keys = args->num_keys;
    const OmniSubOpKeyColumn* keys = args->keys;
    uint64_t* hashes = args->hashes;

    /* Compute total row size */
    int32_t total_row_size = 0;
    for (int32_t c = 0; c < num_keys; c++) {
        total_row_size += 1 + keys[c].element_size;
    }

    /* Determine chunk size */
    int32_t chunk_rows = total_row_size > 0
        ? (OMNI_SUBOP_CHUNK_TARGET_BYTES / total_row_size)
        : num_rows;
    if (chunk_rows < 1) chunk_rows = 1;
    if (chunk_rows > num_rows && num_rows > 0) chunk_rows = num_rows;

    if (args->active_rows != NULL) {
        /* ---- Sparse selection: legacy row-major loop (same math) ---- */
        uint8_t sbuf[OMNI_SUBOP_INLINE_BUF_SIZE];
        uint8_t* buf = sbuf;
        uint8_t* heap = NULL;
        if (total_row_size > OMNI_SUBOP_INLINE_BUF_SIZE) {
            heap = (uint8_t*)malloc((size_t)total_row_size);
            if (!heap) return OMNI_SUBOP_ERR_INVALID_ARG;
            buf = heap;
        }
        for (int32_t i = 0; i < num_rows; i++) {
            if (!(args->active_rows[i >> 3] & (1u << (i & 7)))) {
                continue;
            }
            int32_t pos = 0;
            for (int32_t c = 0; c < num_keys; c++) {
                const OmniSubOpKeyColumn* col = &keys[c];
                if (omni_subop_is_null_row(col, i)) {
                    buf[pos] = 0;
                    memset(buf + pos + 1, 0, col->element_size);
                } else {
                    buf[pos] = 1;
                    const char* src;
                    if (col->layout == OMNI_SUBOP_KEY_DICTIONARY) {
                        src = (const char*)col->values +
                              (size_t)col->indices[i] * col->element_size;
                    } else if (col->layout == OMNI_SUBOP_KEY_CONSTANT) {
                        src = (const char*)col->values;
                    } else {
                        src = (const char*)col->values +
                              (size_t)i * col->element_size;
                    }
                    memcpy(buf + pos + 1, src, col->element_size);
                }
                pos += 1 + col->element_size;
            }
            hashes[i] = omni_subop_xxh3_64(buf, pos);
            result->packed_rows++;
        }
        free(heap);
        return OMNI_SUBOP_OK;
    }

    /* ---- Dense hot path: column-major fill + row-major XXH3 (!43 port) ---- */
    const size_t chunk_bytes = (size_t)chunk_rows * (size_t)total_row_size;
    uint8_t sbuf[OMNI_SUBOP_INLINE_BUF_SIZE];
    uint8_t* chunk_buf = sbuf;
    uint8_t* heap = NULL;
    if (chunk_bytes > OMNI_SUBOP_INLINE_BUF_SIZE) {
        heap = (uint8_t*)malloc(chunk_bytes);
        if (!heap) return OMNI_SUBOP_ERR_INVALID_ARG;
        chunk_buf = heap;
    }

    for (int32_t chunk_start = 0; chunk_start < num_rows;
         chunk_start += chunk_rows) {
        int32_t chunk_size = num_rows - chunk_start;
        if (chunk_size > chunk_rows) chunk_size = chunk_rows;

        /* Column-major fill: per-column branch hoisting. */
        int32_t cell_offset = 0;
        for (int32_t c = 0; c < num_keys; c++) {
            const OmniSubOpKeyColumn* col = &keys[c];
            const int32_t es = col->element_size;
            const int32_t cell_size = 1 + es;
            const uint8_t* data = (const uint8_t*)col->values;

            if (col->layout == OMNI_SUBOP_KEY_CONSTANT && !col->has_nulls) {
                /* Constant, no nulls: build row 0's cell once, replicate. */
                uint8_t* cell0 = chunk_buf + cell_offset;
                cell0[0] = 1;
                if (es > 0) memcpy(cell0 + 1, data, es);
                for (int32_t i = 1; i < chunk_size; i++) {
                    memcpy(chunk_buf + (size_t)i * total_row_size + cell_offset,
                           cell0, (size_t)cell_size);
                }
            } else if (col->layout == OMNI_SUBOP_KEY_FLAT && !col->has_nulls) {
#if defined(__ARM_NEON)
                /* FLAT, no nulls, 4/8-byte elements: NEON batch offsets. */
                int32_t done = omni_subop_fill_flat_neon4(
                    chunk_buf, cell_offset, total_row_size,
                    chunk_start, chunk_size, data, es);
                for (int32_t i = done; i < chunk_size; i++) {
                    const int32_t row = chunk_start + i;
                    uint8_t* dst = chunk_buf + (size_t)i * total_row_size + cell_offset;
                    dst[0] = 1;
                    memcpy(dst + 1, data + (size_t)row * es, es);
                }
#else
                for (int32_t i = 0; i < chunk_size; i++) {
                    const int32_t row = chunk_start + i;
                    uint8_t* dst = chunk_buf + (size_t)i * total_row_size + cell_offset;
                    dst[0] = 1;
                    memcpy(dst + 1, data + (size_t)row * es, es);
                }
#endif
            } else if (!col->has_nulls) {
                /* Dictionary (or constant-with-nulls handled below), no
                 * nulls: resolved-index gather, dense. */
                for (int32_t i = 0; i < chunk_size; i++) {
                    const int32_t row = chunk_start + i;
                    const int32_t idx =
                        col->layout == OMNI_SUBOP_KEY_DICTIONARY
                            ? col->indices[row] : 0;
                    const char* src =
                        col->layout == OMNI_SUBOP_KEY_CONSTANT
                            ? (const char*)data
                            : (const char*)data + (size_t)idx * es;
                    uint8_t* dst = chunk_buf + (size_t)i * total_row_size + cell_offset;
                    dst[0] = 1;
                    memcpy(dst + 1, src, es);
                }
            } else {
                /* Has nulls: per-row null check (row-indexed bitmap);
                 * layout resolution stays hoisted outside. */
                const int is_dict = col->layout == OMNI_SUBOP_KEY_DICTIONARY;
                const int is_const = col->layout == OMNI_SUBOP_KEY_CONSTANT;
                for (int32_t i = 0; i < chunk_size; i++) {
                    const int32_t row = chunk_start + i;
                    uint8_t* dst = chunk_buf + (size_t)i * total_row_size + cell_offset;
                    if (omni_subop_is_null_row(col, row)) {
                        dst[0] = 0;
                        memset(dst + 1, 0, es);
                    } else {
                        dst[0] = 1;
                        const char* src;
                        if (is_dict) {
                            src = (const char*)data +
                                   (size_t)col->indices[row] * es;
                        } else if (is_const) {
                            src = (const char*)data;
                        } else {
                            src = (const char*)data + (size_t)row * es;
                        }
                        memcpy(dst + 1, src, es);
                    }
                }
            }
            cell_offset += cell_size;
        }

        /* Row-major XXH3 pass over the packed chunk. */
        for (int32_t i = 0; i < chunk_size; i++) {
            hashes[chunk_start + i] = omni_subop_xxh3_64(
                chunk_buf + (size_t)i * total_row_size, total_row_size);
            result->packed_rows++;
        }
    }
    free(heap);
    return OMNI_SUBOP_OK;
}

/* ---------------------------------------------------------------------------
 * Column-form: PER_COLUMN path
 * Per column: XXH3(raw fixed bytes) | XXH3(string bytes) | take prehashed
 * u64; null -> OMNI_SUBOP_NULL_COLUMN_HASH(0); then XXH3 over the per-row
 * hash array.
 *
 * Dense path (active_rows == NULL): opDev !43 structure — per-column
 * specialized loops (col_type x layout hoisted out of the row loop),
 * constant column hash-once broadcast. Sparse path: legacy loop.
 * --------------------------------------------------------------------------- */
static int32_t omni_subop_hash_per_column(
        const OmniSubOpHashKeysArgs* args,
        OmniSubOpHashKeysResult* result) {
    const int32_t num_rows = args->num_rows;
    const int32_t num_keys = args->num_keys;
    const OmniSubOpKeyColumn* keys = args->keys;
    uint64_t* hashes = args->hashes;

    uint64_t stack_hashes[16];
    uint64_t* per_col = (num_keys <= 16) ? stack_hashes
        : (uint64_t*)malloc(sizeof(uint64_t) * num_keys);
    if (!per_col) return OMNI_SUBOP_ERR_INVALID_ARG;

    if (args->active_rows != NULL) {
        /* ---- Sparse selection: legacy per-row loop (same math) ---- */
        for (int32_t i = 0; i < num_rows; i++) {
            if (!(args->active_rows[i >> 3] & (1u << (i & 7)))) {
                continue;
            }
            for (int32_t c = 0; c < num_keys; c++) {
                const OmniSubOpKeyColumn* col = &keys[c];
                if (omni_subop_is_null_row(col, i)) {
                    per_col[c] = OMNI_SUBOP_NULL_COLUMN_HASH;
                    continue;
                }
                if (col->col_type == OMNI_SUBOP_COL_FIXED) {
                    const char* src;
                    if (col->layout == OMNI_SUBOP_KEY_DICTIONARY) {
                        src = (const char*)col->values +
                              (size_t)col->indices[i] * col->element_size;
                    } else if (col->layout == OMNI_SUBOP_KEY_CONSTANT) {
                        src = (const char*)col->values;
                    } else {
                        src = (const char*)col->values +
                              (size_t)i * col->element_size;
                    }
                    per_col[c] = omni_subop_xxh3_64(src, col->element_size);
                } else if (col->col_type == OMNI_SUBOP_COL_VARLEN) {
                    const OmniSubOpStringRef* ref;
                    if (col->layout == OMNI_SUBOP_KEY_DICTIONARY) {
                        ref = (const OmniSubOpStringRef*)col->values + col->indices[i];
                    } else if (col->layout == OMNI_SUBOP_KEY_CONSTANT) {
                        ref = (const OmniSubOpStringRef*)col->values;
                    } else {
                        ref = (const OmniSubOpStringRef*)col->values + i;
                    }
                    per_col[c] = omni_subop_xxh3_64(ref->data, ref->size);
                } else {
                    const uint64_t* pre;
                    if (col->layout == OMNI_SUBOP_KEY_DICTIONARY) {
                        pre = (const uint64_t*)col->values + col->indices[i];
                    } else if (col->layout == OMNI_SUBOP_KEY_CONSTANT) {
                        pre = (const uint64_t*)col->values;
                    } else {
                        pre = (const uint64_t*)col->values + i;
                    }
                    per_col[c] = *pre;
                }
            }
            hashes[i] = omni_subop_xxh3_64(per_col,
                                            sizeof(uint64_t) * num_keys);
            result->packed_rows++;
        }
    } else {
        /* ---- Dense hot path: per-column specialized loops (!43 port) ---- */
        /* per_col_hashes layout is row-major [row][col] so the final
         * combine reads one contiguous array per row. */
        uint64_t* all_hashes = (uint64_t*)malloc(
            sizeof(uint64_t) * (size_t)num_rows * (size_t)num_keys);
        if (!all_hashes) {
            if (per_col != stack_hashes) free(per_col);
            return OMNI_SUBOP_ERR_INVALID_ARG;
        }

        for (int32_t c = 0; c < num_keys; c++) {
            const OmniSubOpKeyColumn* col = &keys[c];
            uint64_t* out = all_hashes + c;  /* stride = num_keys */
            const uint8_t* data = (const uint8_t*)col->values;

            /* Hoisted per-column dispatch: layout x null-state. */
            if (col->layout == OMNI_SUBOP_KEY_CONSTANT && !col->has_nulls) {
                /* Constant, no nulls: hash once, broadcast. */
                uint64_t h;
                if (col->col_type == OMNI_SUBOP_COL_FIXED) {
                    h = omni_subop_xxh3_64(data, col->element_size);
                } else if (col->col_type == OMNI_SUBOP_COL_VARLEN) {
                    const OmniSubOpStringRef* ref = (const OmniSubOpStringRef*)data;
                    h = omni_subop_xxh3_64(ref->data, ref->size);
                } else {
                    h = *(const uint64_t*)data;
                }
                for (int32_t i = 0; i < num_rows; i++) {
                    out[(size_t)i * num_keys] = h;
                }
                continue;
            }

            /* Resolve per-row source index & null, dispatching col_type
             * (hoisted outside the row loop via three dense loops). */
            if (col->col_type == OMNI_SUBOP_COL_FIXED) {
                const int32_t es = col->element_size;
                if (!col->has_nulls) {
                    if (col->layout == OMNI_SUBOP_KEY_FLAT) {
                        for (int32_t i = 0; i < num_rows; i++) {
                            out[(size_t)i * num_keys] = omni_subop_xxh3_64(
                                data + (size_t)i * es, es);
                        }
                    } else if (col->layout == OMNI_SUBOP_KEY_DICTIONARY) {
                        for (int32_t i = 0; i < num_rows; i++) {
                            out[(size_t)i * num_keys] = omni_subop_xxh3_64(
                                data + (size_t)col->indices[i] * es, es);
                        }
                    } else {  /* CONSTANT with nulls */
                        const uint64_t h = omni_subop_xxh3_64(data, es);
                        for (int32_t i = 0; i < num_rows; i++) {
                            out[(size_t)i * num_keys] =
                                omni_subop_is_null_row(col, i)
                                    ? OMNI_SUBOP_NULL_COLUMN_HASH : h;
                        }
                    }
                } else {
                    for (int32_t i = 0; i < num_rows; i++) {
                        if (omni_subop_is_null_row(col, i)) {
                            out[(size_t)i * num_keys] = OMNI_SUBOP_NULL_COLUMN_HASH;
                            continue;
                        }
                        const char* src;
                        if (col->layout == OMNI_SUBOP_KEY_DICTIONARY) {
                            src = (const char*)data +
                                  (size_t)col->indices[i] * es;
                        } else if (col->layout == OMNI_SUBOP_KEY_CONSTANT) {
                            src = (const char*)data;
                        } else {
                            src = (const char*)data + (size_t)i * es;
                        }
                        out[(size_t)i * num_keys] = omni_subop_xxh3_64(src, es);
                    }
                }
            } else if (col->col_type == OMNI_SUBOP_COL_VARLEN) {
                const OmniSubOpStringRef* refs = (const OmniSubOpStringRef*)data;
                if (!col->has_nulls) {
                    if (col->layout == OMNI_SUBOP_KEY_FLAT) {
                        for (int32_t i = 0; i < num_rows; i++) {
                            out[(size_t)i * num_keys] = omni_subop_xxh3_64(
                                refs[i].data, refs[i].size);
                        }
                    } else if (col->layout == OMNI_SUBOP_KEY_DICTIONARY) {
                        for (int32_t i = 0; i < num_rows; i++) {
                            const OmniSubOpStringRef* ref = refs + col->indices[i];
                            out[(size_t)i * num_keys] =
                                omni_subop_xxh3_64(ref->data, ref->size);
                        }
                    } else {  /* CONSTANT with nulls */
                        const OmniSubOpStringRef* ref = refs;
                        const uint64_t h =
                            omni_subop_xxh3_64(ref->data, ref->size);
                        for (int32_t i = 0; i < num_rows; i++) {
                            out[(size_t)i * num_keys] =
                                omni_subop_is_null_row(col, i)
                                    ? OMNI_SUBOP_NULL_COLUMN_HASH : h;
                        }
                    }
                } else {
                    for (int32_t i = 0; i < num_rows; i++) {
                        if (omni_subop_is_null_row(col, i)) {
                            out[(size_t)i * num_keys] = OMNI_SUBOP_NULL_COLUMN_HASH;
                            continue;
                        }
                        const OmniSubOpStringRef* ref;
                        if (col->layout == OMNI_SUBOP_KEY_DICTIONARY) {
                            ref = refs + col->indices[i];
                        } else if (col->layout == OMNI_SUBOP_KEY_CONSTANT) {
                            ref = refs;
                        } else {
                            ref = refs + i;
                        }
                        out[(size_t)i * num_keys] =
                            omni_subop_xxh3_64(ref->data, ref->size);
                    }
                }
            } else {  /* PREHASHED */
                const uint64_t* pre = (const uint64_t*)data;
                if (!col->has_nulls) {
                    if (col->layout == OMNI_SUBOP_KEY_FLAT) {
                        for (int32_t i = 0; i < num_rows; i++) {
                            out[(size_t)i * num_keys] = pre[i];
                        }
                    } else if (col->layout == OMNI_SUBOP_KEY_DICTIONARY) {
                        for (int32_t i = 0; i < num_rows; i++) {
                            out[(size_t)i * num_keys] = pre[col->indices[i]];
                        }
                    } else {  /* CONSTANT with nulls */
                        const uint64_t h = pre[0];
                        for (int32_t i = 0; i < num_rows; i++) {
                            out[(size_t)i * num_keys] =
                                omni_subop_is_null_row(col, i)
                                    ? OMNI_SUBOP_NULL_COLUMN_HASH : h;
                        }
                    }
                } else {
                    for (int32_t i = 0; i < num_rows; i++) {
                        if (omni_subop_is_null_row(col, i)) {
                            out[(size_t)i * num_keys] = OMNI_SUBOP_NULL_COLUMN_HASH;
                            continue;
                        }
                        const uint64_t* src;
                        if (col->layout == OMNI_SUBOP_KEY_DICTIONARY) {
                            src = pre + col->indices[i];
                        } else if (col->layout == OMNI_SUBOP_KEY_CONSTANT) {
                            src = pre;
                        } else {
                            src = pre + i;
                        }
                        out[(size_t)i * num_keys] = *src;
                    }
                }
            }
        }

        /* Combine pass: XXH3 each row's per-column hash array. */
        for (int32_t i = 0; i < num_rows; i++) {
            hashes[i] = omni_subop_xxh3_64(
                all_hashes + (size_t)i * num_keys,
                sizeof(uint64_t) * num_keys);
            result->packed_rows++;
        }
        free(all_hashes);
    }

    if (per_col != stack_hashes) free(per_col);
    return OMNI_SUBOP_OK;
}

/* ---------------------------------------------------------------------------
 * Row-form: shared core
 * Reads values from RowContainer rows via RowColInfo (offset/nullByte/nullMask).
 * PACK_FIXED: pack [1B flag + value] per column, then XXH3 per row.
 * PER_COLUMN: hash each column, then XXH3 the hash array. Null ->
 * OMNI_SUBOP_NULL_COLUMN_HASH. Identical to the column form's PER_COLUMN
 * path (design §6.4.3: varlen is normalized by the adapter, complex is
 * pre-hashed by the adapter, kernel has zero callbacks).
 * --------------------------------------------------------------------------- */
static int32_t omni_subop_hash_rows_core(
        const OmniSubOpHashRowsArgs* args,
        OmniSubOpHashKeysResult* result) {
    const int32_t num_rows = args->num_rows;
    const int32_t num_keys = args->num_keys;
    const OmniSubOpRowColInfo* cols = args->cols;
    const char* const* rows = args->rows;
    uint64_t* hashes = args->hashes;

    /* Schema classification. The row form must produce IDENTICAL hashes to
     * the column form for the same table (col-vs-row consistency, design
     * doc §6.6): all-fixed schemas use PACK_FIXED math in both forms,
     * mixed schemas use PER_COLUMN math in both forms. The path choice
     * below depends only on the schema, never on batch size. */
    int all_fixed = 1;
    int32_t total_row_size = 0;
    for (int32_t c = 0; c < num_keys; c++) {
        if (cols[c].col_type != OMNI_SUBOP_COL_FIXED) {
            all_fixed = 0;
            break;
        }
        total_row_size += 1 + cols[c].element_size;
    }

    if (all_fixed) {
        /* PACK_FIXED: pack [1B flag + value] per column per row -> XXH3.
         * Stack buffer for narrow rows, heap for wide ones — same math. */
        uint8_t stack_buf[OMNI_SUBOP_INLINE_BUF_SIZE];
        uint8_t* buf = stack_buf;
        uint8_t* heap_buf = NULL;
        if (total_row_size > OMNI_SUBOP_INLINE_BUF_SIZE) {
            heap_buf = (uint8_t*)malloc((size_t)total_row_size);
            if (!heap_buf) return OMNI_SUBOP_ERR_INVALID_ARG;
            buf = heap_buf;
        }
        for (int32_t i = 0; i < num_rows; i++) {
            const char* row = rows[i];
            int32_t pos = 0;
            for (int32_t c = 0; c < num_keys; c++) {
                const OmniSubOpRowColInfo* ci = &cols[c];
                if ((row[ci->null_byte] & ci->null_mask) != 0) {
                    buf[pos] = 0;
                    memset(buf + pos + 1, 0, ci->element_size);
                } else {
                    buf[pos] = 1;
                    memcpy(buf + pos + 1, row + ci->offset, ci->element_size);
                }
                pos += 1 + ci->element_size;
            }
            hashes[i] = omni_subop_xxh3_64(buf, pos);
            result->packed_rows++;
        }
        if (heap_buf) free(heap_buf);
        return OMNI_SUBOP_OK;
    }

    /* Mixed schema: PER_COLUMN math — per column XXH3 (FIXED raw bytes,
     * non-FIXED adapter pre-hash from the matrix), then XXH3 over the
     * per-row hash array; null -> OMNI_SUBOP_NULL_COLUMN_HASH. Identical
     * to the column form's PER_COLUMN path (design §6.4.3: varlen is
     * normalized by the adapter, complex is pre-hashed by the adapter,
     * kernel has zero callbacks). */
    uint64_t stack_hashes[16];
    uint64_t* per_col = (num_keys <= 16) ? stack_hashes
        : (uint64_t*)malloc(sizeof(uint64_t) * num_keys);
    if (!per_col) return OMNI_SUBOP_ERR_INVALID_ARG;

    for (int32_t i = 0; i < num_rows; i++) {
        const char* row = rows[i];
        for (int32_t c = 0; c < num_keys; c++) {
            const OmniSubOpRowColInfo* ci = &cols[c];
            if ((row[ci->null_byte] & ci->null_mask) != 0) {
                per_col[c] = OMNI_SUBOP_NULL_COLUMN_HASH;
            } else if (ci->col_type == OMNI_SUBOP_COL_FIXED) {
                per_col[c] = omni_subop_xxh3_64(row + ci->offset,
                                                 ci->element_size);
            } else if (args->prehashed) {
                per_col[c] = args->prehashed[(size_t)i * num_keys + c];
            } else {
                /* Non-FIXED column without an adapter pre-hash matrix:
                 * refuse rather than produce a hash that cannot match the
                 * column form (same-table-same-source, design §7). */
                if (per_col != stack_hashes) free(per_col);
                return OMNI_SUBOP_ERR_INVALID_ARG;
            }
        }
        hashes[i] = omni_subop_xxh3_64(per_col,
                                        sizeof(uint64_t) * num_keys);
        result->packed_rows++;
    }
    if (per_col != stack_hashes) free(per_col);
    return OMNI_SUBOP_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* OMNI_SUBOP_HASH_KEYS_CORE_H */
