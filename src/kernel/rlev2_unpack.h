/*
 * OmniSubOperator - nextBatch-skipPending micro-operator.
 * RLEv2 bit-unpack primitives over the caller-refilled window.
 *
 * Core protocol invariant (the whole file is built around it):
 *
 *   When any reader returns OMNI_SUBOP_NEED_INPUT, the window is fully
 *   exhausted (buf_start == buf_end) and every bit that belongs to a
 *   not-yet-complete structure is carried inside the state. The caller
 *   may therefore refill the window however its engine does (including
 *   stream Next(), which invalidates the old block) and retry the
 *   remaining count with the same entry point.
 *
 * Two carry mechanisms implement that:
 *
 *  - Header staging (hdr_stage[32] / hdr_stage_len): run headers, big
 *    endian fields and varints are pulled byte-by-byte through
 *    rlev2_reader_*; every byte pulled from the window is also appended
 *    to the stage, so a refill mid-header loses nothing. A successful
 *    parse clears the stage; a retry re-reads it and continues.
 *
 *  - Partial value staging (val_stage / val_stage_bits): payload bit
 *    reads are value-atomic; when a value cannot complete inside the
 *    remaining bits, everything still available is drained into the
 *    stage (bounded: < 64 bits) and NEED_INPUT is returned.
 *
 * The SVE bulk path (blueprint #79 readLongsSveBatch port) gathers
 * bytes starting at the residual byte (buf_start - 1). The engines may
 * recycle a stream block on refill, so before gathering we "warm up"
 * with a few scalar value reads until the residual byte lives inside
 * the current window (or is fully drained) — the blueprint instead
 * re-reads *(bufferStart - 1), which can hit recycled memory when a
 * mid-run refill happened through the slow path.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_RLEV2_UNPACK_H
#define OMNI_SUBOP_RLEV2_UNPACK_H

#include <stdint.h>

#include "rlev2_batch.h"

/* ---- wire-format tables (velox dwio/dwrf/common/RLEv2.cpp ports) ----
 * FixedBitSizes: 5-bit code in run headers -> actual bit width. */

/* Maps the 5-bit width code to the decoded bit width (1..64). */
static inline uint32_t rlev2_decode_bit_width(uint32_t n) {
    /* enum FixedBitSizes { ZERO=0, ..., TWENTYFOUR=23, TWENTYSIX=24,
     * TWENTYEIGHT=25, THIRTY=26, THIRTYTWO=27, FORTY=28, FORTYEIGHT=29,
     * FIFTYSIX=30, SIXTYFOUR=31 } */
    if (n <= 23) {
        return n + 1;
    } else if (n == 24) {
        return 26;
    } else if (n == 25) {
        return 28;
    } else if (n == 26) {
        return 30;
    } else if (n == 27) {
        return 32;
    } else if (n == 28) {
        return 40;
    } else if (n == 29) {
        return 48;
    } else if (n == 30) {
        return 56;
    } else {
        return 64;
    }
}

/* Rounds n up to the nearest representable fixed bit width. */
static inline uint32_t rlev2_get_closest_fixed_bits(uint32_t n) {
    if (n == 0) {
        return 1;
    }
    if (n >= 1 && n <= 24) {
        return n;
    } else if (n > 24 && n <= 26) {
        return 26;
    } else if (n > 26 && n <= 28) {
        return 28;
    } else if (n > 28 && n <= 30) {
        return 30;
    } else if (n > 30 && n <= 32) {
        return 32;
    } else if (n > 32 && n <= 40) {
        return 40;
    } else if (n > 40 && n <= 48) {
        return 48;
    } else if (n > 48 && n <= 56) {
        return 56;
    } else {
        return 64;
    }
}

/* ZigZag: wire encoding of signed values in DIRECT/SHORT_REPEAT/DELTA. */
static inline int64_t rlev2_zigzag_decode(uint64_t u) {
    return (int64_t)((u >> 1) ^ (0 - (u & 1)));
}

/* ---- header reader: staged, byte-granular (atomic via the stage) ---- */

typedef struct rlev2_reader {
    OmniSubOpRlev2State* st;
    uint32_t pos; /* next staged byte to serve */
} rlev2_reader;

static inline void rlev2_reader_init(
    rlev2_reader* r,
    OmniSubOpRlev2State* st) {
    r->st = st;
    r->pos = 0;
}

/* Reads one byte, serving the stage first and appending window bytes to
 * it. Returns NEED_INPUT only with the window exhausted (bytes staged). */
