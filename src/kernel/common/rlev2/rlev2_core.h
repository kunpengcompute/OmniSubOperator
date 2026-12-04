/*
 * OmniSubOperator - nextBatch-skipPending micro-operator.
 * RLEv2 run state machine: batch decode + encoding-aware skip.
 *
 * The whole machine is atomic with respect to OMNI_SUBOP_NEED_INPUT:
 *  - run headers (and PATCHED pre-decode phases) either complete or
 *    leave the state untouched at the last consistent point;
 *  - payload reads stop on value boundaries (see rlev2_unpack.h).
 * The caller refills the window and retries the remainder; nothing is
 * ever half-consumed.
 *
 * Algorithm baseline (same math, pinned commits):
 *  - run walking / four encodings / ZigZag / DELTA ramp & scan:
 *    boostkit/velox opDev #66 def3a70b (nextBatch + SVE emission);
 *  - encoding-aware skip: #61 60e66e10 (skipValues);
 *  - SVE bit unpack: #79 fc9471a9 (readLongsSveBatch, ported in
 *    rlev2_unpack.h).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_RLEV2_CORE_H
#define OMNI_SUBOP_RLEV2_CORE_H

#include <stdint.h>

#include "rlev2_batch.h"
#include "rlev2_unpack.h"

#if defined(__ARM_FEATURE_SVE)
#include <arm_sve.h>

/* SVE1 inclusive prefix sum of an int64 vector (blueprint #66 port):
 * Hillis-Steele with compile-time svext strides, dispatched over the
 * common vector lengths. */
static inline svint64_t rlev2_inclusive_scan_s64(svint64_t x) {
    svbool_t pg_all = svptrue_b64();
    svint64_t sum = x;
    switch (svcntd()) {
        case 16:
            /* shifts 1, 2, 4, 8 -> imm 15, 14, 12, 8 */
            sum = svadd_s64_x(pg_all, sum, svext_s64(svdup_n_s64(0), sum, 15));
            sum = svadd_s64_x(pg_all, sum, svext_s64(svdup_n_s64(0), sum, 14));
            sum = svadd_s64_x(pg_all, sum, svext_s64(svdup_n_s64(0), sum, 12));
            sum = svadd_s64_x(pg_all, sum, svext_s64(svdup_n_s64(0), sum, 8));
            break;
        case 8:
            /* shifts 1, 2, 4 -> imm 7, 6, 4 */
            sum = svadd_s64_x(pg_all, sum, svext_s64(svdup_n_s64(0), sum, 7));
            sum = svadd_s64_x(pg_all, sum, svext_s64(svdup_n_s64(0), sum, 6));
            sum = svadd_s64_x(pg_all, sum, svext_s64(svdup_n_s64(0), sum, 4));
            break;
        case 4:
            /* shifts 1, 2 -> imm 3, 2 */
            sum = svadd_s64_x(pg_all, sum, svext_s64(svdup_n_s64(0), sum, 3));
            sum = svadd_s64_x(pg_all, sum, svext_s64(svdup_n_s64(0), sum, 2));
            break;
        case 2:
            /* shift 1 -> imm 1 */
            sum = svadd_s64_x(pg_all, sum, svext_s64(svdup_n_s64(0), sum, 1));
            break;
        default: {
            /* Unusual lengths: scalar per-lane accumulation; 32 covers the
             * largest practical register (2048-bit = 32 x int64). */
            const uint64_t cnt = svcntd();
            int64_t carry = 0;
            int64_t tmp[32];
            svst1_s64(svptrue_b64(), tmp, x);
            for (uint64_t i = 0; i < cnt; ++i) {
                carry += tmp[i];
                tmp[i] = carry;
            }
            sum = svld1_s64(svptrue_b64(), tmp);
            break;
        }
    }
    return sum;
}

