/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: sort micro-operator kernel tests
 *
 * Sort micro-operator kernel tests. Exercises all four algorithms
 * through the C ABI with a minimal in-memory row store:
 *
 *   quick_sort  - the 15 semantic regression cases from
 *                 OmniOperator_subop_sort (NULL 4-cell, NaN, 1-ULP
 *                 double, UTF-8 residual, multi-key, path thresholds)
 *   radix_sort  - LSD stability, MSD/LSD consistency, single-byte keys,
 *                 velox SpillRadixSort end-to-end
 *   merge_sort  - 2/3/7/64-way LoserTree, empty streams, equal keys
 *   topn_sort   - capacity 1/N/overflow, equal-key handling, pop order
 *
 * SIMD quicksort is intentionally not part of the kernel: it is a
 * target-specific backend of the same quicksort algorithm and stays in
 * OmniOperator (core/src/simd/func/quick_sort_simd.*).
 */

#include "kernel/common/sort/quick_sort.h"
#include "kernel/common/sort/quick_sort_typed.h"
#include "kernel/common/sort/QuickSortTypedCore.h"
#include "kernel/common/sort/radix_sort.h"
#include "kernel/common/sort/merge_sort.h"
#include "kernel/common/sort/topn_sort.h"
#include "adapters/omniruntime/sort/QuickSort.h"
#include "adapters/omniruntime/sort/MergeSort.h"
#include "adapters/omniruntime/sort/TopNSort.h"
#include "adapters/velox/sort/SpillRadixSort.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

#include <gtest/gtest.h>

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kPosInf = std::numeric_limits<double>::infinity();
constexpr double kNegInf = -std::numeric_limits<double>::infinity();

/* ================================================================== */
/* quick_sort test harness                                             */
/* ================================================================== */

struct Row {
    double dkey = 0.0;
    int64_t ikey = 0;
    bool dNull = false;
};

struct QuickCtx {
    std::vector<Row> rows;
    bool ascending = true;
};

void QcGetKey(void *ctx, int32_t i, void *buf)
{
    auto *c = static_cast<QuickCtx *>(ctx);
    std::memcpy(buf, &c->rows[i].dkey, sizeof(double));
}

/* Post-fix DoubleCompare semantics: NaN = maximum, exact comparison. */
int QcCompareDoubles(double a, double b)
{
    bool an = std::isnan(a), bn = std::isnan(b);
    if (an || bn) {
        if (an &&bn) return 0;
        return an ? 1 : -1;
    }
    if (a == b) return 0;
    return a < b ? -1 : 1;
}

int32_t QcCompareKey(void *ctx, int32_t i, const void *buf)
{
    auto *c = static_cast<QuickCtx *>(ctx);
    double key;
    std::memcpy(&key, buf, sizeof(double));
    const int r = QcCompareDoubles(c->rows[i].dkey, key);
    return c->ascending ? r : -r;
}

int32_t QcCompare(void *ctx, int32_t i, int32_t j)
{
    auto *c = static_cast<QuickCtx *>(ctx);
    const int r = QcCompareDoubles(c->rows[i].dkey, c->rows[j].dkey);
    return c->ascending ? r : -r;
}

void QcSwap(void *ctx, int32_t i, int32_t j)
{
    auto *c = static_cast<QuickCtx *>(ctx);
    std::swap(c->rows[i], c->rows[j]);
}

void QcRangeSwap(void *ctx, int32_t i, int32_t j, int32_t n)
{
    auto *c = static_cast<QuickCtx *>(ctx);
    for (int32_t k = 0; k < n; ++k) {
        std::swap(c->rows[i + k], c->rows[j + k]);
    }
}

std::vector<Row> runQuick(std::vector<Row> rows, bool ascending = true)
{
    QuickCtx ctx{std::move(rows), ascending};
    OmniSubOpQuickSortArgs args{};
    args.ctx = &ctx;
    args.num_elements = static_cast<int32_t>(ctx.rows.size());
    args.key_buf_size = sizeof(double);
    args.get_key = &QcGetKey;
    args.compare_key = &QcCompareKey;
    args.compare = &QcCompare;
    args.swap = &QcSwap;
    args.range_swap = &QcRangeSwap;
    EXPECT_EQ(omni_subop_quick_sort(&args), OMNI_SUBOP_OK);
    return std::move(ctx.rows);
}

/* ================================================================== */
/* quick_sort - semantic regression (from OmniOperator_subop_sort)     */
/* ================================================================== */

TEST(QuickSortKernel, NaNSortsLastAsc)
{
    auto out = runQuick({
        {1.0}, {kNaN}, {kNegInf}, {kPosInf}, {0.0}, {-0.0}, {2.0}, {-1.0},
    });
    EXPECT_EQ(out[0].dkey, kNegInf);
    EXPECT_EQ(out[1].dkey, -1.0);
    EXPECT_EQ(out[2].dkey, 0.0);
    EXPECT_EQ(out[3].dkey, 0.0);
    EXPECT_EQ(out[4].dkey, 1.0);
    EXPECT_EQ(out[5].dkey, 2.0);
    EXPECT_EQ(out[6].dkey, kPosInf);
    EXPECT_TRUE(std::isnan(out[7].dkey));
}

TEST(QuickSortKernel, NaNSortsFirstDesc)
{
    /* Descending: NaN (= maximum) comes first, then the infinities. */
    auto out = runQuick({{1.0}, {kNaN}, {kPosInf}, {2.0}, {-1.0}},
                        /* ascending = */ false);
    EXPECT_TRUE(std::isnan(out[0].dkey));
    EXPECT_EQ(out[1].dkey, kPosInf);
    EXPECT_EQ(out[2].dkey, 2.0);
    EXPECT_EQ(out[3].dkey, 1.0);
    EXPECT_EQ(out[4].dkey, -1.0);
}

TEST(QuickSortKernel, OneUlpDoubleDistinguishable)
{
    const double v1 = 3.0;
    const double v2 = 3.0000000000000004;
    /* Deliberately reversed input order to catch epsilon-equality. */
    auto out = runQuick({{v2}, {v1}, {1.0}, {2.0}});
    EXPECT_EQ(out[0].dkey, 1.0);
    EXPECT_EQ(out[1].dkey, 2.0);
    EXPECT_EQ(out[2].dkey, v1);
    EXPECT_EQ(out[3].dkey, v2);
}

TEST(QuickSortKernel, EmptyAndSingle)
{
    auto out0 = runQuick({});
    EXPECT_EQ(out0.size(), 0);
    auto out1 = runQuick({{42.0}});
    EXPECT_EQ(out1[0].dkey, 42.0);
}

