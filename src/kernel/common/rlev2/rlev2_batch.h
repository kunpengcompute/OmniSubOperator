/*
 * OmniSubOperator - Micro-operator library for OmniRuntime and Velox
 * nextBatch-skipPending micro-operator: RLEv2 decode/skip C ABI (v2).
 *
 * Batch-decodes (next_batch, blueprint PR #66 semantics) and
 * encoding-aware-skips (skip_values, blueprint PR #61 semantics) RLEv2
 * integer runs over an explicit caller-owned state POD and a
 * caller-refilled byte window. Values are bit-identical to the engines'
 * native per-value decode (the ORC wire format is the oracle); SVE and
 * scalar paths are same-math. Kernel algorithm baseline: boostkit/velox
 * opDev #61=60e66e10, #66=def3a70b, #79=fc9471a9.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_RLEV2_BATCH_H
#define OMNI_SUBOP_RLEV2_BATCH_H

#include <stddef.h>
#include <stdint.h>

#include "kernel/common/error_code.h"
#include "kernel/common/export.h"
#include "kernel/common/rlev2/version.h"

#ifdef __cplusplus
extern "C" {
#endif

/* RLEv2 run encodings, mirroring the wire format (first byte, bits 7..6).
 * The four exhaust the format: 2 bits in the header, no fifth encoding. */
typedef enum OmniSubOpRlev2Encoding {
    OMNI_SUBOP_RLEV2_SHORT_REPEAT = 0,
    OMNI_SUBOP_RLEV2_DIRECT = 1,
    OMNI_SUBOP_RLEV2_PATCHED_BASE = 2,
    OMNI_SUBOP_RLEV2_DELTA = 3,
} OmniSubOpRlev2Encoding;

/* Decoder state: a plain POD handed in and out of every call. All fields
 * are owned by the state machine except the scratch arrays (caller-owned
 * buffers, see below) and the window (caller-owned bytes).
 *
 * Field groups:
 *  - run state: where we are inside the current run;
 *  - bit cursor + window: where we are inside the byte stream;
 *  - DELTA: run arithmetic;
 *  - PATCHED_BASE: patch bookkeeping + pre-decoded run payload;
 *  - scratch: caller-provided arrays;
 *  - implementation extensions (refined from the design's reserved[]
 *    slots; ABI v2): the PATCHED pre-decode lifecycle, which may span
 *    NEED_INPUT boundaries while the run payload / patch list are being
 *    pre-decoded into the scratch arrays. */