/* Broadcast fill (SHORT_REPEAT emission, no nulls in the kernel). */
static inline void rlev2_sve_fill(int64_t first_value, int64_t* out, uint32_t n) {
    const uint64_t cnt = svcntd();
    svint64_t vval = svdup_n_s64(first_value);
    uint64_t pos = 0;
    svbool_t pg = svwhilelt_b64_u64(pos, n);
    do {
        svst1_s64(pg, reinterpret_cast<int64_t*>(out + pos), vval);
        pos += cnt;
        pg = svwhilelt_b64_u64(pos, n);
    } while (svptest_first(svptrue_b64(), pg));
}

/* In-place vector ZigZag over out[0..n) (DIRECT emission). */
static inline void rlev2_sve_zigzag(int64_t* out, uint32_t n) {
    const uint64_t cnt = svcntd();
    uint64_t pos = 0;
    svbool_t pg = svwhilelt_b64_u64(pos, n);
    do {
        svuint64_t v = svld1_u64(pg, reinterpret_cast<const uint64_t*>(out + pos));
        svuint64_t hi = svlsr_n_u64_x(pg, v, 1);
        svuint64_t lo = svand_n_u64_x(pg, v, 1);
        svuint64_t neg = svsub_u64_x(pg, svdup_n_u64(0), lo);
        svuint64_t res = sveor_u64_x(pg, hi, neg);
        svst1_u64(pg, reinterpret_cast<uint64_t*>(out + pos), res);
        pos += cnt;
        pg = svwhilelt_b64_u64(pos, n);
    } while (svptest_first(svptrue_b64(), pg));
}

/* Fixed-delta ramp: out[i] = prev + (i+1)*delta for i in [0,n), updating
 * prev to the last value (DELTA bit_size == 0 emission). */
static inline void rlev2_sve_delta_ramp(
    int64_t* prev_value,
    int64_t delta_base,
    int64_t* out,
    uint32_t n) {
    const uint64_t cnt = svcntd();
    svint64_t vk = svreinterpret_s64_u64(svindex_u64(1, 1));
    svint64_t vdelta = svdup_n_s64(delta_base);
    uint64_t pos = 0;
    for (; pos + cnt <= n; pos += cnt) {
        svint64_t vstep = svmul_s64_x(svptrue_b64(), vk, vdelta);
        svint64_t vval = svadd_n_s64_x(svptrue_b64(), vstep, *prev_value);
        svst1_s64(svptrue_b64(), reinterpret_cast<int64_t*>(out + pos), vval);
        *prev_value += (int64_t)cnt * delta_base;
    }
    for (; pos < n; ++pos) {
        *prev_value += delta_base;
        out[pos] = *prev_value;
    }
}

/* Variable-delta accumulation: out[0..n) holds raw deltas on entry; on
 * exit it holds values (prev +/- inclusive delta sum), prev advanced by
 * the total. Direction is chosen by delta_base's sign (wire format
 * semantics). */
static inline void rlev2_sve_delta_scan(
    int64_t* prev_value,
    int64_t delta_base,
    int64_t* out,
    uint32_t n) {
    const uint64_t cnt = svcntd();
    uint64_t pos = 0;
    if (delta_base < 0) {
        for (; pos + cnt <= n; pos += cnt) {
            svint64_t vd = svld1_s64(svptrue_b64(), out + pos);
            svint64_t vsum = rlev2_inclusive_scan_s64(vd);
            svint64_t vval =
                svsub_s64_x(svptrue_b64(), svdup_n_s64(*prev_value), vsum);
            svst1_s64(svptrue_b64(), out + pos, vval);
            /* Advance by the sum of the ORIGINAL deltas. */
            *prev_value -= svaddv_s64(svptrue_b64(), vd);
        }
        for (; pos < n; ++pos) {
            *prev_value -= out[pos];
            out[pos] = *prev_value;
        }
    } else {
        for (; pos + cnt <= n; pos += cnt) {
            svint64_t vd = svld1_s64(svptrue_b64(), out + pos);
            svint64_t vsum = rlev2_inclusive_scan_s64(vd);
            svint64_t vval = svadd_n_s64_x(svptrue_b64(), vsum, *prev_value);
            svst1_s64(svptrue_b64(), out + pos, vval);
            *prev_value += svaddv_s64(svptrue_b64(), vd);
        }
        for (; pos < n; ++pos) {
            *prev_value += out[pos];
            out[pos] = *prev_value;
        }
    }
}
#endif /* __ARM_FEATURE_SVE */