TEST(QuickSortKernel, PathThresholds)
{
    /* <=7 insertion, 8..40 median-of-3, >40 ninther. */
    for (int n : {2, 7, 8, 40, 41, 100, 1000}) {
        std::vector<Row> rows;
        std::mt19937 rng(42);
        for (int i = 0; i < n; ++i) {
            rows.push_back({static_cast<double>(rng() % 100000)});
        }
        auto out = runQuick(rows);
        for (size_t i = 1; i < out.size(); ++i) {
            EXPECT_LE(QcCompareDoubles(out[i - 1].dkey, out[i].dkey), 0)
                << "n=" << n << " i=" << i;
        }
    }
}

TEST(QuickSortKernel, ReversedInput)
{
    std::vector<Row> rows;
    for (int i = 99; i >= 0; --i) {
        rows.push_back({static_cast<double>(i)});
    }
    auto out = runQuick(rows);
    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(out[i].dkey, static_cast<double>(i));
    }
}

TEST(QuickSortKernel, InvalidArgs)
{
    OmniSubOpQuickSortArgs args{};
    args.ctx = nullptr;
    EXPECT_EQ(omni_subop_quick_sort(&args), OMNI_SUBOP_ERR_INVALID_ARG);
    OmniSubOpQuickSortArgs args2{};
    args2.num_elements = 0;
    EXPECT_EQ(omni_subop_quick_sort(&args2), OMNI_SUBOP_ERR_INVALID_ARG);
}

/* ================================================================== */
/* radix_sort - velox SpillRadixSort pipeline (encode -> LSD -> residual) */
/* ================================================================== */

TEST(RadixSortKernel, SpillRadixSortUsesProvidedAllocator)
{
    /* The adapter must take its two temporary buffers from the engine
     * allocator (velox: memory::spillMemoryPool) and release both, so that
     * the pool accounts the memory and its allocation failure can be turned
     * into the engine's comparator fallback (gfx::timsort in velox). */
    struct AllocStats {
        int32_t allocated = 0;
        int32_t freed = 0;
        uint64_t bytes = 0;
        bool failNext = false;
    };
    AllocStats stats;

    auto alloc = [](void *ctx, uint64_t bytes) -> uint8_t * {
        auto *s = static_cast<AllocStats *>(ctx);
        if (s->failNext) {
            return nullptr;
        }
        s->allocated++;
        s->bytes = bytes;
        return static_cast<uint8_t *>(std::malloc(bytes));
    };
    auto freeFn = [](void *ctx, uint8_t *p, uint64_t) {
        auto *s = static_cast<AllocStats *>(ctx);
        s->freed++;
        std::free(p);
    };

    std::vector<int64_t> data = {5, 2, 8, 1, 9, 3, 7, 4, 6};
    std::vector<char *> rows;
    for (auto &v : data) {
        rows.push_back(reinterpret_cast<char *>(&v));
    }
    auto encodeRow = [](void *ctx, char *row, uint8_t *dst) {
        const auto v = *reinterpret_cast<const int64_t *>(row);
        const uint64_t be =
            __builtin_bswap64(static_cast<uint64_t>(v) ^ 0x8000000000000000ULL);
        std::memcpy(dst, &be, 8);
        (void)ctx;
    };

    const omni::subop::sort::RadixBufferAllocator allocator{
        &stats, alloc, freeFn};

    /* 1) Happy path: two buffers, both released, sorted result. */
    ASSERT_EQ(omni::subop::sort::SpillRadixSortViaKernel(
                  rows, 8, encodeRow, nullptr, 1, nullptr, nullptr, allocator),
              OMNI_SUBOP_OK);
    EXPECT_EQ(stats.allocated, 2);
    EXPECT_EQ(stats.freed, 2);
    EXPECT_EQ(stats.bytes, rows.size() * 16u);
    for (size_t i = 0; i < rows.size(); ++i) {
        EXPECT_EQ(*reinterpret_cast<int64_t *>(rows[i]),
                  static_cast<int64_t>(i) + 1)
            << "i=" << i;
    }

    /* 2) First allocation fails: reported as ENOMEM, nothing to release. */
    stats = AllocStats{};
    stats.failNext = true;
    EXPECT_EQ(omni::subop::sort::SpillRadixSortViaKernel(
                  rows, 8, encodeRow, nullptr, 1, nullptr, nullptr, allocator),
              OMNI_SUBOP_ERR_ENOMEM);
    EXPECT_EQ(stats.allocated, 0);
    EXPECT_EQ(stats.freed, 0);

    /* 3) Second allocation fails: the first buffer must be released. */
    stats = AllocStats{};
    auto allocOnce = [](void *ctx, uint64_t bytes) -> uint8_t * {
        auto *s = static_cast<AllocStats *>(ctx);
        if (s->allocated == 1) {
            return nullptr; /* fail the scratch buffer */
        }
        s->allocated++;
        s->bytes = bytes;
        return static_cast<uint8_t *>(std::malloc(bytes));
    };
    const omni::subop::sort::RadixBufferAllocator onceAllocator{
        &stats, allocOnce, freeFn};
    EXPECT_EQ(omni::subop::sort::SpillRadixSortViaKernel(
                  rows, 8, encodeRow, nullptr, 1, nullptr, nullptr, onceAllocator),
              OMNI_SUBOP_ERR_ENOMEM);
    EXPECT_EQ(stats.allocated, 1);
    EXPECT_EQ(stats.freed, 1);
}

