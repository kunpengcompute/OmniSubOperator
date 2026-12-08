/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: standalone benchmark of the string micro-operator with C++ callbacks
 *
 * The Auron adapter (src/adapters/auron) drives the kernel from Rust: the
 * accessor and the sink are Rust functions called through the C ABI. This
 * program drives the very same kernel with C++ callbacks over the same
 * arrow-row bytes, so the difference to `bench_agg_convert` is the cost of
 * the Rust adapter layer.
 *
 * Three decoders are timed on identical rows:
 *
 *   1. kernel + C++ accessor + C++ sink   - the micro-operator without Rust
 *   2. scan pass only                     - the kernel stops when the sink
 *                                            refuses the reservation
 *   3. direct loop                        - no kernel: one pass that decodes
 *                                            the blocks straight into the
 *                                            output buffers (a floor)
 *
 * Compare 1 with "micro-op full" of the Rust benchmark, run on the same
 * machine at the same time; "arrow convert_rows" of that benchmark is the
 * reference decoder.
 *
 * Build (off by default):
 *   cmake -S . -B _build/build -DCMAKE_BUILD_TYPE=Release -DOMNI_SUBOP_BUILD_BENCH=ON
 *   cmake --build _build/build -j32
 *   taskset -c 8-15 _build/build/bench/omni_subop_bench
 */

#include "kernel/extract_strings_batch.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr uint8_t kNonEmptySentinel = 2;
constexpr uint8_t kContinuation = 0xff;
constexpr uint32_t kMiniBlockSize = 8;
constexpr int32_t kMiniBlockCount = 4;
constexpr uint32_t kBlockSize = 32;
constexpr int32_t kIterations = 20;

/* ----------------------------- data generation ----------------------------- */

/* Same generator as bench_agg_convert.rs, so the decoded strings are the
 * same. */
struct Lcg {
    uint64_t state;
    uint64_t next()
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return state;
    }
};

std::string makeValue(int index, int len)
{
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::string value(static_cast<size_t>(len), '\0');
    for (int k = 0; k < len; ++k) {
        value[static_cast<size_t>(k)] = alphabet[(index * 31 + k * 17) % 36];
    }
    return value;
}

struct Dataset {
    const char *name;
    const char *shape;
    int distinct;
    int len;
    int nullEvery; /* 0: no nulls */
};

/* One batch: the rows back to back in an arena, plus the row pointer table,
 * which mirrors what `SubOpSession` hands to the kernel. */
struct Batch {
    std::vector<uint8_t> arena;
    std::vector<const char *> rows;
};

/* Appends one non-empty value the way arrow-row encodes it for ascending
 * sort options: the non-empty sentinel, then 8-byte mini blocks (at most
 * four) and 32-byte blocks, each followed by a token byte that is 0xFF when
 * another block follows and the number of valid bytes otherwise. */
void appendValue(const std::string &value, std::vector<uint8_t> &out)
{
    out.push_back(kNonEmptySentinel);
    size_t offset = 0;
    for (int block = 0; block < kMiniBlockCount && offset < value.size(); ++block) {
        const size_t avail = std::min<size_t>(kMiniBlockSize, value.size() - offset);
        out.insert(out.end(), value.begin() + offset, value.begin() + offset + avail);
        out.insert(out.end(), kMiniBlockSize - avail, 0);
        out.push_back(offset + avail == value.size() ? static_cast<uint8_t>(avail) : kContinuation);
        offset += avail;
    }
    while (offset < value.size()) {
        const size_t avail = std::min<size_t>(kBlockSize, value.size() - offset);
        out.insert(out.end(), value.begin() + offset, value.begin() + offset + avail);
        out.insert(out.end(), kBlockSize - avail, 0);
        out.push_back(offset + avail == value.size() ? static_cast<uint8_t>(avail) : kContinuation);
        offset += avail;
    }
}

