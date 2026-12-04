/*
 * OmniSubOperator - nextBatch-skipPending micro-operator kernel tests.
 *
 * Verification backbone (design doc §六 level ①):
 *  - Golden: synthetic RLEv2 streams (all four encodings x key widths x
 *    signed/unsigned) decoded by the kernel == independent oracle
 *    decoder (the ORC wire format is the oracle).
 *  - Window boundaries: the same streams fed through windows of 1..N
 *    bytes (exercising NEED_INPUT resume, header staging, partial value
 *    staging and the PATCHED pre-decode phases).
 *  - Same-math: whole-stream window (SVE bulk engaged) == tiny windows
 *    (scalar incremental) == oracle.
 *  - Skip equivalence fuzz: skip k then read == read-all tail, for
 *    random k and random multi-step skips (state equivalence).
 *  - Interleaved next/skip fuzz and tiny-request call splitting.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <random>
#include <utility>
#include <vector>

#include "kernel/common/rlev2/rlev2_batch.h"

/* ---------------------------------------------------------------------------
 * Shared reference helpers.
 * ------------------------------------------------------------------------- */

static uint64_t zigzagEncode(int64_t v) {
    return ((uint64_t)v << 1) ^ ((uint64_t)v >> 63);
}

static int64_t zigzagDecodeRef(uint64_t u) {
    return (int64_t)((u >> 1) ^ (0 - (u & 1)));
}

static uint32_t decodeBitWidthRef(uint32_t n) {
    if (n <= 23) return n + 1;
    if (n == 24) return 26;
    if (n == 25) return 28;
    if (n == 26) return 30;
    if (n == 27) return 32;
    if (n == 28) return 40;
    if (n == 29) return 48;
    if (n == 30) return 56;
    return 64;
}

static uint32_t widthCode(uint32_t fb) {
    if (fb <= 24) return fb - 1;
    if (fb == 26) return 24;
    if (fb == 28) return 25;
    if (fb == 30) return 26;
    if (fb == 32) return 27;
    if (fb == 40) return 28;
    if (fb == 48) return 29;
    if (fb == 56) return 30;
    if (fb == 64) return 31;
    ADD_FAILURE() << "unrepresentable bit width " << fb;
    return 0;
}

static uint32_t closestFixedBits(uint32_t n) {
    if (n == 0) return 1;
    if (n <= 24) return n;
    if (n <= 26) return 26;
    if (n <= 28) return 28;
    if (n <= 30) return 30;
    if (n <= 32) return 32;
    if (n <= 40) return 40;
    if (n <= 48) return 48;
    if (n <= 56) return 56;
    return 64;
}

static uint64_t randBits(std::mt19937* rng, uint32_t bits) {
    uint64_t v = 0;
    uint32_t filled = 0;
    while (filled < bits) {
        v = (v << 32) | (*rng)();
        filled += 32;
    }
    return bits >= 64 ? v : (v & (((uint64_t)1 << bits) - 1));
}

/* ---------------------------------------------------------------------------
 * Test-side RLEv2 stream writer.
 * ------------------------------------------------------------------------- */

class Rlev2Writer {
  public:
    std::vector<uint8_t> buf;
    uint64_t bitpos = 0;

    void byte(uint8_t b) {
        ASSERT_EQ(bitpos % 8, 0u);
        buf.push_back(b);
        bitpos += 8;
    }

    void bits(uint64_t v, uint32_t w) {
        for (uint32_t i = 0; i < w; ++i) {
            if (bitpos % 8 == 0) {
                buf.push_back(0);
            }
            const uint64_t b = (v >> (w - 1 - i)) & 1u;
            buf[bitpos / 8] |= (uint8_t)(b << (7 - (bitpos % 8)));
            ++bitpos;
        }
    }

    void align() {
        while (bitpos % 8) {
            bits(0, 1);
        }
    }

    void varint(uint64_t v) {
        ASSERT_EQ(bitpos % 8, 0u);
        while (v >= 0x80) {
            buf.push_back((uint8_t)(v | 0x80));
            v >>= 7;
            bitpos += 8;
        }
        buf.push_back((uint8_t)v);
        bitpos += 8;
    }

    /* SHORT_REPEAT: count in [3,10], byteSize in [1,8]. */
    void shortRepeat(int64_t value, uint32_t count, uint32_t byteSize, bool isSigned) {
        ASSERT_GE(count, 3u);
        ASSERT_LE(count, 10u);
        ASSERT_GE(byteSize, 1u);
        ASSERT_LE(byteSize, 8u);
        byte((uint8_t)((0u << 6) | (((byteSize - 1) & 0x07u) << 3) | (count - 3)));
        const uint64_t enc = isSigned ? zigzagEncode(value) : (uint64_t)value;
        for (uint32_t i = byteSize; i > 0; --i) {
            byte((uint8_t)((enc >> ((i - 1) * 8)) & 0xff));
        }
    }