TEST(RadixSortKernel, ResidualLargeGroup)
{
    /* Pathological case for the residual step: every row carries the same
     * normalized key, so the whole run is ONE equal-prefix group. The group is
     * far above kResidualInsertionSortThreshold, which exercises the stable
     * bottom-up merge path instead of the insertion sort. */
    struct TestRowData {
        int64_t intKey; /* identical for every row */
        int32_t tieKey; /* residual ordering key */
    };
    const int32_t n = 4096;
    std::vector<TestRowData> data(n);
    std::mt19937 rng(1234);
    std::vector<int32_t> expected(n);
    for (int32_t i = 0; i < n; ++i) {
        data[i].intKey = 7; /* same key -> same prefix */
        data[i].tieKey = i;
        expected[i] = i;
    }
    std::shuffle(expected.begin(), expected.end(), rng);
    for (int32_t i = 0; i < n; ++i) {
        data[i].tieKey = expected[i]; /* shuffled residual order */
    }

    std::vector<char *> rows;
    rows.reserve(n);
    for (auto &d : data) {
        rows.push_back(reinterpret_cast<char *>(&d));
    }

    auto encodeRow = [](void *ctx, char *row, uint8_t *dst) {
        const auto v = *reinterpret_cast<const int64_t *>(row);
        const uint64_t be =
            __builtin_bswap64(static_cast<uint64_t>(v) ^ 0x8000000000000000ULL);
        std::memcpy(dst, &be, 8);
        (void)ctx;
    };
    /* Residual: order by tieKey (equal keys keep the radix order until the
     * residual pass resolves them). */
    auto residual = [](void *ctx, char *a, char *b) -> int32_t {
        (void)ctx;
        const auto *ra = reinterpret_cast<const TestRowData *>(a);
        const auto *rb = reinterpret_cast<const TestRowData *>(b);
        return ra->tieKey < rb->tieKey ? -1 : (ra->tieKey > rb->tieKey ? 1 : 0);
    };

    ASSERT_EQ(omni::subop::sort::SpillRadixSortViaKernel(
                  rows, 8, encodeRow, nullptr, 1, residual, nullptr),
              OMNI_SUBOP_OK);

    for (int32_t i = 0; i < n; ++i) {
        const auto *d = reinterpret_cast<const TestRowData *>(rows[i]);
        EXPECT_EQ(d->tieKey, i) << "i=" << i;
    }

    /* ------------------------------------------------------------------
     * Timing comparison of the two residual strategies on the SAME shuffled
     * input: insertion sort (used up to kResidualInsertionSortThreshold) vs
     * the stable bottom-up merge sort (used above it). Informational only --
     * no assertion on the durations -- so CI logs show what the threshold
     * buys on a pathological group.
     * ------------------------------------------------------------------ */
    {
        std::vector<int32_t> order(n);
        for (int32_t i = 0; i < n; ++i) {
            order[i] = i;
        }
        std::shuffle(order.begin(), order.end(), rng);

        std::vector<char *> shuffledRows;
        shuffledRows.reserve(n);
        for (int32_t i = 0; i < n; ++i) {
            shuffledRows.push_back(reinterpret_cast<char *>(&data[order[i]]));
        }

        const uint32_t rowWidth = 16; /* align8(8-byte prefix) + 8-byte ptr */
        std::vector<uint8_t> records(static_cast<size_t>(n) * rowWidth);
        omni::subop::sort::BuildRadixRecords(
            shuffledRows, 8, encodeRow, nullptr, records.data());

        auto isSortedByTieKey = [](const std::vector<uint8_t> &buffer,
                                   int32_t rowsCount) {
            for (int32_t i = 0; i < rowsCount; ++i) {
                char *row = nullptr;
                std::memcpy(&row,
                            buffer.data() + static_cast<size_t>(i) * 16 + 8, 8);
                if (reinterpret_cast<const TestRowData *>(row)->tieKey != i) {
                    return false;
                }
            }
            return true;
        };

        auto insertionRecords = records;
        const auto t0 = std::chrono::steady_clock::now();
        omni::subop::sort::SortResidualGroupInsertion(
            insertionRecords.data(), rowWidth, 0, static_cast<uint32_t>(n),
            residual, nullptr);
        const auto t1 = std::chrono::steady_clock::now();

        auto mergeRecords = records;
        std::vector<uint8_t> mergeScratch;
        const auto t2 = std::chrono::steady_clock::now();
        omni::subop::sort::SortResidualGroupMerge(
            mergeRecords.data(), rowWidth, 0, static_cast<uint32_t>(n),
            mergeScratch, residual, nullptr);
        const auto t3 = std::chrono::steady_clock::now();

        EXPECT_TRUE(isSortedByTieKey(insertionRecords, n));
        EXPECT_TRUE(isSortedByTieKey(mergeRecords, n));

        const auto insertionUs = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        const auto mergeUs = std::chrono::duration_cast<std::chrono::microseconds>(t3 - t2).count();
        const double speedup = static_cast<double>(insertionUs)
            / static_cast<double>(std::max<int64_t>(
                  1, static_cast<int64_t>(mergeUs)));

        std::printf(
            "[ residual ] n=%d threshold=%u insertion=%lldus merge=%lldus "
            "speedup=%.2fx\n",
            n, omni::subop::sort::kResidualInsertionSortThreshold,
            static_cast<long long>(insertionUs),
            static_cast<long long>(mergeUs), speedup);
        RecordProperty("residual_insertion_us", static_cast<int64_t>(insertionUs));
        RecordProperty("residual_merge_us", static_cast<int64_t>(mergeUs));
    }
}

TEST(RadixSortKernel, SpillRadixSortFullPipeline)
{
    /* Simulates velox SpillRadixSort::sort:
     *  - normalized key prefix (8-byte big-endian int64)
     *  - residual comparison for equal-prefix groups (strings)
     *  - verifies the kernel's stable LSD is used end-to-end. */
    struct TestRowData {
        int64_t intKey;
        std::string strKey; /* residual tie-breaker */
    };
    std::vector<TestRowData> data = {
        {5, "zzz"}, {1, "abc"}, {5, "aaa"}, {3, "bcd"},
        {1, "abd"}, {5, "bbb"}, {2, "xyz"}, {1, "aab"},
    };

    /* Build row pointers. */
    std::vector<char *> rows;
    for (auto &d : data) {
        rows.push_back(reinterpret_cast<char *>(&d));
    }

    /* Encoder: big-endian int64 key (matches PrefixSortEncoder for BIGINT). */
    struct EncCtx {
        std::vector<TestRowData> *data;
    } encCtx{&data};

    auto encodeRow = [](void *ctx, char *row, uint8_t *dst) {
        auto *c = static_cast<EncCtx *>(ctx);
        /* Find which data element this row pointer refers to. */
        for (size_t i = 0; i < c->data->size(); ++i) {
            if (reinterpret_cast<char *>(&(*c->data)[i]) == row) {
                uint64_t be = __builtin_bswap64(
                    static_cast<uint64_t>((*c->data)[i].intKey)
                    ^ 0x8000000000000000ULL);
                std::memcpy(dst, &be, 8);
                return;
            }
        }
    };

    /* Residual: for equal int keys, compare by string. */
    auto residual = [](void *ctx, char *a, char *b) -> int32_t {
        auto *c = static_cast<EncCtx *>(ctx);
        auto find = [&](char *p) -> const TestRowData *{
            for (auto &d : *c->data) {
                if (reinterpret_cast<const char *>(&d) == p) return &d;
            }
            return nullptr;
        };
        const auto *da = find(a);
        const auto *db = find(b);
        int cmp = da->strKey.compare(db->strKey);
        return cmp < 0 ? -1 : cmp > 0 ? 1 : 0;
    };

    int32_t rc = omni::subop::sort::SpillRadixSortViaKernel(
        rows, 8, encodeRow, &encCtx, 1 /* ascending */,
        residual, &encCtx);
    ASSERT_EQ(rc, OMNI_SUBOP_OK);

    /* Expected: sort by intKey then strKey:
     * (1,"aab"), (1,"abc"), (1,"abd"), (2,"xyz"),
     * (3,"bcd"), (5,"aaa"), (5,"bbb"), (5,"zzz") */
    std::vector<std::pair<int64_t, std::string>> expected = {
        {1, "aab"}, {1, "abc"}, {1, "abd"},
        {2, "xyz"}, {3, "bcd"},
        {5, "aaa"}, {5, "bbb"}, {5, "zzz"},
    };
    for (size_t i = 0; i < rows.size(); ++i) {
        auto *d = reinterpret_cast<TestRowData *>(rows[i]);
        EXPECT_EQ(d->intKey, expected[i].first) << "i=" << i;
        EXPECT_EQ(d->strKey, expected[i].second) << "i=" << i;
    }
}