/* ---- PATCHED_BASE helpers ---- */

/* Extracts the next gap/patch pair (blueprint adjustGapAndPatch). The
 * patch_idx bounds guards only fire on corrupt streams (valid data never
 * ends a (255, 0) gap chain at the last entry); they keep the kernel from
 * reading past the patch list where the engines would read OOB. */
static inline void rlev2_adjust_gap_and_patch(OmniSubOpRlev2State* st) {
    if (st->patch_idx >= st->patch_list_len) {
        return;
    }
    st->cur_gap =
        (uint64_t)st->unpacked_patch[st->patch_idx] >> st->patch_bit_size;
    st->cur_patch =
        (uint64_t)st->unpacked_patch[st->patch_idx] & st->patch_mask;
    st->actual_gap = 0;

    /* Gap > 255 is encoded as (255, 0) entries followed by the remainder. */
    while (st->cur_gap == 255 && st->cur_patch == 0) {
        st->actual_gap += 255;
        ++st->patch_idx;
        if (st->patch_idx >= st->patch_list_len) {
            return;
        }
        st->cur_gap =
            (uint64_t)st->unpacked_patch[st->patch_idx] >> st->patch_bit_size;
        st->cur_patch =
            (uint64_t)st->unpacked_patch[st->patch_idx] & st->patch_mask;
    }
    st->actual_gap += st->cur_gap;
}

/* Discards sub-byte padding after a structure-aligned read (the engines'
 * resetReadLongs). */
static inline void rlev2_reset_bits(OmniSubOpRlev2State* st) {
    st->bits_left = 0;
    st->cur_byte = 0;
}

/* ---- run header parsing (atomic: local cursor, commit on success) ---- */