    /* DIRECT: len in [1,512]; zigzag-encoded values must fit fb bits. */
    void direct(const std::vector<int64_t>& v, uint32_t fb, bool isSigned) {
        ASSERT_GE(v.size(), 1u);
        ASSERT_LE(v.size(), 512u);
        byte((uint8_t)((1u << 6) | (widthCode(fb) << 1) | (((v.size() - 1) >> 8) & 1u)));
        byte((uint8_t)((v.size() - 1) & 0xff));
        for (int64_t x : v) {
            const uint64_t enc = isSigned ? zigzagEncode(x) : (uint64_t)x;
            bits(enc, fb);
        }
        align();
    }

    /* PATCHED_BASE: raw = value - base must fit fb bits; each patch must
     * fit patchBitSize bits; gaps are inter-patch distances (the first
     * gap is the absolute position of the first patch), pgw in [1,8]
     * with cfb = closestFixed(patchBitSize + pgw) so the gap field has
     * cfb - patchBitSize bits (>= pgw). */
    void patched(
        int64_t base,
        uint32_t byteSize,
        const std::vector<int64_t>& raw,
        uint32_t fb,
        const std::vector<std::pair<uint64_t, uint64_t>>& patches,
        uint32_t patchBitSize,
        uint32_t pgw) {
        ASSERT_GE(raw.size(), 1u);
        ASSERT_LE(raw.size(), 512u);
        ASSERT_GE(patches.size(), 1u);
        ASSERT_LE(patches.size(), 31u);
        ASSERT_GE(pgw, 1u);
        ASSERT_LE(pgw, 8u);
        byte((uint8_t)((2u << 6) | (widthCode(fb) << 1) | (((raw.size() - 1) >> 8) & 1u)));
        byte((uint8_t)((raw.size() - 1) & 0xff));
        const uint32_t cfb = closestFixedBits(patchBitSize + pgw);
        /* pl counts the on-wire entries: each gap of g decomposes into
         * ceil(g / 255) entries ((255, 0) chains + the final one). */
        uint32_t entryCount = 0;
        for (const auto& p : patches) {
            uint64_t gap = p.first;
            while (gap > 255) {
                ++entryCount;
                gap -= 255;
            }
            ++entryCount;
        }
        ASSERT_LE(entryCount, 31u);
        byte((uint8_t)((((byteSize - 1) & 0x07u) << 5) | widthCode(patchBitSize)));
        byte((uint8_t)((((pgw - 1) & 0x07u) << 5) | (entryCount & 0x1fu)));
        const uint64_t signMask = ((uint64_t)1 << (byteSize * 8 - 1));
        uint64_t enc = (uint64_t)base;
        if (base < 0) {
            enc = ((uint64_t)(-base)) | signMask;
        }
        for (uint32_t i = byteSize; i > 0; --i) {
            byte((uint8_t)((enc >> ((i - 1) * 8)) & 0xff));
        }
        for (int64_t r : raw) {
            bits((uint64_t)r, fb);
        }
        align();
        for (const auto& p : patches) {
            uint64_t gap = p.first;
            const uint64_t patch = p.second;
            while (gap > 255) {
                bits((255u << patchBitSize) | 0u, cfb);
                gap -= 255;
            }
            bits((gap << patchBitSize) | patch, cfb);
        }
        align();
    }

    /* DELTA fixed: count values first, first+d, first+2d, ... */
    void deltaFixed(int64_t first, int64_t d, uint32_t count, bool isSigned) {
        ASSERT_GE(count, 1u);
        ASSERT_LE(count, 512u);
        byte((uint8_t)((3u << 6) | (0u << 1) | (((count - 1) >> 8) & 1u)));
        byte((uint8_t)((count - 1) & 0xff));
        varint(isSigned ? zigzagEncode(first) : (uint64_t)first);
        varint(zigzagEncode(d));
    }

    /* DELTA variable: values are first, first+d, then first+d +/- each
     * unsigned delta in order (direction from d's sign). count = 2 +
     * deltas.size(). */
    void deltaVar(
        int64_t first,
        int64_t d,
        const std::vector<uint64_t>& deltas,
        uint32_t fb,
        bool isSigned) {
        const uint32_t count = 2 + (uint32_t)deltas.size();
        ASSERT_LE(count, 512u);
        byte((uint8_t)((3u << 6) | (widthCode(fb) << 1) | (((count - 1) >> 8) & 1u)));
        byte((uint8_t)((count - 1) & 0xff));
        varint(isSigned ? zigzagEncode(first) : (uint64_t)first);
        varint(zigzagEncode(d));
        for (uint64_t x : deltas) {
            bits(x, fb);
        }
        align();
    }
};

/* ---------------------------------------------------------------------------
 * Independent oracle decoder (spec-based, whole buffer, byte-wise).
 * ------------------------------------------------------------------------- */

class Rlev2Oracle {
  public:
    explicit Rlev2Oracle(const std::vector<uint8_t>& s, bool isSigned)
        : s_(&s), isSigned_(isSigned) {}