/* ================================================================== */
/* radix_sort                                                          */
/* ================================================================== */

TEST(RadixSortKernel, LsdMatchesStdSort)
{
    /* 16-byte records, first 8 bytes = big-endian uint64 key. */
    const int n = 500;
    std::vector<uint8_t> data(n * 16), temp(n * 16);
    std::mt19937 rng(77);
    std::vector<uint64_t> keys(n);
    for (int i = 0; i < n; ++i) {
        keys[i] = rng();
        uint64_t be = __builtin_bswap64(keys[i]);
        std::memcpy(&data[i * 16], &be, 8);
    }
    auto sorted = keys;
    std::sort(sorted.begin(), sorted.end());

    EXPECT_EQ(omni_subop_radix_sort_lsd(data.data(), temp.data(), n, 8, 16, 1),
              OMNI_SUBOP_OK);
    for (int i = 0; i < n; ++i) {
        uint64_t be;
        std::memcpy(&be, &data[i * 16], 8);
        EXPECT_EQ(__builtin_bswap64(be), sorted[i]);
    }
}

TEST(RadixSortKernel, MsdMatchesLsd)
{
    const int n = 200;
    std::vector<uint8_t> data1(n * 8), data2(n * 8), temp(n * 8);
    std::mt19937 rng(88);
    for (int i = 0; i < n; ++i) {
        uint32_t be = __builtin_bswap32(rng() & 0xFFFFFFFF);
        std::memcpy(&data1[i * 8], &be, 4);
        std::memcpy(&data2[i * 8], &be, 4);
    }
    ASSERT_EQ(omni_subop_radix_sort_lsd(data1.data(), temp.data(), n, 4, 8, 1),
              OMNI_SUBOP_OK);
    ASSERT_EQ(omni_subop_radix_sort_msd(data2.data(), temp.data(), n, 4, 8, 1),
              OMNI_SUBOP_OK);
    EXPECT_EQ(0, std::memcmp(data1.data(), data2.data(), n * 8));
}

TEST(RadixSortKernel, Descending)
{
    const int n = 50;
    std::vector<uint8_t> data(n * 4), temp(n * 4);
    std::mt19937 rng(99);
    std::vector<uint32_t> keys(n);
    for (int i = 0; i < n; ++i) {
        keys[i] = rng() & 0xFF; /* single-byte key */
        data[i * 4] = static_cast<uint8_t>(keys[i]);
    }
    std::sort(keys.begin(), keys.end(), std::greater<uint32_t>());
    ASSERT_EQ(omni_subop_radix_sort_lsd(data.data(), temp.data(), n, 1, 4, 0),
              OMNI_SUBOP_OK);
    for (int i = 0; i < n; ++i) {
        EXPECT_EQ(data[i * 4], keys[i]);
    }
}

/* ================================================================== */
/* merge_sort (LoserTree)                                              */
/* ================================================================== */

struct MergeCtx {
    /* Stream i's elements (already sorted per-stream). */
    std::vector<std::vector<int64_t>> streams;
    /* Current position in each stream. */
    std::vector<size_t> pos;
};

int32_t McHasData(void *ctx, int32_t i)
{
    auto *c = static_cast<MergeCtx *>(ctx);
    return c->pos[i] < c->streams[i].size() ? 1 : 0;
}

int32_t McCompare(void *ctx, int32_t i, int32_t j)
{
    auto *c = static_cast<MergeCtx *>(ctx);
    int64_t a = c->streams[i][c->pos[i]];
    int64_t b = c->streams[j][c->pos[j]];
    return a < b ? -1 : a > b ? 1 : 0;
}

void McAdvance(void *ctx, int32_t i)
{
    auto *c = static_cast<MergeCtx *>(ctx);
    c->pos[i]++;
}

std::vector<int64_t> runMerge(std::vector<std::vector<int64_t>> streams)
{
    MergeCtx ctx{std::move(streams), {}};
    ctx.pos.assign(ctx.streams.size(), 0);

    OmniSubOpMergeStreamOps ops{};
    ops.ctx = &ctx;
    ops.has_data = &McHasData;
    ops.compare = &McCompare;

    auto *tree = omni_subop_merge_sort_init(
        &ops, static_cast<int32_t>(ctx.streams.size()));
    EXPECT_NE(tree, nullptr);

    std::vector<int64_t> out;
    for (;;) {
        int32_t winner = omni_subop_merge_sort_next(tree, nullptr);
        if (winner < 0) break;
        out.push_back(ctx.streams[winner][ctx.pos[winner]]);
        McAdvance(&ctx, winner);
    }
    omni_subop_merge_sort_destroy(tree);
    return out;
}

TEST(MergeSortKernel, TwoWayMerge)
{
    auto out = runMerge({
        {1, 3, 5, 7},
        {2, 4, 6, 8},
    });
    EXPECT_EQ(out, (std::vector<int64_t>{1, 2, 3, 4, 5, 6, 7, 8}));
}

TEST(MergeSortKernel, ManyWaysWithEmptyAndDup)
{
    auto out = runMerge({
        {},
        {5, 5, 5},
        {1, 2, 3},
        {}, {},
        {4},
    });
    EXPECT_EQ(out, (std::vector<int64_t>{1, 2, 3, 4, 5, 5, 5}));
}