typedef struct OmniSubOpRlev2State {
    /* ---- run state ---- */
    OmniSubOpRlev2Encoding type;
    uint8_t first_byte;  /* header's first byte (encoding + widths) */
    uint64_t byte_size;  /* SHORT_REPEAT value width / PATCHED_BASE base
                            width, in bytes */
    uint64_t bit_size;   /* DIRECT/DELTA/PATCHED payload bit width */
    uint64_t run_length; /* values in the current run (>= 1) */
    uint64_t run_read;   /* values already produced/skipped from the run */
    int64_t base_value;  /* PATCHED_BASE base (sign-extended) */

    /* ---- bit cursor + window ----
     * MSB-first bit stream, exactly like the engines' readLongs: bits are
     * consumed from the top of each byte; cur_byte/bits_left hold the
     * residual low bits of the last consumed byte (i.e. the byte at
     * *(buf_start - 1), whose value is carried here so that a window
     * refill never has to re-read it). bits_left is 0..7.
     * The window [buf_start, buf_end) is caller-owned memory that must
     * stay valid for the duration of the call. */
    uint64_t cur_byte;
    uint32_t bits_left;
    const uint8_t* buf_start;
    const uint8_t* buf_end;

    /* ---- DELTA ---- */
    int64_t first_value; /* v[0] of the run */
    int64_t prev_value;  /* last produced value (arithmetic continues) */
    int64_t delta_base;  /* fixed delta; its sign also selects the +/- */
    /* direction of variable-delta accumulation (wire format semantics) */

    /* ---- PATCHED_BASE ---- */
    uint32_t patch_bit_size;
    uint64_t patch_mask;
    uint64_t cur_gap;     /* current patch gap (positions between patches) */
    uint64_t cur_patch;   /* current patch payload bits */
    uint64_t actual_gap;  /* accumulated patch position (unpacked_idx
                             domain) */
    uint64_t patch_idx;   /* next patch entry to apply (emission), or
                             patch entries decoded so far (phase 2) */
    uint64_t unpacked_idx;/* emission cursor into unpacked[], or payload
                             values pre-decoded so far (phase 1) */

    /* ---- caller-provided scratch ----
     * unpacked: run payload staging for PATCHED_BASE (run_length values)
     * and delta-chunk staging for DELTA. unpacked_patch: the patch list
     * (patch_list_len values). unpacked_capacity is the capacity of BOTH
     * arrays in int64 elements; the adapter must provide at least
     * max_run_length + max_patch_list = 512 + 31 = 543 entries. */
    int64_t* unpacked;
    int64_t* unpacked_patch;
    uint32_t unpacked_capacity;

    uint32_t is_signed; /* 1: ZigZag / signed varint semantics apply */

    /* ---- implementation extensions (v2; refined from the design's
     * reserved[] slots) ---- */
    uint32_t phase; /* PATCHED lifecycle: 0 = idle (run boundary or
                       emission), 1 = payload pre-decode in progress,
                       2 = patch list decode in progress. Other encodings
                       keep it 0. */
    uint32_t patch_list_len;      /* pl from the PATCHED_BASE header */
    uint32_t patch_list_bit_width;/* getClosestFixedBits(patchBitSize+pgw) */
    /* Header staging: bytes consumed toward the current run header so a
     * window refill (which may recycle the old block) never loses them;
     * non-zero only across a NEED_INPUT boundary, bounded by the largest
     * atomic header (<= 24 bytes). See rlev2_unpack.h. */
    uint8_t hdr_stage[32];
    uint32_t hdr_stage_len;
    /* Partial payload value staged across a NEED_INPUT boundary (its
     * high bits, MSB-first); val_stage_bits == 0 = none. Retries must
     * use the same bit width (same stream context). */
    uint64_t val_stage;
    uint32_t val_stage_bits;
    uint32_t reserved; /* layout margin */
} OmniSubOpRlev2State;

/*
 * Decodes up to num_values consecutive values across run boundaries into
 * out (the caller peels nulls first: the kernel only ever sees a
 * contiguous run of non-null values; null rows consume no stream values).
 *
 * Returns OMNI_SUBOP_OK with *out_num == num_values when the request is
 * fully served, or OMNI_SUBOP_NEED_INPUT when the window was exhausted
 * first: *out_num then reports the values decoded so far, the state is
 * consistent at the last fully decoded value, and the caller must refill
 * the window (update buf_start/buf_end; cur_byte/bits_left carry over
 * as-is) and retry for the remaining num_values - *out_num values.
 * State mutations are atomic with respect to NEED_INPUT: nothing is ever
 * half-consumed (a header or varint is re-parsed from scratch on retry,
 * payload reads stop on value boundaries).
 *
 * Negative codes are fatal for the caller (must not recompute natively —
 * the stream cursor may be half-advanced). OMNI_SUBOP_ERR_CORRUPT covers
 * wire-format violations.
 */
OMNI_SUBOP_API int32_t omni_subop_rlev2_next_batch(
    OmniSubOpRlev2State* st,
    int64_t* out,
    int32_t num_values,
    int32_t* out_num);

/*
 * Encoding-aware skip of num_values consecutive non-null values without
 * materializing output (the caller converts null rows to non-null counts
 * before calling). SHORT_REPEAT/DELTA-fixed advance arithmetically in
 * O(1); DELTA-variable reads and accumulates the deltas; PATCHED_BASE
 * still pre-decodes the run payload + patch list (patch positions depend
 * on it) but skips the patch application and output materialization.
 *
 * Return contract identical to omni_subop_rlev2_next_batch, with
 * *out_skipped as the receipt.
 */
OMNI_SUBOP_API int32_t omni_subop_rlev2_skip_values(
    OmniSubOpRlev2State* st,
    uint64_t num_values,
    uint64_t* out_skipped);

#ifdef __cplusplus
}
#endif

#endif /* OMNI_SUBOP_RLEV2_BATCH_H */