    std::vector<int64_t> decodeAll() {
        std::vector<int64_t> vals;
        while (bit_ < 8 && byte_ < s_->size()) {
            decodeRun(vals);
        }
        return vals;
    }

  private:
    const std::vector<uint8_t>* s_;
    size_t byte_ = 0;
    uint32_t bit_ = 0; /* bits consumed inside the current byte */
    bool isSigned_;

    uint8_t rdByte() {
        EXPECT_EQ(bit_, 0u);
        EXPECT_LT(byte_, s_->size());
        return (*s_)[byte_++];
    }

    uint64_t rdBits(uint32_t w) {
        uint64_t v = 0;
        for (uint32_t i = 0; i < w; ++i) {
            const uint8_t b = (*s_)[byte_] >> (7 - bit_);
            v = (v << 1) | (b & 1u);
            if (++bit_ == 8) {
                bit_ = 0;
                ++byte_;
            }
        }
        return v;
    }

    uint64_t rdVarint() {
        EXPECT_EQ(bit_, 0u);
        uint64_t v = 0;
        uint32_t shift = 0;
        for (;;) {
            EXPECT_LT(byte_, s_->size());
            const uint8_t b = (*s_)[byte_++];
            v |= (uint64_t)(b & 0x7f) << shift;
            if ((b & 0x80) == 0) break;
            shift += 7;
        }
        return v;
    }

    uint64_t rdBE(uint32_t n) {
        uint64_t v = 0;
        for (uint32_t i = 0; i < n; ++i) {
            v = (v << 8) | rdByte();
        }
        return v;
    }

    void align() {
        while (bit_ != 0) {
            rdBits(1);
        }
    }

    struct PatchState {
        const std::vector<uint64_t>* entries;
        uint32_t pbs;
        uint64_t pmask;
        uint32_t pi = 0;
        uint64_t curGap = 0;
        uint64_t curPatch = 0;
        uint64_t actualGap = 0;

        /* Mirrors the engines' adjustGapAndPatch. */
        void adjust() {
            curGap = (*entries)[pi] >> pbs;
            curPatch = (*entries)[pi] & pmask;
            actualGap = 0;
            while (curGap == 255 && curPatch == 0) {
                actualGap += 255;
                ++pi;
                curGap = (*entries)[pi] >> pbs;
                curPatch = (*entries)[pi] & pmask;
            }
            actualGap += curGap;
        }
    };

    void decodeRun(std::vector<int64_t>& vals) {
        const uint8_t first = rdByte();
        const uint32_t enc = (first >> 6) & 3;
        switch (enc) {
            case 0: { /* SHORT_REPEAT */
                const uint32_t byteSize = ((first >> 3) & 0x07) + 1;
                const uint32_t count = (first & 0x07) + 3;
                const uint64_t raw = rdBE(byteSize);
                const int64_t v =
                    isSigned_ ? zigzagDecodeRef(raw) : (int64_t)raw;
                for (uint32_t i = 0; i < count; ++i) {
                    vals.push_back(v);
                }
                break;
            }
            case 1: { /* DIRECT */
                const uint32_t fb = decodeBitWidthRef((first >> 1) & 0x1f);
                const uint32_t len = (((first & 1) << 8) | rdByte()) + 1;
                for (uint32_t i = 0; i < len; ++i) {
                    const uint64_t raw = rdBits(fb);
                    vals.push_back(
                        isSigned_ ? zigzagDecodeRef(raw) : (int64_t)raw);
                }
                align();
                break;
            }
            case 2: { /* PATCHED_BASE */
                const uint32_t fb = decodeBitWidthRef((first >> 1) & 0x1f);
                const uint32_t len = (((first & 1) << 8) | rdByte()) + 1;
                const uint8_t third = rdByte();
                const uint32_t byteSize = ((third >> 5) & 0x07) + 1;
                const uint32_t pbs = decodeBitWidthRef(third & 0x1f);
                const uint8_t fourth = rdByte();
                const uint32_t pgw = ((fourth >> 5) & 0x07) + 1;
                const uint32_t pl = fourth & 0x1f;
                EXPECT_NE(pl, 0u);
                uint64_t rawBase = rdBE(byteSize);
                int64_t base = (int64_t)rawBase;
                const uint64_t mask = ((uint64_t)1 << (byteSize * 8 - 1));
                if (((uint64_t)base & mask) != 0) {
                    base = (int64_t)((uint64_t)base & ~mask);
                    base = -base;
                }
                std::vector<uint64_t> raw(len);
                for (uint32_t i = 0; i < len; ++i) {
                    raw[i] = rdBits(fb);
                }
                align();
                const uint32_t cfb = closestFixedBits(pbs + pgw);
                std::vector<uint64_t> pe(pl);
                for (uint32_t i = 0; i < pl; ++i) {
                    pe[i] = rdBits(cfb);
                }
                align();

                PatchState ps;
                ps.entries = &pe;
                ps.pbs = pbs;
                ps.pmask = ((uint64_t)1 << pbs) - 1;
                ps.adjust();
                for (uint32_t i = 0; i < len; ++i) {
                    int64_t v;
                    if (i == ps.actualGap && ps.pi < pl) {
                        v = base +
                            ((int64_t)raw[i] | ((int64_t)ps.curPatch << fb));
                        ++ps.pi;
                        if (ps.pi < pl) {
                            ps.adjust();
                            /* next gap is relative to the current position */
                            ps.actualGap += i;
                        }
                    } else {
                        v = base + (int64_t)raw[i];
                    }
                    vals.push_back(v);
                }
                break;
            }
            default: { /* DELTA */
                const uint32_t fbo = (first >> 1) & 0x1f;
                const uint32_t fb = fbo ? decodeBitWidthRef(fbo) : 0;
                const uint32_t len = (((first & 1) << 8) | rdByte()) + 1;
                const uint64_t rawFirst = rdVarint();
                const int64_t firstV = isSigned_ ? zigzagDecodeRef(rawFirst)
                                                 : (int64_t)rawFirst;
                const int64_t d = zigzagDecodeRef(rdVarint());
                int64_t prev = firstV;
                for (uint32_t i = 0; i < len; ++i) {
                    if (i == 0) {
                        vals.push_back(firstV);
                    } else if (i == 1 || fb == 0) {
                        prev = (i == 1) ? (firstV + d) : (prev + d);
                        vals.push_back(prev);
                    } else {
                        const uint64_t delta = rdBits(fb);
                        prev = (d < 0) ? (prev - (int64_t)delta)
                                       : (prev + (int64_t)delta);
                        vals.push_back(prev);
                    }
                }
                align();
                break;
            }
        }
    }
};