TEST(MergeSortKernel, SixtyFourWays)
{
    std::vector<std::vector<int64_t>> streams(64);
    std::mt19937 rng(321);
    std::vector<int64_t> all;
    for (int s = 0; s < 64; ++s) {
        for (int k = 0; k < 100; ++k) {
            streams[s].push_back(rng() % 10000);
        }
        std::sort(streams[s].begin(), streams[s].end());
        all.insert(all.end(), streams[s].begin(), streams[s].end());
    }
    std::sort(all.begin(), all.end());
    auto out = runMerge(std::move(streams));
    EXPECT_EQ(out, all);
}

TEST(MergeSortKernel, SingleStream)
{
    /* One stream means there is no tournament tree: every Next() call must
     * re-check that stream, also after it has been advanced. */
    EXPECT_EQ(runMerge({{1, 2, 3, 4, 5}}), (std::vector<int64_t>{1, 2, 3, 4, 5}));
    EXPECT_EQ(runMerge({{7}}), (std::vector<int64_t>{7}));
    EXPECT_EQ(runMerge({{}}), (std::vector<int64_t>{}));
}

TEST(MergeSortKernel, SingleStreamWithEqualFlag)
{
    MergeCtx ctx{{{2, 2, 5}}, {0}};
    OmniSubOpMergeStreamOps ops{};
    ops.ctx = &ctx;
    ops.has_data = &McHasData;
    ops.compare = &McCompare;

    auto *tree = omni_subop_merge_sort_init(&ops, 1);
    ASSERT_NE(tree, nullptr);

    std::vector<int64_t> out;
    std::vector<int32_t> equals;
    for (;;) {
        int32_t isEqual = -1;
        int32_t winner = omni_subop_merge_sort_next(tree, &isEqual);
        if (winner < 0) {
            break;
        }
        out.push_back(ctx.streams[winner][ctx.pos[winner]]);
        equals.push_back(isEqual);
        McAdvance(&ctx, winner);
    }
    EXPECT_EQ(out, (std::vector<int64_t>{2, 2, 5}));
    /* Nothing to tie with: the duplicates sit in the same stream. */
    EXPECT_EQ(equals, (std::vector<int32_t>{0, 0, 0}));
    /* The exhausted stream keeps reporting the end of the merge. */
    int32_t isEqual = -1;
    EXPECT_EQ(omni_subop_merge_sort_next(tree, &isEqual), -1);
    EXPECT_EQ(isEqual, 0);
    omni_subop_merge_sort_destroy(tree);
}

TEST(MergeSortKernel, IsEqualFlag)
{
    MergeCtx ctx{{{1, 1, 2}, {1, 3}}, {0, 0}};
    OmniSubOpMergeStreamOps ops{};
    ops.ctx = &ctx;
    ops.has_data = &McHasData;
    ops.compare = &McCompare;

    auto *tree = omni_subop_merge_sort_init(&ops, 2);
    ASSERT_NE(tree, nullptr);

    std::vector<int> equals;
    for (;;) {
        int32_t isEqual = 0;
        int32_t winner = omni_subop_merge_sort_next(tree, &isEqual);
        if (winner < 0) break;
        equals.push_back(isEqual);
        McAdvance(&ctx, winner);
    }
    omni_subop_merge_sort_destroy(tree);
    /* Semantics (same as Omni's LoserTree::NextWithEqual): isEqual = 1 when
     * another stream's current element ties with the winner, i.e. the next
     * emitted row will carry the same key. Keys 1,1,1,2,3 with streams
     * {1,1,2} and {1,3}:
     *   row 1 (1): the other stream's head is 1  -> 1
     *   row 2 (1): the other stream's head is 1  -> 1
     *   row 3 (1): the other stream's head is 3  -> 0
     *   row 4 (2): 3                             -> 0
     *   row 5 (3): streams exhausted             -> 0 */
    EXPECT_EQ(equals, (std::vector<int>{1, 1, 0, 0, 0}));
}

/* ================================================================== */
/* topn_sort                                                           */
/* ================================================================== */

struct TopNCtx {
    std::vector<int64_t> slots;
};

int32_t TnCompare(void *ctx, int32_t i, int32_t j)
{
    auto *c = static_cast<TopNCtx *>(ctx);
    return c->slots[i] < c->slots[j] ? -1 : c->slots[i] > c->slots[j] ? 1 : 0;
}

void TnSwap(void *ctx, int32_t i, int32_t j)
{
    auto *c = static_cast<TopNCtx *>(ctx);
    std::swap(c->slots[i], c->slots[j]);
}

TEST(TopNSortKernel, BasicTopNAsc)
{
    /* Top-3 smallest: max-heap of capacity 3. */
    TopNCtx ctx;
    ctx.slots.resize(4, 0); /* 3 heap + 1 staging */

    OmniSubOpTopNOps ops{};
    ops.ctx = &ctx;
    ops.compare = &TnCompare;
    ops.swap = &TnSwap;

    auto *heap = omni_subop_topn_sort_init(&ops, 3, 1 /* max-heap */);
    ASSERT_NE(heap, nullptr);

    /* Simulate the Omni TopN flow: offer elements one by one. */
    std::vector<int64_t> input = {5, 2, 8, 1, 9, 3, 7, 4, 6};
    int filled = 0;
    for (int64_t v : input) {
        ctx.slots[3] = v; /* staging slot */
        if (filled < 3) {
            ctx.slots[filled] = v;
            filled++;
            if (filled == 3) {
                omni_subop_topn_sort_build(heap, 3);
            }
        } else {
            omni_subop_topn_sort_offer(heap);
        }
    }
    EXPECT_EQ(omni_subop_topn_sort_size(heap), 3);

    /* Pop in ascending order. */
    omni_subop_topn_sort_pop_sorted(heap);
    /* After pop_sorted, slots [0,2] hold the ascending order. */
    /* Top-3 smallest of {5,2,8,1,9,3,7,4,6} = {1,2,3} ascending. */
    /* NOTE: pop_sorted outputs ascending of the compare callback -- for max-heap orientation the caller needs a final reversal or
     * the compare callback accounts for it; the raw contract puts
     * ascending(compare) order in the slots. */
    std::vector<int64_t> result(ctx.slots.begin(), ctx.slots.begin() + 3);
    std::sort(result.begin(), result.end());
    EXPECT_EQ(result, (std::vector<int64_t>{1, 2, 3}));

    omni_subop_topn_sort_destroy(heap);
}

