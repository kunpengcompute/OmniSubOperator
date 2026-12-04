/*
 * OmniSubOperator - nextBatch-skipPending micro-operator
 * velox adapter: neutral Rlev2DecodeState <-> kernel state mapping.
 *
 * The velox engine defines its own byte-compatible copy of
 * Rlev2DecodeState plus two atomic hooks in
 * velox/dwio/dwrf/common/RLEv2.cpp (no subop dependency there; the two
 * definitions are kept in lockstep). The velox plugin includes this
 * header and installs the hook implementations below via the engine's
 * extern "C" seam setters (omniSubOpSetRlev2NextBatchHook /
 * omniSubOpSetRlev2SkipHook).
 *
 * The adapter is stateless field-for-field mapping + one kernel call;
 * OMNI_SUBOP_NEED_INPUT is returned to the engine seam, which refills
 * the window from the decoder's own SeekableInputStream and retries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_ADAPTER_VELOX_RLEV2_BATCH_H
#define OMNI_SUBOP_ADAPTER_VELOX_RLEV2_BATCH_H

#include <stdint.h>

#include "kernel/common/error_code.h"
#include "kernel/common/rlev2/rlev2_batch.h"

namespace omni_subop {
namespace velox_adapter {

/* Neutral engine-side decoder state. Must stay field-compatible with
 * OmniSubOpRlev2State (the hook implementations below copy field by
 * field). Pure C aggregate: no subop types, no methods. */
struct Rlev2DecodeState {
    /* run state */
    int32_t type;
    uint8_t first_byte;
    uint64_t byte_size;
    uint64_t bit_size;
    uint64_t run_length;
    uint64_t run_read;
    int64_t base_value;
    /* bit cursor + window */
    uint64_t cur_byte;
    uint32_t bits_left;
    const uint8_t* buf_start;
    const uint8_t* buf_end;
    /* DELTA */
    int64_t first_value;
    int64_t prev_value;
    int64_t delta_base;
    /* PATCHED_BASE */
    uint32_t patch_bit_size;
    uint64_t patch_mask;
    uint64_t cur_gap;
    uint64_t cur_patch;
    uint64_t actual_gap;
    uint64_t patch_idx;
    uint64_t unpacked_idx;
    /* caller scratch */
    int64_t* unpacked;
    int64_t* unpacked_patch;
    uint32_t unpacked_capacity;
    uint32_t is_signed;
    /* implementation extensions (see OmniSubOpRlev2State) */
    uint32_t phase;
    uint32_t patch_list_len;
    uint32_t patch_list_bit_width;
    uint8_t hdr_stage[32];
    uint32_t hdr_stage_len;
    uint64_t val_stage;
    uint32_t val_stage_bits;
    uint32_t reserved;
};

static_assert(sizeof(Rlev2DecodeState) == sizeof(OmniSubOpRlev2State),
              "velox neutral state must stay in lockstep with the kernel "
              "state (field-for-field mapping below relies on it)");

/* Hook signatures (mirrored by the engine seam in RLEv2.cpp). */
using Rlev2NextBatchHook = int32_t (*)(
    Rlev2DecodeState*,
    int64_t*,
    int32_t,
    int32_t*);
using Rlev2SkipHook = int32_t (*)(Rlev2DecodeState*, uint64_t, uint64_t*);

static inline void rlev2ToKernel(
    const Rlev2DecodeState& e,
    OmniSubOpRlev2State& k) {
    k.type = (OmniSubOpRlev2Encoding)e.type;
    k.first_byte = e.first_byte;
    k.byte_size = e.byte_size;
    k.bit_size = e.bit_size;
    k.run_length = e.run_length;
    k.run_read = e.run_read;
    k.base_value = e.base_value;
    k.cur_byte = e.cur_byte;
    k.bits_left = e.bits_left;
    k.buf_start = e.buf_start;
    k.buf_end = e.buf_end;
    k.first_value = e.first_value;
    k.prev_value = e.prev_value;
    k.delta_base = e.delta_base;
    k.patch_bit_size = e.patch_bit_size;
    k.patch_mask = e.patch_mask;
    k.cur_gap = e.cur_gap;
    k.cur_patch = e.cur_patch;
    k.actual_gap = e.actual_gap;
    k.patch_idx = e.patch_idx;
    k.unpacked_idx = e.unpacked_idx;
    k.unpacked = e.unpacked;
    k.unpacked_patch = e.unpacked_patch;
    k.unpacked_capacity = e.unpacked_capacity;
    k.is_signed = e.is_signed;
    k.phase = e.phase;
    k.patch_list_len = e.patch_list_len;
    k.patch_list_bit_width = e.patch_list_bit_width;
    for (uint32_t i = 0; i < sizeof(e.hdr_stage); ++i) {
        k.hdr_stage[i] = e.hdr_stage[i];
    }
    k.hdr_stage_len = e.hdr_stage_len;
    k.val_stage = e.val_stage;
    k.val_stage_bits = e.val_stage_bits;
    k.reserved = e.reserved;
}