/* ---------------------------------------------------------------------------
 * Feeder: the seam-side refill protocol over the kernel, with the
 * NEED_INPUT invariants asserted (window exhausted on every NEED_INPUT;
 * OK means the request was fully served).
 * ------------------------------------------------------------------------- */

class Feeder {
  public:
    Feeder(
        const std::vector<uint8_t>& s,
        size_t cap,
        bool isSigned,
        std::vector<int64_t>& scratch,
        std::vector<int64_t>& patchScratch)
        : stream_(&s), cap_(cap) {
        std::memset(&st_, 0, sizeof(st_));
        st_.is_signed = isSigned ? 1u : 0u;
        scratch.assign(600, 0);
        patchScratch.assign(64, 0);
        st_.unpacked = scratch.data();
        st_.unpacked_patch = patchScratch.data();
        st_.unpacked_capacity = 600;
        st_.buf_start = s.data();
        st_.buf_end = s.data() + std::min(cap, s.size());
    }

    /* Decodes n values; false on protocol violation. */
    bool next(int64_t* out, int32_t n) {
        int32_t total = 0;
        while (total < n) {
            int32_t got = 0;
            const int32_t rc = omni_subop_rlev2_next_batch(
                &st_, out + total, n - total, &got);
            if (rc == OMNI_SUBOP_OK) {
                total += got;
                EXPECT_EQ(total, n); /* OK serves the full request */
                break;
            }
            EXPECT_EQ(rc, OMNI_SUBOP_NEED_INPUT) << "unexpected rc " << rc;
            if (rc != OMNI_SUBOP_NEED_INPUT) {
                return false;
            }
            total += got;
            EXPECT_EQ(st_.buf_start, st_.buf_end)
                << "NEED_INPUT must leave the window exhausted";
            if (st_.buf_start != st_.buf_end) {
                return false;
            }
            if (!refill()) {
                return false;
            }
        }
        return total == n;
    }

    /* Skips n values; false on protocol violation. */
    bool skip(uint64_t n) {
        uint64_t total = 0;
        while (total < n) {
            uint64_t got = 0;
            const int32_t rc =
                omni_subop_rlev2_skip_values(&st_, n - total, &got);
            if (rc == OMNI_SUBOP_OK) {
                total += got;
                EXPECT_EQ(total, n);
                break;
            }
            EXPECT_EQ(rc, OMNI_SUBOP_NEED_INPUT) << "unexpected rc " << rc;
            if (rc != OMNI_SUBOP_NEED_INPUT) {
                return false;
            }
            total += got;
            EXPECT_EQ(st_.buf_start, st_.buf_end)
                << "NEED_INPUT must leave the window exhausted";
            if (st_.buf_start != st_.buf_end) {
                return false;
            }
            if (!refill()) {
                return false;
            }
        }
        return total == n;
    }

    int refills = 0;

  private:
    bool refill() {
        const size_t off = (size_t)(st_.buf_start - stream_->data());
        EXPECT_LT(off, stream_->size())
            << "kernel requested bytes past the end of the stream";
        if (off >= stream_->size()) {
            return false;
        }
        const size_t len = std::min(cap_, stream_->size() - off);
        EXPECT_GT(len, 0u);
        st_.buf_start = stream_->data() + off;
        st_.buf_end = st_.buf_start + len;
        ++refills;
        return true;
    }