static inline int32_t rlev2_reader_u8(rlev2_reader* r, uint8_t* out) {
    OmniSubOpRlev2State* st = r->st;
    if (r->pos < st->hdr_stage_len) {
        *out = st->hdr_stage[r->pos++];
        return OMNI_SUBOP_OK;
    }
    if (st->buf_start >= st->buf_end) {
        return OMNI_SUBOP_NEED_INPUT;
    }
    if (st->hdr_stage_len >= sizeof(st->hdr_stage)) {
        return OMNI_SUBOP_ERR_CORRUPT;
    }
    const uint8_t b = *st->buf_start++;
    st->hdr_stage[st->hdr_stage_len++] = b;
    r->pos = st->hdr_stage_len;
    *out = b;
    return OMNI_SUBOP_OK;
}

/* Reads n big-endian bytes (1..8) as an unsigned value. Resumable: the
 * stage replays bytes already consumed on a retry. */
static inline int32_t rlev2_reader_be(
    rlev2_reader* r,
    uint32_t n,
    uint64_t* out) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t b = 0;
        const int32_t rc = rlev2_reader_u8(r, &b);
        if (rc != OMNI_SUBOP_OK) {
            return rc;
        }
        v = (v << 8) | b;
    }
    *out = v;
    return OMNI_SUBOP_OK;
}

/* Reads a LEB128 varint (max 10 bytes); a non-terminating varint is a
 * corrupt stream. */
static inline int32_t rlev2_reader_varint(rlev2_reader* r, uint64_t* out) {
    uint64_t v = 0;
    for (uint32_t k = 0; k < 10; ++k) {
        uint8_t b = 0;
        const int32_t rc = rlev2_reader_u8(r, &b);
        if (rc != OMNI_SUBOP_OK) {
            return rc;
        }
        v |= (uint64_t)(b & 0x7f) << (7 * k);
        if ((b & 0x80) == 0) {
            *out = v;
            return OMNI_SUBOP_OK;
        }
    }
    return OMNI_SUBOP_ERR_CORRUPT;
}

/* ---- state cursor: payload bit reads ---- */

/* Bits readable without a refill: residual + whole window bytes. */
static inline uint64_t rlev2_bits_avail(const OmniSubOpRlev2State* st) {
    return (uint64_t)st->bits_left +
           8u * (uint64_t)(st->buf_end - st->buf_start);
}

/* Reads exactly w bits MSB-first without any availability check (the
 * engines' readLongs scalar body; w in [1,64], caller guarantees the
 * bits are available). */
static inline void rlev2_take_bits(
    OmniSubOpRlev2State* st,
    uint32_t fb,
    uint64_t* val) {
    uint64_t result = 0;
    uint64_t bits_left_to_read = fb;
    while (bits_left_to_read > st->bits_left) {
        result = (result << st->bits_left) |
                 (st->cur_byte & (((uint32_t)1 << st->bits_left) - 1));
        bits_left_to_read -= st->bits_left;
        st->cur_byte = *st->buf_start++;
        st->bits_left = 8;
    }
    if (bits_left_to_read > 0) {
        st->bits_left -= (uint32_t)bits_left_to_read;
        result = (result << bits_left_to_read) |
                 ((st->cur_byte >> st->bits_left) &
                  (((uint32_t)1 << bits_left_to_read) - 1));
    }
    *val = result;
}

/* Drains every still-available bit (residual first, then whole window
 * bytes) into the partial-value stage. Bounded: the caller only drains
 * when fewer than one value's bits remain, so val_stage_bits stays < 64.
 * Leaves the window exhausted (the NEED_INPUT precondition). */
static inline void rlev2_drain_into_stage(OmniSubOpRlev2State* st) {
    while (st->bits_left > 0) {
        st->val_stage = (st->val_stage << 1) |
                        ((st->cur_byte >> (st->bits_left - 1)) & 1u);
        --st->bits_left;
        ++st->val_stage_bits;
    }
    while (st->buf_start < st->buf_end) {
        const uint8_t b = *st->buf_start++;
        for (int32_t i = 7; i >= 0; --i) {
            st->val_stage = (st->val_stage << 1) | ((b >> i) & 1u);
            ++st->val_stage_bits;
        }
        st->cur_byte = b;
    }
}

/* Reads one fb-bit value MSB-first, value-atomic. Completes a staged
 * partial value first. On NEED_INPUT everything available has been
 * drained into the stage and the window is exhausted. fb in [1,64];
 * retries after NEED_INPUT must use the same fb (same stream context). */