static inline int32_t rlev2_parse_run_header(OmniSubOpRlev2State* st) {
    rlev2_reader r;
    rlev2_reader_init(&r, st);

    uint8_t first = 0;
    int32_t rc = rlev2_reader_u8(&r, &first);
    if (rc != OMNI_SUBOP_OK) {
        return rc;
    }
    const uint32_t enc = ((uint32_t)first >> 6) & 0x03u;

    switch (enc) {
        case OMNI_SUBOP_RLEV2_SHORT_REPEAT: {
            const uint32_t byte_size = (((uint32_t)first >> 3) & 0x07u) + 1u;
            const uint64_t run_length = ((uint64_t)first & 0x07u) + 3u;
            uint64_t raw = 0;
            rc = rlev2_reader_be(&r, byte_size, &raw);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
            int64_t first_value = (int64_t)raw;
            if (st->is_signed) {
                first_value = rlev2_zigzag_decode(raw);
            }
            st->hdr_stage_len = 0;
            st->type = OMNI_SUBOP_RLEV2_SHORT_REPEAT;
            st->first_byte = first;
            st->byte_size = byte_size;
            st->run_length = run_length;
            st->run_read = 0;
            st->first_value = first_value;
            st->phase = 0;
            rlev2_reset_bits(st);
            return OMNI_SUBOP_OK;
        }
        case OMNI_SUBOP_RLEV2_DIRECT: {
            const uint32_t fbo = ((uint32_t)first >> 1) & 0x1fu;
            const uint32_t bit_size = rlev2_decode_bit_width(fbo);
            uint8_t len = 0;
            rc = rlev2_reader_u8(&r, &len);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
            uint64_t run_length = (((uint64_t)first & 0x01u) << 8) | len;
            run_length += 1;
            st->hdr_stage_len = 0;
            st->type = OMNI_SUBOP_RLEV2_DIRECT;
            st->first_byte = first;
            st->bit_size = bit_size;
            st->run_length = run_length;
            st->run_read = 0;
            st->phase = 0;
            rlev2_reset_bits(st);
            return OMNI_SUBOP_OK;
        }
        case OMNI_SUBOP_RLEV2_PATCHED_BASE: {
            const uint32_t fbo = ((uint32_t)first >> 1) & 0x1fu;
            const uint32_t bit_size = rlev2_decode_bit_width(fbo);
            uint8_t len = 0;
            rc = rlev2_reader_u8(&r, &len);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
            uint64_t run_length = (((uint64_t)first & 0x01u) << 8) | len;
            run_length += 1;

            uint8_t third = 0;
            rc = rlev2_reader_u8(&r, &third);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
            const uint32_t byte_size = (((uint32_t)third >> 5) & 0x07u) + 1u;
            const uint32_t patch_bit_size =
                rlev2_decode_bit_width((uint32_t)third & 0x1fu);

            uint8_t fourth = 0;
            rc = rlev2_reader_u8(&r, &fourth);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
            const uint32_t pgw = (((uint32_t)fourth >> 5) & 0x07u) + 1u;
            const uint32_t pl = (uint32_t)fourth & 0x1fu;
            if (pl == 0) {
                return OMNI_SUBOP_ERR_CORRUPT;
            }
            if (patch_bit_size + pgw > 64) {
                return OMNI_SUBOP_ERR_CORRUPT;
            }

            uint64_t raw_base = 0;
            rc = rlev2_reader_be(&r, byte_size, &raw_base);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
            int64_t base = (int64_t)raw_base;
            const uint64_t mask =
                ((uint64_t)1 << (byte_size * 8 - 1));
            if (((uint64_t)base & mask) != 0) {
                base = (int64_t)((uint64_t)base & ~mask);
                base = -base;
            }

            if (st->unpacked == NULL || st->unpacked_patch == NULL ||
                st->unpacked_capacity < run_length ||
                st->unpacked_capacity < (uint64_t)pl) {
                return OMNI_SUBOP_ERR_INVALID_ARG;
            }

            st->hdr_stage_len = 0;
            st->type = OMNI_SUBOP_RLEV2_PATCHED_BASE;
            st->first_byte = first;
            st->byte_size = byte_size;
            st->bit_size = bit_size;
            st->run_length = run_length;
            /* Stay at the run boundary until the pre-decode completes. */
            st->run_read = run_length;
            st->base_value = base;
            st->patch_bit_size = patch_bit_size;
            st->patch_list_len = pl;
            st->patch_list_bit_width =
                rlev2_get_closest_fixed_bits(patch_bit_size + pgw);
            st->unpacked_idx = 0;
            st->phase = 1; /* payload pre-decode in progress */
            rlev2_reset_bits(st);
            return OMNI_SUBOP_OK;
        }
        case OMNI_SUBOP_RLEV2_DELTA:
        default: {
            const uint32_t fbo = ((uint32_t)first >> 1) & 0x1fu;
            const uint32_t bit_size =
                (fbo != 0) ? rlev2_decode_bit_width(fbo) : 0u;
            uint8_t len = 0;
            rc = rlev2_reader_u8(&r, &len);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
            uint64_t run_length = (((uint64_t)first & 0x01u) << 8) | len;
            run_length += 1; /* first value included */

            uint64_t raw = 0;
            rc = rlev2_reader_varint(&r, &raw);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
            int64_t first_value =
                st->is_signed ? rlev2_zigzag_decode(raw) : (int64_t)raw;

            rc = rlev2_reader_varint(&r, &raw);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
            /* deltaBase is always a signed varint, even for unsigned
             * columns (deltas can be negative). */
            const int64_t delta_base = rlev2_zigzag_decode(raw);

            st->hdr_stage_len = 0;
            st->type = OMNI_SUBOP_RLEV2_DELTA;
            st->first_byte = first;
            st->bit_size = bit_size;
            st->run_length = run_length;
            st->run_read = 0;
            st->first_value = first_value;
            st->prev_value = first_value;
            st->delta_base = delta_base;
            st->phase = 0;
            rlev2_reset_bits(st);
            return OMNI_SUBOP_OK;
        }
    }
}