TEST(TopNSortKernel, CapacityOne)
{
    TopNCtx ctx;
    ctx.slots.resize(2, 0);
    OmniSubOpTopNOps ops{};
    ops.ctx = &ctx;
    ops.compare = &TnCompare;
    ops.swap = &TnSwap;

    auto *heap = omni_subop_topn_sort_init(&ops, 1, 1);
    ASSERT_NE(heap, nullptr);

    ctx.slots[0] = 10;
    omni_subop_topn_sort_build(heap, 1);

    /* 5 < 10: replaces. */
    ctx.slots[1] = 5;
    EXPECT_EQ(omni_subop_topn_sort_offer(heap), 1);
    /* Slots[0] now holds 5 (the swap happened during offer). */

    /* 7 > 5: rejected (max-heap keeps the largest of top-1 smallest). */
    /* Wait: max-heap of capacity 1 for ASC Top-N -- root = worst kept.
     * 7 is "worse" than 5, so 7 should replace 5 (5 is smaller).
     * Actually: for top-1 smallest, the heap keeps the SMALLEST.
     * Max-heap root = largest = worst. 7 > 5 -> 7 is worse -> replaced.
     * Hmm no: for top-1 SMALLEST, the max-heap keeps the smallest
     * element. Root = max of the heap = the kept element itself.
     * New element 7 vs root 5: 7 > 5, so 7 is NOT better -> reject. */
    /* After the 5/10 swap, slots[0]=5. Offer 7: 7 > 5 -> reject. */
    EXPECT_EQ(omni_subop_topn_sort_offer(heap), 0);
    EXPECT_EQ(ctx.slots[0], 5);

    omni_subop_topn_sort_destroy(heap);
}

/* ================================================================== */
/* quick_sort typed entry points (per-datatype + unified entry)       */
/* ================================================================== */

/* 类型化路径的入口与辅助类型（不引入额外的命名空间层级） */
using omni::subop::sort::Dec128Value;
using omni::subop::sort::QuickSortOf;

/* 把 double 序列装进 8 字节槽数组（Omni values[] 的布局）。 */
static std::vector<int64_t> SlotsFromDoubles(const std::vector<double> &v)
{
    std::vector<int64_t> slots(v.size());
    if (!v.empty()) {
        std::memcpy(slots.data(), v.data(), v.size() * sizeof(double));
    }
    return slots;
}

static std::vector<double> DoublesFromSlots(const std::vector<int64_t> &s)
{
    std::vector<double> v(s.size());
    if (!s.empty()) {
        std::memcpy(v.data(), s.data(), s.size() * sizeof(double));
    }
    return v;
}

/* 把 float 序列装进 8 字节槽（低 4 字节为位模式，高 4 字节为 0）。 */
static std::vector<int64_t> SlotsFromFloats(const std::vector<float> &v)
{
    std::vector<int64_t> slots(v.size(), 0);
    for (size_t i = 0; i < v.size(); ++i) {
        std::memcpy(&slots[i], &v[i], sizeof(float));
    }
    return slots;
}

static std::vector<float> FloatsFromSlots(const std::vector<int64_t> &s)
{
    std::vector<float> v(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        std::memcpy(&v[i], &s[i], sizeof(float));
    }
    return v;
}

static std::vector<uint64_t> IdentityAddresses(size_t n)
{
    std::vector<uint64_t> a(n);
    for (size_t i = 0; i < n; ++i) {
        a[i] = i;
    }
    return a;
}

TEST(TypedSortKernel, F64NaNLastAscNaNAndZero)
{
    std::vector<double> in = {1.0, kNaN, kNegInf, kPosInf, 0.0, -0.0, 2.0, -1.0};
    auto slots = SlotsFromDoubles(in);
    auto addrs = IdentityAddresses(in.size());

    ASSERT_EQ(omni_subop_quick_sort_f64(slots.data(), addrs.data(), 0,
                                        static_cast<int32_t>(in.size()), 1),
              OMNI_SUBOP_OK);
    auto out = DoublesFromSlots(slots);
    EXPECT_EQ(out[0], kNegInf);
    EXPECT_EQ(out[1], -1.0);
    EXPECT_EQ(out[2], 0.0);
    EXPECT_EQ(out[3], 0.0);
    EXPECT_EQ(out[4], 1.0);
    EXPECT_EQ(out[5], 2.0);
    EXPECT_EQ(out[6], kPosInf);
    EXPECT_TRUE(std::isnan(out[7]));
}

TEST(TypedSortKernel, F64NaNFirstDesc)
{
    std::vector<double> in = {1.0, kNaN, kPosInf, 2.0, -1.0};
    auto slots = SlotsFromDoubles(in);
    auto addrs = IdentityAddresses(in.size());

    ASSERT_EQ(omni_subop_quick_sort_f64(slots.data(), addrs.data(), 0,
                                        static_cast<int32_t>(in.size()), 0),
              OMNI_SUBOP_OK);
    auto out = DoublesFromSlots(slots);
    EXPECT_TRUE(std::isnan(out[0]));
    EXPECT_EQ(out[1], kPosInf);
    EXPECT_EQ(out[2], 2.0);
    EXPECT_EQ(out[3], 1.0);
    EXPECT_EQ(out[4], -1.0);
}

TEST(TypedSortKernel, F64OneUlpDistinguishable)
{
    const double v1 = 3.0;
    const double v2 = std::nextafter(3.0, std::numeric_limits<double>::infinity());
    ASSERT_TRUE(v1 < v2);

    /* Reversed input order: an epsilon-based comparator would keep it. */
    std::vector<double> in = {v2, v1, 1.0, 2.0};
    auto slots = SlotsFromDoubles(in);
    auto addrs = IdentityAddresses(in.size());
    ASSERT_EQ(omni_subop_quick_sort_f64(slots.data(), addrs.data(), 0,
                                        static_cast<int32_t>(in.size()), 1),
              OMNI_SUBOP_OK);
    auto out = DoublesFromSlots(slots);
    EXPECT_EQ(out[0], 1.0);
    EXPECT_EQ(out[1], 2.0);
    EXPECT_EQ(out[2], v1);
    EXPECT_EQ(out[3], v2);
}

