/*
 * OmniSubOperator - nextBatch-skipPending micro-operator
 * OmniRuntime adapter: batch decode/skip over OmniRleDecoderV2.
 *
 * Included (macro-gated) by the OmniOperator-side seam
 * (core/src/reader/orc/omni_subop_reader_seam.h + OmniRLEv2.cc). The
 * adapter owns:
 *  - the per-decoder kernel state + output scratch (Rlev2SubOpState),
 *    persisted in the decoder instance so the stream stays sticky;
 *  - the nulls-peel batch loop: nulls bitmap semantics mirror the
 *    engine's BitUtil::IsBitSet (LSB-first in 64-bit words, bit set =
 *    null; null rows consume no stream values and leave the output
 *    untouched), narrowing via static_cast<T> at the scatter;
 *  - the NEED_INPUT refill loop, driven by a callable the seam supplies
 *    over the decoder's own orc InputStream (protected member access
 *    stays inside the engine's member function).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_ADAPTER_OMNIRUNTIME_RLEV2_BATCH_H
#define OMNI_SUBOP_ADAPTER_OMNIRUNTIME_RLEV2_BATCH_H

#include <stdint.h>

#include <stdexcept>
#include <string>
#include <vector>

#include "kernel/common/error_code.h"
#include "kernel/common/rlev2/rlev2_batch.h"

namespace omni_subop {
namespace omniruntime_adapter {

/* Per-decoder kernel state + output scratch, owned by the seam as a
 * macro-gated decoder member. outScratch holds one segment of int64
 * values between the kernel and the (possibly narrower) T output. */
struct Rlev2SubOpState {
    OmniSubOpRlev2State st;
    std::vector<int64_t> outScratch;
    bool initialized = false;
};

/* Bit test mirroring BitUtil::IsBitSet<uint64_t>: word idx/64, bit
 * idx%64 (LSB first), bit set = null. */
static inline bool rlev2IsNullBit(const uint64_t* nulls, uint64_t idx) {
    return (nulls[idx >> 6] >> (idx & 63)) & 1u;
}

/* Refills the kernel window via the engine stream (the callable wraps
 * SeekableInputStream::Next and returns false at end of stream).
 * NEED_INPUT guarantees the old window was exhausted, so a plain Next()
 * never loses bytes (see rlev2_unpack.h). */
template <typename RefillFn>
static inline void rlev2Refill(OmniSubOpRlev2State& st, RefillFn&& refill) {
    const void* ptr = nullptr;
    int32_t len = 0;
    if (!refill(&ptr, &len) || ptr == nullptr || len <= 0) {
        throw std::runtime_error(
            "OmniSubOperator rlev2: input stream exhausted mid-decode "
            "(corrupt stream or misaligned request)");
    }
    st.buf_start = static_cast<const uint8_t*>(ptr);
    st.buf_end = st.buf_start + static_cast<uint64_t>(len);
}

static inline void rlev2ThrowFatal(const char* where, int32_t rc) {
    throw std::runtime_error(
        std::string("OmniSubOperator rlev2: fatal kernel error ") +
        std::to_string(rc) + " in " + where);
}

/*
 * Initializes (or re-initializes after a seek) the kernel state at a
 * run boundary. scratch/patchScratch are the decoder's literals and
 * unpackedPatch DataBuffers, resized once to cover the largest run
 * (512 values) plus the patch list; their backing pointers must stay
 * stable afterwards (they will: nothing grows them again).
 * The first window is loaded eagerly through refill.
 */
template <typename RefillFn>
static inline void rlev2InitState(
    OmniSubOpRlev2State& st,
    bool isSigned,
    int64_t* scratch,
    int64_t* patchScratch,
    uint32_t scratchCapacity,
    RefillFn&& refill) {
    st = OmniSubOpRlev2State();
    st.is_signed = isSigned ? 1u : 0u;
    st.unpacked = scratch;
    st.unpacked_patch = patchScratch;
    st.unpacked_capacity = scratchCapacity;
    rlev2Refill(st, std::forward<RefillFn>(refill));
}

/*
 * Decodes numValues rows into data (T output), honoring the nulls
 * bitmap: null rows consume no stream values and are not written.
 * NEED_INPUT from the kernel resumes transparently via refill.
 */
template <typename T, typename RefillFn>
static inline void rlev2NextSegment(
    Rlev2SubOpState& s,
    T* data,
    uint64_t numValues,
    const uint64_t* nulls,
    RefillFn&& refill) {
    OmniSubOpRlev2State& st = s.st;
    uint64_t nRead = 0;
    while (nRead < numValues) {
        uint64_t seg;
        if (nulls != nullptr) {
            seg = 0;
            while (nRead + seg < numValues &&
                   !rlev2IsNullBit(nulls, nRead + seg)) {
                ++seg;
            }
            if (seg == 0) {
                ++nRead; /* null row: no value, output untouched */
                continue;
            }
        } else {
            seg = numValues - nRead;
        }
        if (s.outScratch.size() < seg) {
            s.outScratch.resize(seg);
        }
        uint64_t got = 0;
        while (got < seg) {
            int32_t done = 0;
            const int32_t rc = omni_subop_rlev2_next_batch(
                &st,
                s.outScratch.data() + got,
                (int32_t)(seg - got),
                &done);
            if (rc == OMNI_SUBOP_OK) {
                got += (uint64_t)done;
                break;
            }
            if (rc == OMNI_SUBOP_NEED_INPUT) {
                got += (uint64_t)done;
                rlev2Refill(st, std::forward<RefillFn>(refill));
                continue;
            }
            rlev2ThrowFatal("next_batch", rc);
        }
        for (uint64_t k = 0; k < seg; ++k) {
            data[nRead + k] = static_cast<T>(s.outScratch[k]);
        }
        nRead += seg;
    }
}

/* Skips numValues values (non-null count semantics, same as the base
 * class skip: the caller converts rows to value counts). */
template <typename RefillFn>
static inline void rlev2SkipSegment(
    Rlev2SubOpState& s,
    uint64_t numValues,
    RefillFn&& refill) {
    OmniSubOpRlev2State& st = s.st;
    uint64_t got = 0;
    while (got < numValues) {
        uint64_t done = 0;
        const int32_t rc =
            omni_subop_rlev2_skip_values(&st, numValues - got, &done);
        if (rc == OMNI_SUBOP_OK) {
            got += done;
            break;
        }
        if (rc == OMNI_SUBOP_NEED_INPUT) {
            got += done;
            rlev2Refill(st, std::forward<RefillFn>(refill));
            continue;
        }
        rlev2ThrowFatal("skip_values", rc);
    }
}

} // namespace omniruntime_adapter
} // namespace omni_subop

#endif /* OMNI_SUBOP_ADAPTER_OMNIRUNTIME_RLEV2_BATCH_H */