    const std::vector<uint8_t>* stream_;
    size_t cap_;
    OmniSubOpRlev2State st_;
};

/* Decodes totalValues values through a cap-sized window into out. */
static bool decodeAll(
    const std::vector<uint8_t>& s,
    bool isSigned,
    size_t cap,
    size_t totalValues,
    std::vector<int64_t>* out) {
    out->clear();
    out->reserve(totalValues);
    std::vector<int64_t> scratch, patchScratch;
    Feeder f(s, cap, isSigned, scratch, patchScratch);
    size_t got = 0;
    while (got < totalValues) {
        const int32_t chunk =
            (int32_t)std::min<size_t>(totalValues - got, 64);
        const size_t base = out->size();
        out->resize(base + chunk);
        if (!f.next(out->data() + base, chunk)) {
            return false;
        }
        got += chunk;
    }
    return true;
}

/* ---------------------------------------------------------------------------
 * ABI / argument tests
 * ------------------------------------------------------------------------- */

TEST(Rlev2BatchAbi, Version) {
    EXPECT_EQ(omni_subop_abi_version(), 2u);
    EXPECT_STREQ(omni_subop_version_string(), "0.1.0");
}

TEST(Rlev2BatchAbi, ArgumentValidation) {
    OmniSubOpRlev2State st;
    std::memset(&st, 0, sizeof(st));
    int32_t outNum = -1;
    uint64_t outSkipped = 1;

    EXPECT_EQ(
        omni_subop_rlev2_next_batch(nullptr, nullptr, 0, &outNum),
        OMNI_SUBOP_ERR_INVALID_ARG);
    EXPECT_EQ(
        omni_subop_rlev2_next_batch(&st, nullptr, 0, nullptr),
        OMNI_SUBOP_ERR_INVALID_ARG);
    EXPECT_EQ(
        omni_subop_rlev2_next_batch(&st, nullptr, -1, &outNum),
        OMNI_SUBOP_ERR_INVALID_ARG);
    uint8_t one = 0;
    st.buf_start = &one;
    st.buf_end = &one;
    EXPECT_EQ(
        omni_subop_rlev2_next_batch(&st, nullptr, 1, &outNum),
        OMNI_SUBOP_ERR_INVALID_ARG);
    EXPECT_EQ(
        omni_subop_rlev2_next_batch(&st, nullptr, 0, &outNum), OMNI_SUBOP_OK);
    EXPECT_EQ(outNum, 0);

    EXPECT_EQ(
        omni_subop_rlev2_skip_values(nullptr, 0, &outSkipped),
        OMNI_SUBOP_ERR_INVALID_ARG);
    EXPECT_EQ(
        omni_subop_rlev2_skip_values(&st, 1, nullptr),
        OMNI_SUBOP_ERR_INVALID_ARG);
    EXPECT_EQ(
        omni_subop_rlev2_skip_values(&st, 0, &outSkipped), OMNI_SUBOP_OK);
    EXPECT_EQ(outSkipped, 0u);

    st.buf_start = nullptr;
    EXPECT_EQ(
        omni_subop_rlev2_skip_values(&st, 1, &outSkipped),
        OMNI_SUBOP_ERR_INVALID_ARG);
}

/* ---------------------------------------------------------------------------
 * Golden tests per encoding (whole window + every small window).
 * ------------------------------------------------------------------------- */

static void expectValuesEq(
    const std::vector<int64_t>& got,
    const std::vector<int64_t>& want,
    const char* ctx) {
    ASSERT_EQ(got.size(), want.size()) << ctx;
    for (size_t i = 0; i < want.size(); ++i) {
        ASSERT_EQ(got[i], want[i]) << ctx << " index " << i;
    }
}

static void runAllWindows(
    const std::vector<uint8_t>& stream,
    bool isSigned,
    size_t totalValues,
    const std::vector<int64_t>& expected,
    const char* ctx) {
    const size_t sizes[] = {
        stream.size(), 64, 16, 13, 8, 7, 5, 3, 2, 1};
    for (size_t cap : sizes) {
        if (cap == 0) {
            continue;
        }
        std::vector<int64_t> got;
        ASSERT_TRUE(decodeAll(stream, isSigned, cap, totalValues, &got))
            << ctx << " cap=" << cap;
        expectValuesEq(got, expected, ctx);
    }
}

TEST(Rlev2Golden, ShortRepeat) {
    for (int isSigned = 0; isSigned <= 1; ++isSigned) {
        const uint32_t byteSizes[] = {1, 2, 4, 8};
        const uint32_t counts[] = {3, 7, 10};
        for (uint32_t bs : byteSizes) {
            for (uint32_t count : counts) {
                Rlev2Writer w;
                const int64_t limit = ((int64_t)1 << (bs * 8 - 1)) - 1;
                const int64_t v = isSigned ? (limit / 3) : (limit / 2);
                w.shortRepeat(v, count, bs, isSigned != 0);
                Rlev2Oracle o(w.buf, isSigned != 0);
                const auto expected = o.decodeAll();
                ASSERT_EQ(expected.size(), (size_t)count);
                runAllWindows(w.buf, isSigned != 0, count, expected, "shortRepeat");
            }
        }
    }
}