/* ---- PATCHED_BASE pre-decode phases (resumable across NEED_INPUT) ---- */

static inline int32_t rlev2_patched_predecode_payload(
    OmniSubOpRlev2State* st) {
    const uint32_t need = (uint32_t)(st->run_length - st->unpacked_idx);
    uint32_t done = 0;
    const int32_t rc = rlev2_read_longs(
        st, st->unpacked + st->unpacked_idx, need, (uint32_t)st->bit_size,
        &done);
    st->unpacked_idx += done;
    if (rc != OMNI_SUBOP_OK) {
        return rc; /* resumable at unpacked_idx */
    }
    /* Sub-byte padding is thrown out before the patch list. */
    rlev2_reset_bits(st);
    st->phase = 2; /* patch list decode in progress */
    st->patch_idx = 0;
    return OMNI_SUBOP_OK;
}

static inline int32_t rlev2_patched_predecode_patchlist(
    OmniSubOpRlev2State* st) {
    const uint32_t need = st->patch_list_len - (uint32_t)st->patch_idx;
    uint32_t done = 0;
    const int32_t rc = rlev2_read_longs(
        st, st->unpacked_patch + st->patch_idx, need,
        st->patch_list_bit_width, &done);
    st->patch_idx += done;
    if (rc != OMNI_SUBOP_OK) {
        return rc; /* resumable at patch_idx */
    }
    rlev2_reset_bits(st);
    st->patch_mask = ((uint64_t)1 << st->patch_bit_size) - 1;
    /* patch_idx switches from decode-progress semantics (== pl here) to
     * the emission cursor: the next patch entry to apply. */
    st->patch_idx = 0;
    rlev2_adjust_gap_and_patch(st);
    st->phase = 0;
    st->run_read = 0;   /* run is now ready for emission */
    st->unpacked_idx = 0;
    return OMNI_SUBOP_OK;
}

/* Prepares the current run: parses the header and (for PATCHED_BASE)
 * completes the pre-decode. Loops until the run is emittable. */
static inline int32_t rlev2_prepare_run(OmniSubOpRlev2State* st) {
    while (st->run_read == st->run_length) {
        int32_t rc;
        if (st->phase == 1) {
            rc = rlev2_patched_predecode_payload(st);
        } else if (st->phase == 2) {
            rc = rlev2_patched_predecode_patchlist(st);
        } else {
            rc = rlev2_parse_run_header(st);
        }
        if (rc != OMNI_SUBOP_OK) {
            return rc;
        }
    }
    return OMNI_SUBOP_OK;
}

/* ---- per-encoding emission (advances run_read; reports progress) ---- */

static inline int32_t rlev2_emit_short_repeat(
    OmniSubOpRlev2State* st,
    int64_t* out,
    uint32_t n,
    uint32_t* got) {
#if defined(__ARM_FEATURE_SVE)
    rlev2_sve_fill(st->first_value, out, n);
#else
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = st->first_value;
    }
#endif
    st->run_read += n;
    *got = n;
    return OMNI_SUBOP_OK; /* no stream reads */
}