Batch makeBatch(const Dataset &dataset, int numRows)
{
    std::vector<std::string> pool;
    for (int i = 0; i < dataset.distinct; ++i) {
        pool.push_back(makeValue(i, dataset.len));
    }
    Batch batch;
    Lcg rng{0x5EED};
    std::vector<size_t> starts;
    starts.reserve(static_cast<size_t>(numRows));
    for (int r = 0; r < numRows; ++r) {
        /* Offsets first: the arena may still grow and move, so the pointers
         * are only taken once it is complete. */
        starts.push_back(batch.arena.size());
        if (dataset.nullEvery > 0 && r % dataset.nullEvery == 0) {
            batch.arena.push_back(0); /* the NULL sentinel */
            continue;
        }
        appendValue(pool[(rng.next() >> 33) % pool.size()], batch.arena);
    }
    batch.rows.reserve(starts.size());
    for (size_t start : starts) {
        batch.rows.push_back(reinterpret_cast<const char *>(batch.arena.data() + start));
    }
    return batch;
}

/* ------------------------------ C++ accessor ------------------------------ */

/* Column 0 of an arrow-row row: one sentinel byte, then the blocked payload.
 * `offset` therefore addresses the sentinel directly. */
int32_t CxxIsNullRun(
        void * /*ctx*/,
        const char *const *rows,
        const int32_t * /*indices*/,
        int32_t numRows,
        int32_t offset,
        uint8_t *nullsOut)
{
    for (int32_t k = 0; k < numRows; ++k) {
        nullsOut[k] = static_cast<uint8_t>(rows[k][offset] == 0);
    }
    return 0;
}

/* Walks the block chain of one non-empty value and fills `ref`. */
void locate(const char *row, int32_t offset, OmniSubOpStringRef *out)
{
    const uint8_t *payload = reinterpret_cast<const uint8_t *>(row) + offset + 1;
    uint32_t decoded = 0;
    uint32_t pos = 0;
    bool done = false;
    for (int block = 0; block < kMiniBlockCount && !done; ++block) {
        const uint8_t token = payload[pos + kMiniBlockSize];
        pos += kMiniBlockSize + 1;
        decoded += (token == kContinuation) ? kMiniBlockSize : token;
        done = token != kContinuation;
    }
    while (!done) {
        const uint8_t token = payload[pos + kBlockSize];
        pos += kBlockSize + 1;
        decoded += (token == kContinuation) ? kBlockSize : token;
        done = token != kContinuation;
    }
    out->data = reinterpret_cast<const char *>(payload);
    out->size = decoded;
    out->storageSize = pos;
    out->kind = OMNI_SUBOP_STRING_BLOCKED;
    out->reserved = 0;
}

OmniSubOpStringKind CxxGet(void * /*ctx*/, const char *row, int32_t offset, OmniSubOpStringRef *out)
{
    locate(row, offset, out);
    return OMNI_SUBOP_STRING_BLOCKED;
}

OmniSubOpStringKind CxxGetRun(
        void * /*ctx*/,
        const char *const *rows,
        const int32_t *indices,
        int32_t numRows,
        int32_t offset,
        OmniSubOpStringRef *out)
{
    for (int32_t k = 0; k < numRows; ++k) {
        locate(rows[k], offset, &out[indices[k]]);
    }
    return OMNI_SUBOP_STRING_INLINE; /* the "no error" kind of getRun */
}

/* -------------------------------- C++ sink -------------------------------- */

/* The three buffers an arrow string array is made of, without the ArrayData
 * wrapper. */
struct Buffers {
    std::unique_ptr<char[]> values;
    std::unique_ptr<int32_t[]> offsets;
    std::unique_ptr<uint8_t[]> nulls;
    int32_t cursor = 0;
    uint64_t written = 0;
};

char *CxxReserve(void *ctx, uint64_t totalBytes)
{
    auto *buffers = static_cast<Buffers *>(ctx);
    buffers->values.reset(new char[totalBytes]);
    return buffers->values.get();
}

void CxxSetNullRun(void *ctx, int32_t firstIndex, int32_t numRows)
{
    auto *buffers = static_cast<Buffers *>(ctx);
    std::memset(buffers->nulls.get() + firstIndex, 1, static_cast<size_t>(numRows));
}