TEST(Rlev2Golden, Direct) {
    for (int isSigned = 0; isSigned <= 1; ++isSigned) {
        const uint32_t fbs[] = {1, 4, 8, 10, 24, 26, 32, 64};
        const uint32_t lens[] = {1, 2, 7, 8, 9, 100, 512};
        for (uint32_t fb : fbs) {
            for (uint32_t len : lens) {
                Rlev2Writer w;
                std::mt19937 rng(fb * 1000 + len);
                std::vector<int64_t> v;
                for (uint32_t i = 0; i < len; ++i) {
                    const uint64_t raw = randBits(&rng, fb);
                    v.push_back(
                        isSigned ? zigzagDecodeRef(raw) : (int64_t)raw);
                }
                w.direct(v, fb, isSigned != 0);
                Rlev2Oracle o(w.buf, isSigned != 0);
                const auto expected = o.decodeAll();
                ASSERT_EQ(expected.size(), (size_t)len);
                runAllWindows(w.buf, isSigned != 0, len, expected, "direct");
            }
        }
    }
}

TEST(Rlev2Golden, PatchedBase) {
    for (int isSigned = 0; isSigned <= 1; ++isSigned) {
        /* Small fb payload with a couple of patches. pgw = 8 so the gap
         * field is at least 8 bits. */
        Rlev2Writer w;
        const int64_t base = 1000;
        const uint32_t fb = 6;
        const uint32_t pbs = 3;
        const uint32_t pgw = 8;
        std::vector<int64_t> raw = {5, 2, 9, 60, 1, 30, 7, 8};
        /* patches at raw positions 2 and 5 (relative gaps 2 and 3) */
        std::vector<std::pair<uint64_t, uint64_t>> patches = {
            {2, 1}, {3, 5}};
        w.patched(base, 2, raw, fb, patches, pbs, pgw);
        Rlev2Oracle o(w.buf, isSigned != 0);
        const auto expected = o.decodeAll();
        ASSERT_EQ(expected.size(), raw.size());
        ASSERT_EQ(expected[2], base + (raw[2] | ((int64_t)1 << fb)));
        ASSERT_EQ(expected[5], base + (raw[5] | ((int64_t)5 << fb)));
        runAllWindows(w.buf, isSigned != 0, raw.size(), expected, "patched");

        /* chained gap variant: gap 299 -> chain (255, 0) + 44 */
        Rlev2Writer w2;
        std::vector<int64_t> raw2(300, 3);
        std::vector<std::pair<uint64_t, uint64_t>> patches2 = {{299, 7}};
        w2.patched(base, 2, raw2, fb, patches2, pbs, pgw);
        Rlev2Oracle o2(w2.buf, isSigned != 0);
        const auto expected2 = o2.decodeAll();
        ASSERT_EQ(expected2.size(), raw2.size());
        ASSERT_EQ(expected2[0], base + 3); /* first value unpatched */
        ASSERT_EQ(expected2[299], base + (raw2[299] | ((int64_t)7 << fb)));
        runAllWindows(w2.buf, isSigned != 0, raw2.size(), expected2, "patchedChain");
    }
}

TEST(Rlev2Golden, DeltaFixed) {
    for (int isSigned = 0; isSigned <= 1; ++isSigned) {
        const int64_t ds[] = {5, -7, 0, 1000000007};
        for (int64_t d : ds) {
            Rlev2Writer w;
            const int64_t first = isSigned ? -12345 : 42;
            w.deltaFixed(first, d, 200, isSigned != 0);
            Rlev2Oracle o(w.buf, isSigned != 0);
            const auto expected = o.decodeAll();
            ASSERT_EQ(expected.size(), 200u);
            runAllWindows(w.buf, isSigned != 0, 200, expected, "deltaFixed");
        }
    }
}

TEST(Rlev2Golden, DeltaVar) {
    for (int isSigned = 0; isSigned <= 1; ++isSigned) {
        const uint32_t fbs[] = {4, 10, 32};
        for (uint32_t fb : fbs) {
            for (int dir = 0; dir <= 1; ++dir) {
                Rlev2Writer w;
                const int64_t d = dir ? -3 : 3;
                std::vector<uint64_t> deltas;
                std::mt19937 rng(fb + dir * 77);
                for (int i = 0; i < 150; ++i) {
                    deltas.push_back(randBits(&rng, fb));
                }
                const int64_t first = isSigned ? -500 : 500;
                w.deltaVar(first, d, deltas, fb, isSigned != 0);
                Rlev2Oracle o(w.buf, isSigned != 0);
                const auto expected = o.decodeAll();
                ASSERT_EQ(expected.size(), deltas.size() + 2);
                runAllWindows(
                    w.buf, isSigned != 0, deltas.size() + 2, expected,
                    "deltaVar");
            }
        }
    }
}