static inline int32_t rlev2_emit_direct(
    OmniSubOpRlev2State* st,
    int64_t* out,
    uint32_t n,
    uint32_t* got) {
    uint32_t done = 0;
    const int32_t rc =
        rlev2_read_longs(st, out, n, (uint32_t)st->bit_size, &done);
    if (st->is_signed && done > 0) {
#if defined(__ARM_FEATURE_SVE)
        rlev2_sve_zigzag(out, done);
#else
        for (uint32_t i = 0; i < done; ++i) {
            out[i] = rlev2_zigzag_decode((uint64_t)out[i]);
        }
#endif
    }
    st->run_read += done;
    *got = done;
    return rc;
}

static inline int32_t rlev2_emit_patched(
    OmniSubOpRlev2State* st,
    int64_t* out,
    uint32_t n,
    uint32_t* got) {
    for (uint32_t i = 0; i < n; ++i) {
        if (st->unpacked_idx != st->actual_gap) {
            out[i] = st->base_value + st->unpacked[st->unpacked_idx];
        } else {
            const int64_t patched = st->unpacked[st->unpacked_idx] |
                ((int64_t)st->cur_patch << st->bit_size);
            out[i] = st->base_value + patched;
            ++st->patch_idx;
            if (st->patch_idx < st->patch_list_len) {
                rlev2_adjust_gap_and_patch(st);
                /* next gap is relative to the current position */
                st->actual_gap += st->unpacked_idx;
            }
        }
        ++st->run_read;
        ++st->unpacked_idx;
    }
    *got = n;
    return OMNI_SUBOP_OK; /* emission reads no stream bytes */
}

static inline int32_t rlev2_emit_delta(
    OmniSubOpRlev2State* st,
    int64_t* out,
    uint32_t n,
    uint32_t* got) {
    uint32_t emitted = 0;

    if (st->run_read == 0 && emitted < n) {
        out[emitted++] = st->first_value;
        ++st->run_read;
    }

    if (st->bit_size == 0) {
        /* Fixed delta: pure arithmetic progression from prev_value. */
        const uint32_t m = n - emitted;
        if (m > 0) {
#if defined(__ARM_FEATURE_SVE)
            rlev2_sve_delta_ramp(&st->prev_value, st->delta_base, out + emitted, m);
#else
            for (uint32_t i = 0; i < m; ++i) {
                st->prev_value += st->delta_base;
                out[emitted + i] = st->prev_value;
            }
#endif
            emitted += m;
            st->run_read += m;
        }
        *got = emitted;
        return OMNI_SUBOP_OK;
    }

    if (st->run_read == 1 && emitted < n) {
        st->prev_value = st->first_value + st->delta_base;
        out[emitted++] = st->prev_value;
        ++st->run_read;
    }

    while (emitted < n) {
        uint32_t done = 0;
        const int32_t rc = rlev2_read_longs(
            st, out + emitted, n - emitted, (uint32_t)st->bit_size, &done);
        if (done > 0) {
            /* Raw deltas are in place; accumulate them into values. */
#if defined(__ARM_FEATURE_SVE)
            rlev2_sve_delta_scan(&st->prev_value, st->delta_base, out + emitted, done);
#else
            for (uint32_t i = 0; i < done; ++i) {
                if (st->delta_base < 0) {
                    st->prev_value -= out[emitted + i];
                } else {
                    st->prev_value += out[emitted + i];
                }
                out[emitted + i] = st->prev_value;
            }
#endif
            emitted += done;
            st->run_read += done;
        }
        if (rc != OMNI_SUBOP_OK) {
            *got = emitted;
            return rc;
        }
    }
    *got = emitted;
    return OMNI_SUBOP_OK;
}

/* ---- per-encoding skip (advances state without materializing) ---- */

static inline int32_t rlev2_skip_short_repeat(
    OmniSubOpRlev2State* st,
    uint32_t n,
    uint32_t* skipped) {
    st->run_read += n; /* repeated value: just count */
    *skipped = n;
    return OMNI_SUBOP_OK;
}