void CxxEmitOutOfLineRun(
        void *ctx,
        int32_t firstIndex,
        const char * /*firstDst*/,
        const uint32_t *sizes,
        int32_t numRows)
{
    auto *buffers = static_cast<Buffers *>(ctx);
    /* Rows in [cursor, firstIndex) were not emitted: they are null and end
     * where this run starts. */
    for (; buffers->cursor <= firstIndex; ++buffers->cursor) {
        buffers->offsets[buffers->cursor] = static_cast<int32_t>(buffers->written);
    }
    for (int32_t k = 0; k < numRows; ++k) {
        buffers->written += sizes[k];
        buffers->offsets[firstIndex + k + 1] = static_cast<int32_t>(buffers->written);
    }
    buffers->cursor = firstIndex + numRows;
}

void CxxNoopSetNullRun(void * /*ctx*/, int32_t /*firstIndex*/, int32_t /*numRows*/) {}

void CxxNoopEmitOutOfLineRun(
        void * /*ctx*/,
        int32_t /*firstIndex*/,
        const char * /*firstDst*/,
        const uint32_t * /*sizes*/,
        int32_t /*numRows*/)
{
}

/* The scan pass stops here when the sink refuses the reservation. */
char *CxxRefuseReserve(void * /*ctx*/, uint64_t /*totalBytes*/)
{
    return nullptr;
}

/* --------------------------------- timing --------------------------------- */

template <typename F>
double bestMicros(F &&function)
{
    function(); /* warm-up */
    double best = 1e30;
    for (int i = 0; i < kIterations; ++i) {
        const auto start = std::chrono::steady_clock::now();
        function();
        const double micros = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
        best = std::min(best, micros);
    }
    return best;
}


/* ------------------------------ the three paths ----------------------------- */

OmniSubOpExtractStringsArgs makeArgs(
        const Batch &batch,
        OmniSubOpStringSink sink,
        void *sinkCtx)
{
    OmniSubOpExtractStringsArgs args{};
    args.rows = batch.rows.data();
    args.numRows = static_cast<int32_t>(batch.rows.size());
    args.offset = 0;
    args.hasNulls = 0;
    args.accessor.get = &CxxGet;
    args.accessor.getRun = &CxxGetRun;
    args.accessor.isNull = nullptr;
    args.accessor.isNullRun = &CxxIsNullRun;
    args.sink = sink;
    args.sink.ctx = sinkCtx;
    return args;
}

/* 1. The kernel with C++ callbacks, producing the three output buffers. */
void runKernel(const Batch &batch, Buffers &buffers, bool noopSink)
{
    OmniSubOpStringSink sink{};
    sink.fillNotNull = nullptr;
    sink.setNull = nullptr;
    sink.reserve = noopSink ? &CxxRefuseReserve : &CxxReserve;
    sink.emitInline = nullptr;
    sink.emitOutOfLine = nullptr;
    sink.setNullRun = noopSink ? &CxxNoopSetNullRun : &CxxSetNullRun;
    sink.emitInlineRun = nullptr;
    sink.emitOutOfLineRun = noopSink ? &CxxNoopEmitOutOfLineRun : &CxxEmitOutOfLineRun;
    OmniSubOpExtractStringsArgs args = makeArgs(batch, sink, &buffers);
    OmniSubOpExtractStringsResult result{};
    const int32_t status = omni_subop_extract_strings_batch(&args, &result);
    /* A refusing sink stops the kernel right after the scan pass. */
    const int32_t expected = noopSink ? OMNI_SUBOP_ERR_SINK_UNSUPPORTED : OMNI_SUBOP_OK;
    if (status != expected) {
        std::fprintf(stderr, "kernel returned %d, expected %d\n", status, expected);
        std::exit(1);
    }
    buffers.cursor = 0;
    buffers.written = 0;
}

/* 3. No kernel: decode every row's blocks straight into `values` while
 * advancing `offsets`. The values buffer is sized by an upper bound (the
 * encoded bytes), which keeps this to a single pass over the rows. */