/* ---------------------------------------------------------------------------
 * Fuzz: mixed streams, skip equivalence, interleave, call splitting.
 * ------------------------------------------------------------------------- */

static void buildRandomStream(
    Rlev2Writer* w,
    std::mt19937* rng,
    bool isSigned,
    uint32_t runCount,
    std::vector<uint64_t>* runSizes) {
    for (uint32_t r = 0; r < runCount; ++r) {
        const uint32_t enc = (*rng)() % 4;
        switch (enc) {
            case 0: {
                const uint32_t count = 3 + (*rng)() % 8;
                const uint32_t bs = 1 + (*rng)() % 8;
                const int64_t limit = ((int64_t)1 << (bs * 8 - 1)) - 1;
                const int64_t v = (int64_t)((*rng)() % (uint64_t)limit);
                w->shortRepeat(v, count, bs, isSigned);
                runSizes->push_back(count);
                break;
            }
            case 1: {
                const uint32_t fbs[] = {1, 3, 8, 11, 24, 26, 32};
                const uint32_t fb = fbs[(*rng)() % 7];
                const uint32_t len = 1 + (*rng)() % 200;
                std::vector<int64_t> v;
                for (uint32_t i = 0; i < len; ++i) {
                    const uint64_t raw = randBits(rng, fb);
                    v.push_back(
                        isSigned ? zigzagDecodeRef(raw) : (int64_t)raw);
                }
                w->direct(v, fb, isSigned);
                runSizes->push_back(len);
                break;
            }
            case 2: {
                const uint32_t fb = 4 + (*rng)() % 4;
                const uint32_t pbs = 2 + (*rng)() % 3;
                const uint32_t len = 5 + (*rng)() % 120;
                std::vector<int64_t> raw;
                for (uint32_t i = 0; i < len; ++i) {
                    raw.push_back((int64_t)randBits(rng, fb));
                }
                /* 1..3 patches at increasing positions; gaps are
                 * relative (first = absolute position). */
                std::vector<std::pair<uint64_t, uint64_t>> patches;
                uint64_t prev = 0;
                uint64_t pos = (*rng)() % (len / 2 + 1);
                const uint32_t np = 1 + (*rng)() % 3;
                for (uint32_t i = 0; i < np && pos < len; ++i) {
                    const uint64_t patchMax = ((uint64_t)1 << pbs) - 1;
                    patches.push_back(
                        {pos - prev,
                         1 + (*rng)() % (patchMax - 1)});
                    prev = pos;
                    pos += 1 + (*rng)() % (len - pos > 1 ? len - pos : 1);
                }
                const int64_t base = (int64_t)((*rng)() % 10000);
                w->patched(base, 2, raw, fb, patches, pbs, 8);
                runSizes->push_back(len);
                break;
            }
            default: {
                if ((*rng)() % 2 == 0) {
                    const int64_t ds[] = {1, -1, 999};
                    const int64_t d = ds[(*rng)() % 3];
                    const uint32_t count = 1 + (*rng)() % 100;
                    w->deltaFixed(
                        (int64_t)((*rng)() % 1000), d, count, isSigned);
                    runSizes->push_back(count);
                } else {
                    const uint32_t fb = 3 + (*rng)() % 20;
                    const uint32_t nd = (*rng)() % 100;
                    std::vector<uint64_t> deltas;
                    for (uint32_t i = 0; i < nd; ++i) {
                        deltas.push_back(randBits(rng, fb));
                    }
                    const int64_t d = ((*rng)() % 2) ? -2 : 2;
                    w->deltaVar(
                        (int64_t)((*rng)() % 1000), d, deltas, fb, isSigned);
                    runSizes->push_back(nd + 2);
                }
                break;
            }
        }
    }
}

TEST(Rlev2Fuzz, MixedStreamsAllWindowsSizes) {
    for (int isSigned = 0; isSigned <= 1; ++isSigned) {
        for (uint32_t seed = 1; seed <= 6; ++seed) {
            std::mt19937 rng(seed * 31 + isSigned);
            Rlev2Writer w;
            std::vector<uint64_t> runSizes;
            buildRandomStream(&w, &rng, isSigned != 0, 4 + rng() % 5, &runSizes);
            Rlev2Oracle o(w.buf, isSigned != 0);
            const auto expected = o.decodeAll();
            const size_t sizes[] = {1, 2, 3, 5, 8, 13, 64, 4096, w.buf.size()};
            for (size_t cap : sizes) {
                if (cap == 0) {
                    continue;
                }
                std::vector<int64_t> got;
                ASSERT_TRUE(
                    decodeAll(w.buf, isSigned != 0, cap, expected.size(), &got))
                    << "seed=" << seed << " cap=" << cap;
                expectValuesEq(got, expected, "fuzzMixed");
            }
        }
    }
}