static inline int32_t rlev2_skip_direct(
    OmniSubOpRlev2State* st,
    uint32_t n,
    uint32_t* skipped) {
    uint32_t done = 0;

    /* Complete a staged partial value first: it is one of the skipped
     * values (the bits already consumed belong to it). */
    if (st->val_stage_bits > 0 && n > 0) {
        uint64_t v = 0;
        if (rlev2_read_value_scalar(
                st, (uint32_t)st->bit_size, &v) != OMNI_SUBOP_OK) {
            *skipped = 0;
            return OMNI_SUBOP_NEED_INPUT;
        }
        ++done;
        ++st->run_read;
    }

    /* Chunk the arithmetic advance: each chunk's bits are guaranteed to
     * fit the available window, so the advance always completes. When
     * not even one value fits, everything still available is drained
     * into the value stage (NEED_INPUT leaves no unconsumed bits). */
    while (done < n) {
        const uint64_t avail = rlev2_bits_avail(st);
        uint64_t can = avail / st->bit_size;
        if (can > (uint64_t)(n - done)) {
            can = n - done;
        }
        if (can == 0) {
            if (avail > 0) {
                rlev2_drain_into_stage(st);
            }
            *skipped = done;
            return OMNI_SUBOP_NEED_INPUT;
        }
        const int32_t rc = rlev2_advance_bits(st, can * st->bit_size);
        if (rc != OMNI_SUBOP_OK) {
            *skipped = done;
            return rc; /* defensive: can is pre-fitted */
        }
        st->run_read += can;
        done += (uint32_t)can;
    }
    *skipped = n;
    return OMNI_SUBOP_OK;
}

static inline int32_t rlev2_skip_patched(
    OmniSubOpRlev2State* st,
    uint32_t n,
    uint32_t* skipped) {
    for (uint32_t i = 0; i < n; ++i) {
        if (st->unpacked_idx == st->actual_gap) {
            ++st->patch_idx;
            if (st->patch_idx < st->patch_list_len) {
                rlev2_adjust_gap_and_patch(st);
                st->actual_gap += st->unpacked_idx;
            }
        }
        ++st->run_read;
        ++st->unpacked_idx;
    }
    *skipped = n;
    return OMNI_SUBOP_OK;
}

static inline int32_t rlev2_skip_delta(
    OmniSubOpRlev2State* st,
    uint32_t n,
    uint32_t* skipped) {
    if (st->bit_size == 0) {
        /* Fixed delta: arithmetic. run_read == 0 means the first value
         * occupies position 0 with no delta added (off-by-one guard,
         * blueprint #61). */
        if (st->run_read == 0) {
            if (n == 1) {
                st->prev_value = st->first_value;
            } else {
                st->prev_value =
                    st->first_value + (int64_t)(n - 1) * st->delta_base;
            }
        } else {
            st->prev_value += (int64_t)n * st->delta_base;
        }
        st->run_read += n;
        *skipped = n;
        return OMNI_SUBOP_OK;
    }

    /* Variable delta: mirror nextDelta's control flow. */
    uint32_t remaining = n;
    if (st->run_read == 0 && remaining > 0) {
        ++st->run_read; /* position 0: first_value */
        --remaining;
    }
    if (st->run_read < 2 && remaining > 0) {
        st->prev_value = st->first_value + st->delta_base;
        ++st->run_read; /* position 1 */
        --remaining;
    }
    uint32_t done_total = n - remaining;

    while (remaining > 0) {
        /* Deltas are read into a scratch chunk and accumulated. */
        int64_t local_scratch[256];
        int64_t* scratch = local_scratch;
        uint32_t cap = 256;
        if (st->unpacked != NULL && st->unpacked_capacity >= 256) {
            scratch = st->unpacked;
            cap = st->unpacked_capacity;
        }
        const uint32_t chunk = (remaining < cap) ? remaining : cap;
        uint32_t done = 0;
        const int32_t rc = rlev2_read_longs(
            st, scratch, chunk, (uint32_t)st->bit_size, &done);
        for (uint32_t i = 0; i < done; ++i) {
            if (st->delta_base < 0) {
                st->prev_value -= scratch[i];
            } else {
                st->prev_value += scratch[i];
            }
        }
        remaining -= done;
        st->run_read += done;
        done_total += done;
        if (rc != OMNI_SUBOP_OK) {
            *skipped = done_total;
            return rc;
        }
    }
    *skipped = n;
    return OMNI_SUBOP_OK;
}