static inline int32_t rlev2_read_value_scalar(
    OmniSubOpRlev2State* st,
    uint32_t fb,
    uint64_t* val) {
    if (st->val_stage_bits > 0) {
        const uint32_t need = fb - st->val_stage_bits;
        if (rlev2_bits_avail(st) < need) {
            rlev2_drain_into_stage(st);
            return OMNI_SUBOP_NEED_INPUT;
        }
        uint64_t rest = 0;
        rlev2_take_bits(st, need, &rest);
        *val = (st->val_stage << need) | rest;
        st->val_stage = 0;
        st->val_stage_bits = 0;
        return OMNI_SUBOP_OK;
    }
    if (rlev2_bits_avail(st) < fb) {
        rlev2_drain_into_stage(st);
        return OMNI_SUBOP_NEED_INPUT;
    }
    rlev2_take_bits(st, fb, val);
    return OMNI_SUBOP_OK;
}

/* Advances the bit cursor by total_bits without materializing values
 * (DIRECT skip). Only called with amounts guaranteed to fit in the
 * available bits (value-chunked by the caller). Mirrors the blueprint's
 * skipValues DIRECT branch, including the bits_left==0 stale-cur_byte
 * contract. */
static inline int32_t rlev2_advance_bits(
    OmniSubOpRlev2State* st,
    uint64_t total_bits) {
    if (total_bits <= (uint64_t)st->bits_left) {
        st->bits_left -= (uint32_t)total_bits;
        return OMNI_SUBOP_OK;
    }
    const uint64_t need = total_bits - st->bits_left; /* bits still needed */
    const uint64_t extra = (need + 7) / 8;            /* bytes to read */
    if ((uint64_t)(st->buf_end - st->buf_start) < extra) {
        return OMNI_SUBOP_NEED_INPUT; /* defensive; callers pre-chunk */
    }
    if (extra > 0) {
        /* cur_byte must be the last byte read, exactly like the
         * readByte loop this replaces. */
        st->cur_byte = st->buf_start[extra - 1];
    }
    st->buf_start += extra;
    /* bits_left == 0 leaves a stale cur_byte; the scalar reader then
     * takes a fresh byte for its next value (same contract as the
     * engine). */
    st->bits_left = (uint32_t)(extra * 8 - need);
    return OMNI_SUBOP_OK;
}

#if defined(__ARM_FEATURE_SVE)
#include <arm_sve.h>

/* SVE bulk MSB-first unpack (blueprint #79 readLongsSveBatch port).
 * Decodes as many whole svcntd()-lane vectors as fit in the window and
 * returns the number of values decoded (0 when the fast path does not
 * apply). The caller guarantees val_stage is empty and the residual
 * byte is inside the current window (warmup in rlev2_read_longs). */