TEST(Rlev2Fuzz, SkipEquivalence) {
    for (int isSigned = 0; isSigned <= 1; ++isSigned) {
        for (uint32_t seed = 1; seed <= 6; ++seed) {
            std::mt19937 rng(seed * 97 + isSigned);
            Rlev2Writer w;
            std::vector<uint64_t> runSizes;
            buildRandomStream(&w, &rng, isSigned != 0, 5, &runSizes);
            Rlev2Oracle o(w.buf, isSigned != 0);
            const auto expected = o.decodeAll();
            const size_t total = expected.size();
            ASSERT_GE(total, 10u);

            const size_t sizes[] = {1, 3, 7, 64, 4096, w.buf.size()};
            for (size_t cap : sizes) {
                if (cap == 0) {
                    continue;
                }
                /* one-shot skip of k, then read the tail */
                for (uint32_t rep = 0; rep < 3; ++rep) {
                    const size_t k = rng() % total;
                    std::vector<int64_t> scratch, patchScratch;
                    Feeder f(w.buf, cap, isSigned != 0, scratch, patchScratch);
                    ASSERT_TRUE(f.skip(k))
                        << "seed=" << seed << " cap=" << cap << " k=" << k;
                    std::vector<int64_t> tail;
                    if (total - k > 0) {
                        tail.resize(total - k);
                        ASSERT_TRUE(f.next(tail.data(), (int32_t)(total - k)))
                            << "seed=" << seed << " cap=" << cap << " k=" << k;
                    }
                    expectValuesEq(
                        tail,
                        std::vector<int64_t>(expected.begin() + k, expected.end()),
                        "skipTail");
                }

                /* multi-step skips consuming the whole stream */
                std::vector<int64_t> scratch, patchScratch;
                Feeder f(w.buf, cap, isSigned != 0, scratch, patchScratch);
                size_t pos = 0;
                while (pos < total) {
                    const size_t k =
                        1 + rng() % std::min<size_t>(total - pos, 37);
                    ASSERT_TRUE(f.skip(k))
                        << "seed=" << seed << " cap=" << cap << " pos=" << pos;
                    pos += k;
                }
            }
        }
    }
}

TEST(Rlev2Fuzz, InterleavedNextSkip) {
    for (int isSigned = 0; isSigned <= 1; ++isSigned) {
        for (uint32_t seed = 1; seed <= 6; ++seed) {
            std::mt19937 rng(seed * 211 + isSigned);
            Rlev2Writer w;
            std::vector<uint64_t> runSizes;
            buildRandomStream(&w, &rng, isSigned != 0, 5, &runSizes);
            Rlev2Oracle o(w.buf, isSigned != 0);
            const auto expected = o.decodeAll();
            const size_t total = expected.size();

            const size_t sizes[] = {1, 5, 64, 4096, w.buf.size()};
            for (size_t cap : sizes) {
                if (cap == 0) {
                    continue;
                }
                std::vector<int64_t> scratch, patchScratch;
                Feeder f(w.buf, cap, isSigned != 0, scratch, patchScratch);
                std::vector<int64_t> got;
                std::vector<int64_t> want;
                size_t pos = 0;
                while (pos < total) {
                    const uint32_t op = rng() % 2;
                    const size_t k =
                        1 + rng() % std::min<size_t>(total - pos, 23);
                    if (op == 0) {
                        const size_t base = got.size();
                        got.resize(base + k);
                        ASSERT_TRUE(f.next(got.data() + base, (int32_t)k))
                            << "seed=" << seed << " cap=" << cap;
                        want.insert(
                            want.end(), expected.begin() + pos,
                            expected.begin() + pos + k);
                    } else {
                        ASSERT_TRUE(f.skip(k))
                            << "seed=" << seed << " cap=" << cap;
                    }
                    pos += k;
                }
                expectValuesEq(got, want, "interleave");
            }
        }
    }
}

TEST(Rlev2Fuzz, SmallRequests) {
    /* Tiny next_batch requests exercise partial returns and the
     * OK == full-request contract one value at a time. */
    for (int isSigned = 0; isSigned <= 1; ++isSigned) {
        for (uint32_t seed = 1; seed <= 4; ++seed) {
            std::mt19937 rng(seed * 13 + isSigned);
            Rlev2Writer w;
            std::vector<uint64_t> runSizes;
            buildRandomStream(&w, &rng, isSigned != 0, 4, &runSizes);
            Rlev2Oracle o(w.buf, isSigned != 0);
            const auto expected = o.decodeAll();

            std::vector<int64_t> scratch, patchScratch;
            Feeder f(w.buf, 9, isSigned != 0, scratch, patchScratch);
            std::vector<int64_t> got;
            size_t pos = 0;
            while (pos < expected.size()) {
                const int32_t k = 1 + (int32_t)(rng() % 3);
                const int32_t n =
                    (int32_t)std::min<size_t>(k, expected.size() - pos);
                const size_t base = got.size();
                got.resize(base + n);
                ASSERT_TRUE(f.next(got.data() + base, n));
                pos += n;
            }
            expectValuesEq(got, expected, "smallRequests");
        }
    }
}