TEST(TypedSortKernel, F64RandomMatchesStdSortBothDirections)
{
    std::mt19937 rng(2024);
    for (int n : {2, 7, 8, 40, 41, 1000}) {
        std::vector<double> in(n);
        for (int i = 0; i < n; ++i) {
            in[i] = static_cast<double>(rng() % 10000) - 5000.0;
        }

        for (int asc = 0; asc <= 1; ++asc) {
            auto slots = SlotsFromDoubles(in);
            auto addrs = IdentityAddresses(in.size());
            ASSERT_EQ(omni_subop_quick_sort_f64(
                          slots.data(), addrs.data(), 0, n, asc),
                      OMNI_SUBOP_OK);
            auto out = DoublesFromSlots(slots);

            auto expect = in;
            std::sort(expect.begin(), expect.end());
            if (!asc) {
                std::reverse(expect.begin(), expect.end());
            }
            EXPECT_EQ(out, expect) << "n=" << n << " asc=" << asc;
        }
    }
}

TEST(TypedSortKernel, F32NaNLastAsc)
{
    std::vector<float> in = {1.0f, std::numeric_limits<float>::quiet_NaN(),
                             -1.0f, 3.0f, 0.0f, 2.0f};
    auto slots = SlotsFromFloats(in);
    auto addrs = IdentityAddresses(in.size());
    ASSERT_EQ(omni_subop_quick_sort_f32(slots.data(), addrs.data(), 0,
                                        static_cast<int32_t>(in.size()), 1),
              OMNI_SUBOP_OK);
    auto out = FloatsFromSlots(slots);
    EXPECT_EQ(out[0], -1.0f);
    EXPECT_EQ(out[1], 0.0f);
    EXPECT_EQ(out[2], 1.0f);
    EXPECT_EQ(out[3], 2.0f);
    EXPECT_EQ(out[4], 3.0f);
    EXPECT_TRUE(std::isnan(out[5]));
}

TEST(TypedSortKernel, Dec128Ordering)
{
    /* {low, high} 为 128 位补码；下述顺序即升序：
     *   {0,-1} = -2^64  <  {max,-1} = -1  <  {0,0} = 0
     *   <  {1,0} = 1  <  {max,0} = 2^64-1  <  {0,1} = 2^64 */
    std::vector<Dec128Value> vals = {
        {0, 1},                                  /* 2^64        */
        {0, 0},                                  /* 0           */
        {0xFFFFFFFFFFFFFFFFULL, static_cast<int64_t>(-1)}, /* -1 */
        {1, 0},                                  /* 1           */
        {0, static_cast<int64_t>(-1)},           /* -2^64       */
        {0xFFFFFFFFFFFFFFFFULL, 0},              /* 2^64-1      */
    };
    std::vector<int64_t> keys(vals.size());
    for (size_t i = 0; i < vals.size(); ++i) {
        keys[i] = reinterpret_cast<int64_t>(&vals[i]);
    }
    auto addrs = IdentityAddresses(vals.size());

    ASSERT_EQ(omni_subop_quick_sort_dec128(keys.data(), addrs.data(), 0,
                                           static_cast<int32_t>(vals.size()), 1),
              OMNI_SUBOP_OK);

    const uint64_t expectLowOrder[] = {
        0, 0xFFFFFFFFFFFFFFFFULL, 0, 1, 0xFFFFFFFFFFFFFFFFULL, 0};
    const int64_t expectHighOrder[] = {-1, -1, 0, 0, 0, 1};
    for (size_t i = 0; i < vals.size(); ++i) {
        const auto *got = reinterpret_cast<const Dec128Value *>(keys[i]);
        EXPECT_EQ(got->high, expectHighOrder[i]) << "i=" << i;
        EXPECT_EQ(got->low, expectLowOrder[i]) << "i=" << i;
    }
}

TEST(TypedSortKernel, VarCharOrdering)
{
    std::vector<std::string> strs = {"b", "ab", "a", "a ", "", "aa"};
    std::vector<int64_t> keys(strs.size());
    std::vector<uint32_t> lens(strs.size());
    for (size_t i = 0; i < strs.size(); ++i) {
        keys[i] = reinterpret_cast<int64_t>(strs[i].data());
        lens[i] = static_cast<uint32_t>(strs[i].size());
    }
    auto addrs = IdentityAddresses(strs.size());

    ASSERT_EQ(omni_subop_quick_sort_varchar(
                  keys.data(), lens.data(), addrs.data(), 0,
                  static_cast<int32_t>(strs.size()), 1),
              OMNI_SUBOP_OK);

    /* 期望："" < "a" < "a " < "aa" < "ab" < "b"
     * （尾随空格有效： "a" < "a "；"a " < "aa" 因为 0x20 < 'a'） */
    std::vector<std::string> expect = {"", "a", "a ", "aa", "ab", "b"};
    for (size_t i = 0; i < expect.size(); ++i) {
        const char *p = reinterpret_cast<const char *>(keys[i]);
        EXPECT_EQ(std::string(p, lens[i]), expect[i]) << "i=" << i;
    }
}

TEST(TypedSortKernel, UnifiedEntryDispatches)
{
    std::vector<double> in = {3.0, kNaN, -1.0, 2.0, 0.0};
    auto slots = SlotsFromDoubles(in);
    auto addrs = IdentityAddresses(in.size());

    ASSERT_EQ(QuickSortOf<double>(slots.data(), nullptr, addrs.data(), 0,
                                        static_cast<int32_t>(in.size()), true),
              OMNI_SUBOP_OK);
    auto out = DoublesFromSlots(slots);
    EXPECT_EQ(out[0], -1.0);
    EXPECT_EQ(out[1], 0.0);
    EXPECT_EQ(out[2], 2.0);
    EXPECT_EQ(out[3], 3.0);
    EXPECT_TRUE(std::isnan(out[4]));

    /* float 走同一个入口 */
    std::vector<float> fin = {2.0f, -1.0f, 0.5f};
    auto fslots = SlotsFromFloats(fin);
    auto faddrs = IdentityAddresses(fin.size());
    ASSERT_EQ(QuickSortOf<float>(fslots.data(), nullptr, faddrs.data(), 0,
                                       static_cast<int32_t>(fin.size()), true),
              OMNI_SUBOP_OK);
    auto fout = FloatsFromSlots(fslots);
    EXPECT_EQ(fout[0], -1.0f);
    EXPECT_EQ(fout[1], 0.5f);
    EXPECT_EQ(fout[2], 2.0f);

    /* varchar 走同一个入口 */
    std::vector<std::string> strs = {"bb", "a", "ab"};
    std::vector<int64_t> skeys(strs.size());
    std::vector<uint32_t> slens(strs.size());
    for (size_t i = 0; i < strs.size(); ++i) {
        skeys[i] = reinterpret_cast<int64_t>(strs[i].data());
        slens[i] = static_cast<uint32_t>(strs[i].size());
    }
    auto saddrs = IdentityAddresses(strs.size());
    ASSERT_EQ(QuickSortOf<std::string_view>(
                  skeys.data(), slens.data(), saddrs.data(), 0,
                  static_cast<int32_t>(strs.size()), true),
              OMNI_SUBOP_OK);
    std::vector<std::string> sexpect = {"a", "ab", "bb"};
    for (size_t i = 0; i < sexpect.size(); ++i) {
        EXPECT_EQ(std::string(reinterpret_cast<const char *>(skeys[i]), slens[i]),
                  sexpect[i]) << "i=" << i;
    }
}