/* ---- entry implementations ---- */

static inline int32_t omni_subop_rlev2_next_batch_impl(
    OmniSubOpRlev2State* st,
    int64_t* out,
    int32_t num_values,
    int32_t* out_num) {
    uint32_t done = 0;
    while (done < (uint32_t)num_values) {
        int32_t rc = rlev2_prepare_run(st);
        if (rc != OMNI_SUBOP_OK) {
            *out_num = (int32_t)done;
            return rc;
        }
        const uint64_t run_left = st->run_length - st->run_read;
        const uint32_t want = (uint32_t)(
            (run_left < (uint64_t)((uint32_t)num_values - done))
                ? run_left
                : (uint64_t)((uint32_t)num_values - done));
        uint32_t got = 0;
        switch (st->type) {
            case OMNI_SUBOP_RLEV2_SHORT_REPEAT:
                rc = rlev2_emit_short_repeat(st, out + done, want, &got);
                break;
            case OMNI_SUBOP_RLEV2_DIRECT:
                rc = rlev2_emit_direct(st, out + done, want, &got);
                break;
            case OMNI_SUBOP_RLEV2_PATCHED_BASE:
                rc = rlev2_emit_patched(st, out + done, want, &got);
                break;
            case OMNI_SUBOP_RLEV2_DELTA:
                rc = rlev2_emit_delta(st, out + done, want, &got);
                break;
            default:
                *out_num = (int32_t)done;
                return OMNI_SUBOP_ERR_CORRUPT;
        }
        done += got;
        if (rc != OMNI_SUBOP_OK) {
            *out_num = (int32_t)done;
            return rc;
        }
    }
    *out_num = num_values;
    return OMNI_SUBOP_OK;
}

static inline int32_t omni_subop_rlev2_skip_values_impl(
    OmniSubOpRlev2State* st,
    uint64_t num_values,
    uint64_t* out_skipped) {
    uint64_t done = 0;
    while (done < num_values) {
        int32_t rc = rlev2_prepare_run(st);
        if (rc != OMNI_SUBOP_OK) {
            *out_skipped = done;
            return rc;
        }
        const uint64_t run_left = st->run_length - st->run_read;
        const uint64_t want =
            (run_left < num_values - done) ? run_left : num_values - done;
        const uint32_t n = (uint32_t)want;
        uint32_t got = 0;
        switch (st->type) {
            case OMNI_SUBOP_RLEV2_SHORT_REPEAT:
                rc = rlev2_skip_short_repeat(st, n, &got);
                break;
            case OMNI_SUBOP_RLEV2_DIRECT:
                rc = rlev2_skip_direct(st, n, &got);
                break;
            case OMNI_SUBOP_RLEV2_PATCHED_BASE:
                rc = rlev2_skip_patched(st, n, &got);
                break;
            case OMNI_SUBOP_RLEV2_DELTA:
                rc = rlev2_skip_delta(st, n, &got);
                break;
            default:
                *out_skipped = done;
                return OMNI_SUBOP_ERR_CORRUPT;
        }
        done += got;
        if (rc != OMNI_SUBOP_OK) {
            *out_skipped = done;
            return rc;
        }
    }
    *out_skipped = num_values;
    return OMNI_SUBOP_OK;
}

#endif /* OMNI_SUBOP_RLEV2_CORE_H */