static inline void rlev2FromKernel(
    const OmniSubOpRlev2State& k,
    Rlev2DecodeState& e) {
    e.type = (int32_t)k.type;
    e.first_byte = k.first_byte;
    e.byte_size = k.byte_size;
    e.bit_size = k.bit_size;
    e.run_length = k.run_length;
    e.run_read = k.run_read;
    e.base_value = k.base_value;
    e.cur_byte = k.cur_byte;
    e.bits_left = k.bits_left;
    e.buf_start = k.buf_start;
    e.buf_end = k.buf_end;
    e.first_value = k.first_value;
    e.prev_value = k.prev_value;
    e.delta_base = k.delta_base;
    e.patch_bit_size = k.patch_bit_size;
    e.patch_mask = k.patch_mask;
    e.cur_gap = k.cur_gap;
    e.cur_patch = k.cur_patch;
    e.actual_gap = k.actual_gap;
    e.patch_idx = k.patch_idx;
    e.unpacked_idx = k.unpacked_idx;
    e.unpacked = k.unpacked;
    e.unpacked_patch = k.unpacked_patch;
    e.unpacked_capacity = k.unpacked_capacity;
    e.is_signed = k.is_signed;
    e.phase = k.phase;
    e.patch_list_len = k.patch_list_len;
    e.patch_list_bit_width = k.patch_list_bit_width;
    for (uint32_t i = 0; i < sizeof(k.hdr_stage); ++i) {
        e.hdr_stage[i] = k.hdr_stage[i];
    }
    e.hdr_stage_len = k.hdr_stage_len;
    e.val_stage = k.val_stage;
    e.val_stage_bits = k.val_stage_bits;
    e.reserved = k.reserved;
}

/* Hook implementations installed by the velox plugin. */
static inline int32_t Rlev2NextBatchHookImpl(
    Rlev2DecodeState* st,
    int64_t* out,
    int32_t num_values,
    int32_t* out_num) {
    OmniSubOpRlev2State k;
    rlev2ToKernel(*st, k);
    const int32_t rc =
        omni_subop_rlev2_next_batch(&k, out, num_values, out_num);
    if (rc != OMNI_SUBOP_OK && rc != OMNI_SUBOP_NEED_INPUT) {
        fprintf(
            stderr,
            "[rlev2 plugin][FATAL] op=next_batch rc=%d num=%d out_num=%d "
            "type=%d first_byte=0x%x run_len=%lu run_read=%lu bit_size=%lu "
            "byte_size=%lu bits_left=%u hdr_stage_len=%u val_bits=%u "
            "phase=%u plen=%u cap=%u window=%ld signed=%u\n",
            rc, num_values, *out_num, (int)k.type, (int)k.first_byte,
            (unsigned long)k.run_length, (unsigned long)k.run_read,
            (unsigned long)k.bit_size, (unsigned long)k.byte_size,
            k.bits_left, k.hdr_stage_len, k.val_stage_bits, k.phase,
            k.patch_list_len, k.unpacked_capacity,
            (long)(k.buf_end - k.buf_start), k.is_signed);
    }
    rlev2FromKernel(k, *st);
    return rc;
}

static inline int32_t Rlev2SkipHookImpl(
    Rlev2DecodeState* st,
    uint64_t num_values,
    uint64_t* out_skipped) {
    OmniSubOpRlev2State k;
    rlev2ToKernel(*st, k);
    const int32_t rc = omni_subop_rlev2_skip_values(&k, num_values, out_skipped);
    if (rc != OMNI_SUBOP_OK && rc != OMNI_SUBOP_NEED_INPUT) {
        fprintf(
            stderr,
            "[rlev2 plugin][FATAL] op=skip rc=%d num=%lu skipped=%lu "
            "type=%d first_byte=0x%x run_len=%lu run_read=%lu bit_size=%lu "
            "byte_size=%lu bits_left=%u hdr_stage_len=%u val_bits=%u "
            "phase=%u plen=%u cap=%u window=%ld signed=%u\n",
            rc, (unsigned long)num_values, (unsigned long)*out_skipped,
            (int)k.type, (int)k.first_byte, (unsigned long)k.run_length,
            (unsigned long)k.run_read, (unsigned long)k.bit_size,
            (unsigned long)k.byte_size, k.bits_left, k.hdr_stage_len,
            k.val_stage_bits, k.phase, k.patch_list_len, k.unpacked_capacity,
            (long)(k.buf_end - k.buf_start), k.is_signed);
    }
    rlev2FromKernel(k, *st);
    return rc;
}

} // namespace velox_adapter
} // namespace omni_subop

#endif /* OMNI_SUBOP_ADAPTER_VELOX_RLEV2_BATCH_H */