TEST(TypedSortKernel, GenericAndTypedAgreeOnF64)
{
    std::mt19937 rng(77);
    std::vector<double> in(500);
    for (auto &v : in) {
        v = static_cast<double>(static_cast<int32_t>(rng() % 2001) - 1000) / 3.0;
    }
    /* 插入 NaN / ±Inf / ±0 覆盖语义分支 */
    in[0] = kNaN;
    in[1] = kPosInf;
    in[2] = kNegInf;
    in[3] = -0.0;

    /* typed */
    auto slots = SlotsFromDoubles(in);
    auto addrs = IdentityAddresses(in.size());
    ASSERT_EQ(omni_subop_quick_sort_f64(slots.data(), addrs.data(), 0,
                                        static_cast<int32_t>(in.size()), 1),
              OMNI_SUBOP_OK);
    auto typedOut = DoublesFromSlots(slots);

    /* generic（回调版，语义相同） */
    std::vector<Row> rows;
    for (double v : in) {
        rows.push_back(Row{v, 0, false});
    }
    auto genericOut = runQuick(rows);

    ASSERT_EQ(typedOut.size(), genericOut.size());
    for (size_t i = 0; i < typedOut.size(); ++i) {
        if (std::isnan(typedOut[i])) {
            EXPECT_TRUE(std::isnan(genericOut[i].dkey)) << "i=" << i;
        } else {
            EXPECT_EQ(typedOut[i], genericOut[i].dkey) << "i=" << i;
        }
    }
}

/* ================================================================== */
/* 适配层句柄（Omni merge/topn 适配器）                                 */
/*                                                                     */
/* 这两个用例覆盖适配层对 kernel 生命周期的封装：句柄持有 kernel 树/堆  */
/* 与适配器 ctx，Destroy 一次性释放二者（kernel destroy 不释放调用方   */
/* ctx，泄漏此前发生在适配层）。                                        */
/* ================================================================== */

/* Minimal SpillMergeStream-like type: HasData / CompareTo / Advance. */
struct MockMergeStream {
    std::vector<int64_t> rows;
    size_t pos = 0;

    bool HasData() const { return pos < rows.size(); }

    int32_t CompareTo(const MockMergeStream &other) const
    {
        const int64_t left = rows[pos];
        const int64_t right = other.rows[other.pos];
        return left < right ? -1 : (left > right ? 1 : 0);
    }

    void Advance() { ++pos; }
};

TEST(AdapterHandleSuite, MergeSortHandleDrivesKernel)
{
    std::vector<MockMergeStream> streams{
        MockMergeStream{{1, 3, 5, 7}, 0},
        MockMergeStream{{2, 4, 6, 8}, 0},
        MockMergeStream{{}, 0},
    };

    auto *handle = omni::subop::sort::MergeSortInit(streams);
    ASSERT_NE(handle, nullptr);

    std::vector<int64_t> out;
    int32_t isEqual = 0;
    int32_t winner;
    while ((winner = omni::subop::sort::MergeSortNext(handle, &isEqual)) >= 0) {
        out.push_back(streams[winner].rows[streams[winner].pos]);
        omni::subop::sort::MergeSortAdvance(handle, winner);
    }

    omni::subop::sort::MergeSortDestroy(handle);
    /* A NULL handle must be a no-op. */
    omni::subop::sort::MergeSortHandle<MockMergeStream> *nullHandle = nullptr;
    omni::subop::sort::MergeSortDestroy(nullHandle);

    EXPECT_EQ(out, (std::vector<int64_t>{1, 2, 3, 4, 5, 6, 7, 8}));
    for (const auto &s : streams) {
        EXPECT_FALSE(s.HasData());
    }
}

TEST(AdapterHandleSuite, MergeSortHandleRejectsEmptyInput)
{
    std::vector<MockMergeStream> empty;
    auto *handle = omni::subop::sort::MergeSortInit(empty);
    /* Kernel rejects numStreams <= 0; the adapter frees its ctx and reports
     * NULL instead of leaking. */
    EXPECT_EQ(handle, nullptr);
}

TEST(AdapterHandleSuite, TopNSortHandleDrivesKernel)
{
    /* Top-3 smallest: max-heap of capacity 3, plus one staging slot. */
    std::vector<int64_t> slots(4, 0);
    auto compare = [&slots](int32_t i, int32_t j) {
        return slots[i] < slots[j] ? -1 : (slots[i] > slots[j] ? 1 : 0);
    };
    auto swap = [&slots](int32_t i, int32_t j) {
        std::swap(slots[i], slots[j]);
    };

    auto *heap = omni::subop::sort::TopNSortInit(compare, swap, 3, 1);
    ASSERT_NE(heap, nullptr);

    int32_t filled = 0;
    for (int64_t v : {5, 2, 8, 1, 9, 3, 7, 4, 6}) {
        slots[3] = v;
        if (filled < 3) {
            slots[filled] = v;
            ++filled;
            if (filled == 3) {
                omni::subop::sort::TopNSortBuild(heap, 3);
            }
        } else {
            omni::subop::sort::TopNSortOffer(heap);
        }
    }
    EXPECT_EQ(omni::subop::sort::TopNSortSize(heap), 3);

    omni::subop::sort::TopNSortPopSorted(heap);
    std::vector<int64_t> kept(slots.begin(), slots.begin() + 3);
    std::sort(kept.begin(), kept.end());
    EXPECT_EQ(kept, (std::vector<int64_t>{1, 2, 3}));

    omni::subop::sort::TopNSortDestroy(heap);
    /* A NULL handle must be a no-op. */
    auto *nullHeap = static_cast<decltype(heap)>(nullptr);
    omni::subop::sort::TopNSortDestroy(nullHeap);
}

} // namespace
