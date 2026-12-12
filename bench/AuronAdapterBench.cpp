/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: benchmark of the Auron adapter entry, per kernel path
 *
 * Drives `omni_subop_auron_extract_keys` itself, i.e. exactly what the Rust
 * session calls, over the datasets of bench_agg_convert.rs. The path
 * through the kernel is selected with OMNI_SUBOP_AURON_KERNEL (single: one
 * kernel call per string column; multi: one call for the whole batch), so
 * the two can be compared on identical rows without Rust in between.
 *
 * Build (off by default):
 *   cmake -S . -B _build/profile -DCMAKE_BUILD_TYPE=RelWithDebInfo -DOMNI_SUBOP_BUILD_BENCH=ON
 *   cmake --build _build/profile -j32
 *   BENCH_ONLY=zip5 OMNI_SUBOP_AURON_KERNEL=multi _build/profile/omni_subop_auron_bench
 *
 * BENCH_ONLY=<dataset> runs a single dataset, BENCH_ROWS=<n> overrides the
 * batch size and BENCH_ITERS=<n> the number of timed iterations (the minimum
 * is reported); a high count keeps the data generation negligible when the
 * whole process is measured with perf stat.
 */

#include "adapters/auron/omni_subop_auron.h"
#include "kernel/common/error_code.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr uint8_t kNonEmptySentinel = 2;
constexpr uint8_t kContinuation = 0xff;
constexpr uint32_t kMiniBlockSize = 8;
constexpr int32_t kMiniBlockCount = 4;
constexpr uint32_t kBlockSize = 32;

/* Same generator as bench_agg_convert.rs. */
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
    int distinct;
    int len;
    int nullEvery;
};

struct Batch {
    std::vector<uint8_t> arena;
    std::vector<const char *> rows;
    std::vector<int32_t> row_lengths;
};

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
        starts.push_back(batch.arena.size());
        if (dataset.nullEvery > 0 && r % dataset.nullEvery == 0) {
            batch.arena.push_back(0);
            continue;
        }
        appendValue(pool[(rng.next() >> 33) % pool.size()], batch.arena);
    }
    batch.rows.reserve(starts.size());
    for (size_t i = 0; i < starts.size(); ++i) {
        const size_t end = i + 1 < starts.size() ? starts[i + 1] : batch.arena.size();
        batch.rows.push_back(reinterpret_cast<const char *>(batch.arena.data() + starts[i]));
        batch.row_lengths.push_back(static_cast<int32_t>(end - starts[i]));
    }
    return batch;
}

int envInt(const char *name, int fallback)
{
    const char *value = std::getenv(name);
    return value != nullptr ? std::atoi(value) : fallback;
}

} // namespace

int main()
{
    const Dataset datasets[] = {
            {"zip5", 1000, 5, 0},
            {"category", 20, 11, 0},
            {"channel_null", 8, 6, 4},
            {"long40", 256, 40, 0},
            {"long128", 64, 128, 0},
    };
    const char *only = std::getenv("BENCH_ONLY");
    const int numRows = envInt("BENCH_ROWS", 65536);
    const int iterations = envInt("BENCH_ITERS", 200);
    const char *mode = std::getenv("OMNI_SUBOP_AURON_KERNEL");
    const OmniSubOpAuronColumnSpec specs[1] = {{OMNI_SUBOP_AURON_STRING32, 0}};

    for (const Dataset &dataset : datasets) {
        if (only != nullptr && std::strcmp(only, dataset.name) != 0) {
            continue;
        }
        const Batch batch = makeBatch(dataset, numRows);
        OmniSubOpAuronColumn out[1];
        double best = 1e30;
        for (int i = 0; i < iterations + 1; ++i) {
            const auto start = std::chrono::steady_clock::now();
            const int32_t status =
                    omni_subop_auron_extract_keys(
                            batch.rows.data(), batch.row_lengths.data(), numRows, specs, 1, 0, out);
            const double micros =
                    std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
            if (status != OMNI_SUBOP_OK) {
                std::fprintf(stderr, "adapter failed with status %d\n", status);
                return 1;
            }
            if (i > 0) {
                best = std::min(best, micros);
            }
            std::free(out[0].values);
            std::free(out[0].offsets);
            std::free(out[0].nulls);
        }
        std::printf("%-8s path=%-6s rows=%d best %8.2f us\n", dataset.name, mode != nullptr ? mode : "auto",
                    numRows, best);
    }
    return 0;
}