void runDirect(const Batch &batch, int numRows, Buffers &buffers, uint64_t capacity)
{
    buffers.values.reset(new char[capacity]);
    uint64_t written = 0;
    buffers.offsets[0] = 0;
    for (int32_t i = 0; i < numRows; ++i) {
        const uint8_t *payload = reinterpret_cast<const uint8_t *>(batch.rows[static_cast<size_t>(i)]);
        if (*payload++ == 0) {
            buffers.nulls[static_cast<size_t>(i)] = 1;
            buffers.offsets[i + 1] = static_cast<int32_t>(written);
            continue;
        }
        uint32_t pos = 0;
        for (int block = 0; block < kMiniBlockCount; ++block) {
            const uint8_t token = payload[pos + kMiniBlockSize];
            if (token == kContinuation) {
                std::memcpy(buffers.values.get() + written, payload + pos, kMiniBlockSize);
                written += kMiniBlockSize;
                pos += kMiniBlockSize + 1;
                continue;
            }
            std::memcpy(buffers.values.get() + written, payload + pos, token);
            written += token;
            pos = 0;
            break;
        }
        while (pos != 0) {
            const uint8_t token = payload[pos + kBlockSize];
            if (token == kContinuation) {
                std::memcpy(buffers.values.get() + written, payload + pos, kBlockSize);
                written += kBlockSize;
                pos += kBlockSize + 1;
                continue;
            }
            std::memcpy(buffers.values.get() + written, payload + pos, token);
            written += token;
            break;
        }
        buffers.offsets[i + 1] = static_cast<int32_t>(written);
    }
}

/* Decoded byte count of a batch, for the throughput column. */
uint64_t decodedBytes(const Batch &batch, int numRows)
{
    Buffers buffers;
    buffers.values.reset(new char[batch.arena.size() + 1]);
    buffers.offsets.reset(new int32_t[static_cast<size_t>(numRows) + 1]);
    buffers.nulls.reset(new uint8_t[static_cast<size_t>(numRows)]);
    runDirect(batch, numRows, buffers, batch.arena.size() + 1);
    return static_cast<uint64_t>(buffers.offsets[numRows]);
}

} // namespace

int main()
{
    const char *rowsEnv = std::getenv("BENCH_ROWS");
    const int numRows = rowsEnv != nullptr ? std::atoi(rowsEnv) : 65536;

    const Dataset datasets[] = {
            {"zip5", "5B, 1000 distinct, no nulls", 1000, 5, 0},
            {"category", "11B, 20 distinct", 20, 11, 0},
            {"channel_null", "6B, 8 distinct, every 4th row NULL", 8, 6, 4},
            {"long40", "40B, 256 distinct", 256, 40, 0},
            {"long128", "128B, 64 distinct", 64, 128, 0},
    };

    std::printf("rows per batch: %d, iterations: %d, kernel callbacks written in C++\n\n", numRows, kIterations);
    std::printf("%-14s %12s %12s %12s   (us, best)\n", "dataset", "kernel+cxx", "scan pass", "direct loop");

    for (const Dataset &dataset : datasets) {
        const Batch batch = makeBatch(dataset, numRows);
        const uint64_t bytes = decodedBytes(batch, numRows);

        Buffers buffers;
        auto reset = [&](bool withOutput) {
            buffers.cursor = 0;
            buffers.written = 0;
            if (withOutput) {
                buffers.offsets.reset(new int32_t[static_cast<size_t>(numRows) + 1]);
                buffers.nulls.reset(new uint8_t[static_cast<size_t>(numRows)]());
            }
        };

        /* Both timed paths allocate their output buffers per call, like the
         * Rust sink does. */
        double kernelOnly;
        {
            reset(false);
            kernelOnly = bestMicros([&] { runKernel(batch, buffers, true); });
        }
        double kernelCxx;
        {
            reset(true);
            kernelCxx = bestMicros([&] { runKernel(batch, buffers, false); });
        }
        double direct;
        {
            reset(true);
            direct = bestMicros([&] { runDirect(batch, numRows, buffers, batch.arena.size() + 1); });
        }
        std::printf(
                "%-14s %12.2f %12.2f %12.2f   (%s, %.1f MiB decoded)\n",
                dataset.name,
                kernelCxx,
                kernelOnly,
                direct,
                dataset.shape,
                bytes / (1024.0 * 1024.0));

    }
    return 0;
}