static inline uint64_t rlev2_sve_batch(
    OmniSubOpRlev2State* st,
    int64_t* out,
    uint32_t n,
    uint32_t fb) {
    const uint64_t lanes = svcntd();
    uint64_t vec_len = ((uint64_t)n / lanes) * lanes;
    if (fb == 0 || fb > 32 || vec_len == 0) {
        return 0;
    }

    /* 'base' is the byte holding the residual cur_byte bits and 'r' the
     * bit offset of the next unread bit inside it (8 when drained). */
    const uint8_t* base = st->buf_start - 1;
    const uint64_t r = 8u - st->bits_left;

    /* The widest table load starts at base + ((r + (vec_len-1)*fb) >> 3)
     * and reads svcntb() bytes; keep the whole range inside the window
     * (vector count limited by availability instead of all-or-nothing,
     * so a straddling call still decodes the vectors that fit). */
    const int64_t byte_limit =
        (int64_t)(st->buf_end - base) - (int64_t)svcntb();
    if (byte_limit < 0) {
        return 0;
    }
    /* r + (vec_len-1)*fb <= 8*byte_limit + 7 */
    const uint64_t budget = 8u * (uint64_t)byte_limit + 7u;
    if (budget < r) {
        return 0;
    }
    const uint64_t fits = (budget - r) / fb + 1u;
    if (vec_len > fits) {
        vec_len = (fits / lanes) * lanes;
        if (vec_len == 0) {
            return 0;
        }
    }

    const svbool_t pg64 = svptrue_b64();
    const svbool_t pg16 = svptrue_b16();
    const svbool_t pg8 = svptrue_b8();
    const svuint16_t elem = svindex_u16(0, 1);
    /* u16 element e of the table index vector covers bytes 2e and 2e+1,
     * i.e. u64 lane e>>2 and byte pair (2*(e&3), 2*(e&3)+1) in it. */
    const svuint16_t lane16 = svlsr_n_u16_x(pg16, elem, 2);
    const svuint16_t pair_in_lane = svand_n_u16_x(pg16, elem, 3);
    const svuint64_t lane64 = svindex_u64(0, 1);
    const svuint64_t vfb = svdup_n_u64(fb);
    const svuint64_t vmask = svdup_n_u64((1ULL << fb) - 1);

    for (uint64_t i = 0; i < vec_len; i += lanes) {
        const uint64_t t0 = r + i * fb;
        const uint64_t rbase = t0 & 7;
        const uint8_t* g = base + (t0 >> 3);

        /* Byte j of lane k loads from stream byte (windowStart(k) + 7 - j):
         * each lane reads a big-endian window of the stream. */
        const svuint16_t bit = svadd_n_u16_x(
            pg16,
            svmul_n_u16_x(pg16, lane16, (uint16_t)fb),
            (uint16_t)rbase);
        const svuint16_t lo = svsub_u16_x(
            pg16,
            svadd_n_u16_x(pg16, svlsr_n_u16_x(pg16, bit, 3), 7),
            svadd_u16_x(pg16, pair_in_lane, pair_in_lane));
        const svuint16_t idx16 = svorr_u16_x(
            pg16, lo, svlsl_n_u16_x(pg16, svsub_n_u16_x(pg16, lo, 1), 8));
        const svuint64_t words = svreinterpret_u64_u8(
            svtbl_u8(svld1_u8(pg8, g), svreinterpret_u8_u16(idx16)));

        /* Extract bits [64-fb-(t&7), 64-(t&7)) of each BE window. */
        const svuint64_t bit64 = svadd_u64_x(
            pg64, svmul_u64_x(pg64, lane64, vfb), svdup_n_u64(rbase));
        const svuint64_t shift = svsub_u64_x(
            pg64,
            svsub_u64_x(pg64, svdup_n_u64(64), vfb),
            svand_n_u64_x(pg64, bit64, 7));
        svst1_u64(
            pg64,
            reinterpret_cast<uint64_t*>(out + i),
            svand_u64_x(pg64, svlsr_u64_x(pg64, words, shift), vmask));
    }

    /* Advance the cursor exactly as the scalar loop would. */
    const uint64_t total_bits = r + vec_len * fb;
    const uint64_t m = total_bits & 7;
    const uint8_t* p_new = base + (total_bits >> 3) + (m != 0 ? 1 : 0);
    if (p_new - 1 != base) {
        st->cur_byte = *(p_new - 1);
    }
    /* p_new - 1 == base: no byte past the residual one was consumed and
     * cur_byte already carries it. */
    st->bits_left = m != 0 ? (uint32_t)(8 - m) : 0;
    st->buf_start = p_new;
    return vec_len;
}
#endif /* __ARM_FEATURE_SVE */

/* Reads n values of fb bits into out. Returns OMNI_SUBOP_OK (all n) or
 * OMNI_SUBOP_NEED_INPUT (*n_done = values decoded so far; everything
 * still available is staged, the window is exhausted, and the state is
 * consistent at the last complete value). SVE bulk + scalar tail. */
static inline int32_t rlev2_read_longs(
    OmniSubOpRlev2State* st,
    int64_t* out,
    uint32_t n,
    uint32_t fb,
    uint32_t* n_done) {
    uint32_t done = 0;

    /* Complete a staged partial value first (scalar, same math). */
    if (st->val_stage_bits > 0 && n > 0) {
        uint64_t v = 0;
        if (rlev2_read_value_scalar(st, fb, &v) != OMNI_SUBOP_OK) {
            *n_done = 0;
            return OMNI_SUBOP_NEED_INPUT;
        }
        out[done++] = (int64_t)v;
    }

#if defined(__ARM_FEATURE_SVE)
    if (fb >= 1 && fb <= 32 && n - done >= 8) {
        /* Warm-up: make the residual byte an in-window byte so the SVE
         * gather never reads pre-refill (possibly recycled) memory. Values
         * that fit entirely in the residual byte first, then one crossing
         * value; both are plain scalar reads, so same-math holds. */
        while (done < n && st->bits_left >= fb) {
            uint64_t v = 0;
            (void)rlev2_read_value_scalar(st, fb, &v);
            out[done++] = (int64_t)v;
        }
        if (done < n && st->bits_left > 0) {
            uint64_t v = 0;
            if (rlev2_read_value_scalar(st, fb, &v) != OMNI_SUBOP_OK) {
                *n_done = done;
                return OMNI_SUBOP_NEED_INPUT;
            }
            out[done++] = (int64_t)v;
        }
        done += (uint32_t)rlev2_sve_batch(st, out + done, n - done, fb);
    }
#endif

    while (done < n) {
        uint64_t v = 0;
        if (rlev2_read_value_scalar(st, fb, &v) != OMNI_SUBOP_OK) {
            *n_done = done;
            return OMNI_SUBOP_NEED_INPUT;
        }
        out[done++] = (int64_t)v;
    }
    *n_done = n;
    return OMNI_SUBOP_OK;
}

#endif /* OMNI_SUBOP_RLEV2_UNPACK_H */
