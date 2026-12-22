#include "kernel/Md5Context.h"
#include "kernel/Md5Core.h"
#include "kernel/md5_batch.h"
#include "kernel/md5_concat_ws.h"

#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
#include <isa-l_crypto/md5_mb.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

std::atomic<uint64_t> allocationCalls{0};
std::atomic<uint64_t> allocationBytes{0};
std::atomic<int64_t> liveBytes{0};
std::atomic<int64_t> peakBytes{0};

void resetAllocations() {
    allocationCalls = 0;
    allocationBytes = 0;
    liveBytes = 0;
    peakBytes = 0;
}

void accountAllocation(size_t size) {
    ++allocationCalls;
    allocationBytes += size;
    const int64_t live = liveBytes += static_cast<int64_t>(size);
    int64_t peak = peakBytes.load(std::memory_order_relaxed);
    while (live > peak &&
           !peakBytes.compare_exchange_weak(
               peak, live, std::memory_order_relaxed)) {
    }
}

void accountFree(size_t size) {
    liveBytes -= static_cast<int64_t>(size);
}

struct AllocationHeader {
    size_t size;
    void* raw;
};

void* allocateTracked(size_t size) {
    const size_t total =
        size + sizeof(AllocationHeader) + alignof(std::max_align_t);
    void* raw = std::malloc(total);
    if (raw == nullptr) {
        throw std::bad_alloc();
    }
    const auto start = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t payload =
        (start + sizeof(AllocationHeader) + alignof(std::max_align_t) - 1) &
        ~(static_cast<uintptr_t>(alignof(std::max_align_t)) - 1);
    auto* header = reinterpret_cast<AllocationHeader*>(
        payload - sizeof(AllocationHeader));
    header->size = size;
    header->raw = raw;
    accountAllocation(size);
    return reinterpret_cast<void*>(payload);
}

void freeTracked(void* pointer) noexcept {
    if (pointer == nullptr) {
        return;
    }
    const auto payload = reinterpret_cast<uintptr_t>(pointer);
    auto* header = reinterpret_cast<AllocationHeader*>(
        payload - sizeof(AllocationHeader));
    accountFree(header->size);
    std::free(header->raw);
}

struct Value {
    std::string bytes;
    bool isNull = false;
};

struct InputContext {
    const std::vector<Value>* values = nullptr;
};

int32_t getInput(void* opaque, int32_t sourceRow, OmniSubOpMd5Input* out) {
    const auto& context = *static_cast<InputContext*>(opaque);
    if (sourceRow < 0 ||
        static_cast<size_t>(sourceRow) >= context.values->size()) {
        return -1;
    }
    const auto& value = (*context.values)[static_cast<size_t>(sourceRow)];
    out->data = value.isNull
        ? nullptr
        : reinterpret_cast<const uint8_t*>(value.bytes.data());
    out->size = value.isNull ? 0 : value.bytes.size();
    out->is_null = value.isNull ? 1 : 0;
    return 0;
}

int32_t getInputRun(
    void* opaque,
    const int32_t* sourceRows,
    int32_t count,
    OmniSubOpMd5Input* out) {
    for (int32_t i = 0; i < count; ++i) {
        if (getInput(opaque, sourceRows[i], out + i) != 0) {
            return -1;
        }
    }
    return 0;
}

OmniSubOpMd5InputAccessor makeAccessor(InputContext& context) {
    OmniSubOpMd5InputAccessor accessor{};
    accessor.ctx = &context;
    accessor.get = &getInput;
    accessor.get_run = &getInputRun;
    return accessor;
}

struct SinkContext {
    char* buffer = nullptr;
    int32_t rows = 0;
};

char* reserveHex(void* opaque, int32_t nonNullRows) {
    auto& context = *static_cast<SinkContext*>(opaque);
    return nonNullRows == 0 ? context.buffer : context.buffer;
}

int32_t commitRows(
    void*,
    const OmniSubOpMd5OutputRow*,
    int32_t) {
    return 0;
}

int32_t finishRows(void*) {
    return 0;
}

OmniSubOpMd5OutputSink makeSink(SinkContext& context) {
    OmniSubOpMd5OutputSink sink{};
    sink.ctx = &context;
    sink.reserve_hex = &reserveHex;
    sink.commit_rows = &commitRows;
    sink.finish = &finishRows;
    return sink;
}

struct Scenario {
    std::string name;
    std::vector<Value> values;
    std::string lengthLabel;
    bool mixedBuckets = false;
};

Scenario makeScenario(
    const std::string& name,
    int32_t rows,
    const std::vector<size_t>& lengths,
    bool mixed) {
    Scenario scenario;
    scenario.name = name;
    scenario.mixedBuckets = mixed;
    scenario.values.reserve(static_cast<size_t>(rows));
    for (int32_t row = 0; row < rows; ++row) {
        const size_t length =
            lengths[static_cast<size_t>(row) % lengths.size()];
        Value value;
        value.bytes.assign(length, static_cast<char>('a' + (row % 26)));
        value.isNull = (row % 11) == 4;
        scenario.values.push_back(std::move(value));
    }
    if (lengths.size() == 1) {
        scenario.lengthLabel = std::to_string(lengths.front());
    } else {
        scenario.lengthLabel = "mixed";
    }
    return scenario;
}

int32_t nonNullCount(const Scenario& scenario) {
    int32_t count = 0;
    for (const auto& value : scenario.values) {
        if (!value.isNull) {
            ++count;
        }
    }
    return count;
}

size_t md5RowCount(const Scenario& scenario) {
    return static_cast<size_t>(nonNullCount(scenario));
}

void scalarTarget(
    const Scenario& scenario,
    char* output) {
    omni::subop::md5::Md5Context context;
    int32_t hexIndex = 0;
    for (const auto& value : scenario.values) {
        if (value.isNull) {
            continue;
        }
        context.Reset();
        context.Update(
            reinterpret_cast<const uint8_t*>(value.bytes.data()),
            value.bytes.size());
        context.FinishHex(output + static_cast<size_t>(hexIndex++) * 32U);
    }
}

#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
bool frozenInlineSource(
    const Scenario& scenario,
    char* output) {
    std::array<std::vector<int32_t>, 4> buckets;
    std::vector<int32_t> scalar;
    int32_t hexIndex = 0;
    std::vector<int32_t> hexIndices(scenario.values.size(), -1);
    for (size_t row = 0; row < scenario.values.size(); ++row) {
        if (scenario.values[row].isNull) {
            continue;
        }
        hexIndices[row] = hexIndex++;
        const size_t length = scenario.values[row].bytes.size();
        if (length <= 55) {
            scalar.push_back(static_cast<int32_t>(row));
        } else if (length <= 119) {
            buckets[0].push_back(static_cast<int32_t>(row));
        } else if (length <= 183) {
            buckets[1].push_back(static_cast<int32_t>(row));
        } else if (length <= 247) {
            buckets[2].push_back(static_cast<int32_t>(row));
        } else {
            buckets[3].push_back(static_cast<int32_t>(row));
        }
    }

    omni::subop::md5::Md5Context scalarContext;
    for (const int32_t row : scalar) {
        const auto& value = scenario.values[static_cast<size_t>(row)];
        scalarContext.Reset();
        scalarContext.Update(
            reinterpret_cast<const uint8_t*>(value.bytes.data()),
            value.bytes.size());
        scalarContext.FinishHex(
            output + static_cast<size_t>(hexIndices[row]) * 32U);
    }

    ISAL_MD5_HASH_CTX_MGR manager;
    if (isal_md5_ctx_mgr_init(&manager) != 0) {
        return false;
    }
    std::array<ISAL_MD5_HASH_CTX, 64> storage{};
    std::array<ISAL_MD5_HASH_CTX*, 64> freeContexts{};
    size_t freeCount = freeContexts.size();
    for (size_t i = 0; i < freeContexts.size(); ++i) {
        freeContexts[i] = &storage[i];
    }
    size_t completed = 0;
    size_t total = 0;
    for (const auto& bucket : buckets) {
        total += bucket.size();
    }
    std::vector<int32_t> allRows;
    for (const auto& bucket : buckets) {
        allRows.insert(allRows.end(), bucket.begin(), bucket.end());
    }
    auto process = [&](ISAL_MD5_HASH_CTX* context) {
        if (context == nullptr) {
            return true;
        }
        const size_t dense =
            reinterpret_cast<uintptr_t>(context->user_data);
        if (dense >= total) {
            return false;
        }
        const auto* digest =
            reinterpret_cast<const uint8_t*>(context->job.result_digest);
        omni::subop::md5::Md5Context::DigestToHex(
            digest,
            output +
                static_cast<size_t>(
                    hexIndices[allRows[dense]]) *
                    32U);
        ++completed;
        freeContexts[freeCount++] = context;
        return true;
    };

    for (size_t i = 0; i < allRows.size(); ++i) {
        if (freeCount == 0) {
            ISAL_MD5_HASH_CTX* forced = nullptr;
            if (isal_md5_ctx_mgr_flush(&manager, &forced) != 0 ||
                !process(forced) || forced == nullptr) {
                return false;
            }
        }
        ISAL_MD5_HASH_CTX* context = freeContexts[--freeCount];
        const auto& value =
            scenario.values[static_cast<size_t>(allRows[i])];
        isal_hash_ctx_init(context);
        context->user_data = reinterpret_cast<void*>(
            static_cast<uintptr_t>(i));
        ISAL_MD5_HASH_CTX* completedContext = nullptr;
        if (isal_md5_ctx_mgr_submit(
                &manager,
                context,
                &completedContext,
                value.bytes.data(),
                static_cast<uint32_t>(value.bytes.size()),
                ISAL_HASH_ENTIRE) != 0 ||
            !process(completedContext)) {
            return false;
        }
    }
    ISAL_MD5_HASH_CTX* flushed = nullptr;
    do {
        if (isal_md5_ctx_mgr_flush(&manager, &flushed) != 0 ||
            !process(flushed)) {
            return false;
        }
    } while (flushed != nullptr);
    return completed == total;
}
#endif

int32_t subopCall(
    const Scenario& scenario,
    char* output,
    bool useCAbi) {
    InputContext input{&scenario.values};
    SinkContext sink{output, static_cast<int32_t>(scenario.values.size())};
    std::vector<int32_t> rows(scenario.values.size());
    for (size_t i = 0; i < rows.size(); ++i) {
        rows[i] = static_cast<int32_t>(i);
    }
    OmniSubOpMd5BatchArgs args{};
    args.num_rows = static_cast<int32_t>(rows.size());
    args.min_multibuffer_rows = 8;
    args.row_map.source_rows = rows.empty() ? nullptr : rows.data();
    args.row_map.result_rows = rows.empty() ? nullptr : rows.data();
    args.input = makeAccessor(input);
    args.output = makeSink(sink);
    if (useCAbi) {
        return omni_subop_md5_batch(&args);
    }
    return omni::subop::md5::detail::runMd5Batch(&args);
}

struct FusedScenario {
    std::string name;
    bool constantSeparator = false;
    std::vector<Value> separators;
    std::vector<std::vector<Value>> dataArgs;
    int32_t activeRows = 0;
};

FusedScenario makeFusedScenario(
    const std::string& name,
    int32_t rows,
    int32_t argCount,
    bool constantSeparator) {
    FusedScenario scenario;
    scenario.name = name;
    scenario.constantSeparator = constantSeparator;
    scenario.separators.resize(
        constantSeparator ? 1 : static_cast<size_t>(rows));
    for (auto& separator : scenario.separators) {
        separator.bytes = ",";
    }
    scenario.dataArgs.resize(static_cast<size_t>(argCount));
    for (int32_t arg = 0; arg < argCount; ++arg) {
        auto& values = scenario.dataArgs[static_cast<size_t>(arg)];
        values.resize(static_cast<size_t>(rows));
        for (int32_t row = 0; row < rows; ++row) {
            auto& value = values[static_cast<size_t>(row)];
            value.isNull = ((row + arg) % 7) == 0;
            if (value.isNull) {
                value.bytes.clear();
            } else if (((row + arg) % 5) == 0) {
                value.bytes.clear();
            } else {
                value.bytes.assign(
                    static_cast<size_t>((row + arg) % 32) + 1,
                    static_cast<char>('a' + arg));
            }
        }
    }
    for (int32_t row = 0; row < rows; ++row) {
        if (constantSeparator || !scenario.separators[row].isNull) {
            ++scenario.activeRows;
        }
    }
    return scenario;
}

void streamingFused(
    const FusedScenario& scenario,
    char* output) {
    omni::subop::md5::Md5Context context;
    int32_t hexIndex = 0;
    const int32_t rows = static_cast<int32_t>(
        scenario.dataArgs.empty()
            ? (scenario.constantSeparator ? 1 : scenario.separators.size())
            : scenario.dataArgs[0].size());
    for (int32_t row = 0; row < rows; ++row) {
        const auto& separator = scenario.constantSeparator
            ? scenario.separators[0]
            : scenario.separators[static_cast<size_t>(row)];
        if (separator.isNull) {
            continue;
        }
        context.Reset();
        bool hasValue = false;
        for (const auto& data : scenario.dataArgs) {
            const auto& value = data[static_cast<size_t>(row)];
            if (value.isNull) {
                continue;
            }
            if (hasValue) {
                context.Update(
                    reinterpret_cast<const uint8_t*>(separator.bytes.data()),
                    separator.bytes.size());
            }
            context.Update(
                reinterpret_cast<const uint8_t*>(value.bytes.data()),
                value.bytes.size());
            hasValue = true;
        }
        context.FinishHex(
            output + static_cast<size_t>(hexIndex++) * 32U);
    }
}

void materializedFused(
    const FusedScenario& scenario,
    char* output) {
    omni::subop::md5::Md5Context context;
    int32_t hexIndex = 0;
    const int32_t rows = static_cast<int32_t>(scenario.dataArgs[0].size());
    for (int32_t row = 0; row < rows; ++row) {
        const auto& separator = scenario.constantSeparator
            ? scenario.separators[0]
            : scenario.separators[static_cast<size_t>(row)];
        if (separator.isNull) {
            continue;
        }
        std::string materialized;
        bool hasValue = false;
        for (const auto& data : scenario.dataArgs) {
            const auto& value = data[static_cast<size_t>(row)];
            if (value.isNull) {
                continue;
            }
            if (hasValue) {
                materialized.append(separator.bytes);
            }
            materialized.append(value.bytes);
            hasValue = true;
        }
        context.Reset();
        context.Update(
            reinterpret_cast<const uint8_t*>(materialized.data()),
            materialized.size());
        context.FinishHex(
            output + static_cast<size_t>(hexIndex++) * 32U);
    }
}

int32_t fusedSubopCall(
    const FusedScenario& scenario,
    char* output,
    bool useCAbi) {
    InputContext separatorInput{&scenario.separators};
    std::vector<InputContext> dataContexts;
    dataContexts.reserve(scenario.dataArgs.size());
    for (const auto& data : scenario.dataArgs) {
        dataContexts.push_back(InputContext{&data});
    }
    std::vector<OmniSubOpMd5InputAccessor> dataAccessors;
    dataAccessors.reserve(dataContexts.size());
    for (auto& context : dataContexts) {
        dataAccessors.push_back(makeAccessor(context));
    }
    SinkContext sink{
        output,
        static_cast<int32_t>(scenario.dataArgs[0].size())};
    OmniSubOpMd5ConcatWsArgs args{};
    args.num_rows = static_cast<int32_t>(scenario.dataArgs[0].size());
    args.separator_is_constant = scenario.constantSeparator ? 1 : 0;
    args.separator = makeAccessor(separatorInput);
    args.num_data_args = static_cast<uint32_t>(dataAccessors.size());
    args.data_args =
        dataAccessors.empty() ? nullptr : dataAccessors.data();
    args.output = makeSink(sink);
    if (useCAbi) {
        return omni_subop_md5_concat_ws_batch(&args);
    }
    return omni::subop::md5::detail::runMd5ConcatWs(&args);
}

uint64_t checksum(const char* output, size_t bytes) {
    uint64_t hash = 1469598103934665603ULL;
    for (size_t i = 0; i < bytes; ++i) {
        hash ^= static_cast<unsigned char>(output[i]);
        hash *= 1099511628211ULL;
    }
    return hash;
}

struct Metrics {
    uint64_t allocations = 0;
    uint64_t allocatedBytes = 0;
    int64_t peakBytes = 0;
};

template <typename Fn>
Metrics runRepresentative(Fn&& fn) {
    resetAllocations();
    fn();
    return Metrics{
        allocationCalls.load(),
        allocationBytes.load(),
        peakBytes.load()};
}

struct Sample {
    int iteration;
    uint64_t elapsedNs;
    Metrics metrics;
    uint64_t outputChecksum;
};

template <typename Fn>
std::vector<Sample> measure(
    Fn&& fn,
    int repetitions,
    size_t outputBytes) {
    for (int i = 0; i < 2; ++i) {
        resetAllocations();
        fn();
        (void)checksum(nullptr, 0);
    }

    std::vector<Sample> samples;
    samples.reserve(7);
    for (int iteration = 0; iteration < 7; ++iteration) {
        resetAllocations();
        const auto start = std::chrono::steady_clock::now();
        for (int repeat = 0; repeat < repetitions; ++repeat) {
            fn();
        }
        const auto end = std::chrono::steady_clock::now();
        const uint64_t elapsed =
            static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    end - start)
                    .count());
        samples.push_back(
            Sample{
                iteration,
                elapsed,
                Metrics{
                    allocationCalls.load(),
                    allocationBytes.load(),
                    peakBytes.load()},
                0});
        (void)outputBytes;
    }
    return samples;
}

void printHeader() {
    std::cout
        << "path,scenario,batch_rows,length,mixed_buckets,null_rows,"
        << "iteration,repeat_count,elapsed_ns,alloc_calls,alloc_bytes,peak_bytes,"
        << "checksum\n";
}

void printSamples(
    const std::string& path,
    const Scenario& scenario,
    const std::vector<Sample>& samples,
    uint64_t outputChecksum,
    int repetitions) {
    int32_t nullRows = 0;
    for (const auto& value : scenario.values) {
        nullRows += value.isNull ? 1 : 0;
    }
    for (const auto& sample : samples) {
        std::cout
            << path << ','
            << scenario.name << ','
            << scenario.values.size() << ','
            << scenario.lengthLabel << ','
            << (scenario.mixedBuckets ? 1 : 0) << ','
            << nullRows << ','
            << sample.iteration << ','
            << repetitions << ','
            << sample.elapsedNs << ','
            << sample.metrics.allocations << ','
            << sample.metrics.allocatedBytes << ','
            << sample.metrics.peakBytes << ','
            << outputChecksum << '\n';
    }
}

void printFusedSamples(
    const std::string& path,
    const FusedScenario& scenario,
    const std::vector<Sample>& samples,
    uint64_t outputChecksum,
    int repetitions) {
    const int32_t rows =
        static_cast<int32_t>(scenario.dataArgs[0].size());
    const int32_t nullSeparators = rows - scenario.activeRows;
    for (const auto& sample : samples) {
        std::cout
            << path << ','
            << scenario.name << ','
            << rows << ','
            << "mixed" << ','
            << 0 << ','
            << nullSeparators << ','
            << sample.iteration << ','
            << repetitions << ','
            << sample.elapsedNs << ','
            << sample.metrics.allocations << ','
            << sample.metrics.allocatedBytes << ','
            << sample.metrics.peakBytes << ','
            << outputChecksum << '\n';
    }
}

int repetitionsFor(size_t rows) {
    if (rows <= 1) {
        return 2000;
    }
    if (rows <= 8) {
        return 1000;
    }
    if (rows <= 64) {
        return 300;
    }
    return 40;
}

} // namespace

void* operator new(size_t size) {
    return allocateTracked(size);
}

void operator delete(void* pointer) noexcept {
    freeTracked(pointer);
}

void operator delete(void* pointer, size_t) noexcept {
    freeTracked(pointer);
}

void* operator new[](size_t size) {
    return allocateTracked(size);
}

void operator delete[](void* pointer) noexcept {
    freeTracked(pointer);
}

void operator delete[](void* pointer, size_t) noexcept {
    freeTracked(pointer);
}

int main() {
    printHeader();

    std::vector<Scenario> scenarios;
    const std::vector<size_t> ordinaryLengths{17, 55, 56, 120, 256};
    for (const size_t length : ordinaryLengths) {
        for (const int32_t batch : {1, 8, 64, 1024}) {
            scenarios.push_back(
                makeScenario(
                    "ordinary_" + std::to_string(batch) + "_" +
                        std::to_string(length),
                    batch,
                    {length},
                    false));
        }
    }
    scenarios.push_back(
        makeScenario(
            "ordinary_mixed_1024",
            1024,
            {17, 55, 56, 120, 184, 256},
            true));

    for (const auto& scenario : scenarios) {
        const size_t outputBytes = md5RowCount(scenario) * 32U;
        std::vector<char> output(outputBytes, '\0');
        const int repetitions =
            repetitionsFor(scenario.values.size());

        scalarTarget(scenario, output.data());
        const uint64_t expected = checksum(output.data(), outputBytes);

#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
        std::fill(output.begin(), output.end(), '\0');
        if (!frozenInlineSource(scenario, output.data())) {
            std::cerr << "frozen source failed\n";
            return 1;
        }
        if (checksum(output.data(), outputBytes) != expected) {
            std::cerr << "frozen source mismatch\n";
            return 2;
        }
        auto sourceSamples = measure(
            [&]() { frozenInlineSource(scenario, output.data()); },
            repetitions,
            outputBytes);
        printSamples(
            "frozen_inline_source",
            scenario,
            sourceSamples,
            expected,
            repetitions);
#endif

        auto inlineSamples = measure(
            [&]() { subopCall(scenario, output.data(), false); },
            repetitions,
            outputBytes);
        printSamples(
            "subop_inline_v1",
            scenario,
            inlineSamples,
            expected,
            repetitions);

        auto cAbiSamples = measure(
            [&]() { subopCall(scenario, output.data(), true); },
            repetitions,
            outputBytes);
        printSamples(
            "subop_c_abi_v1",
            scenario,
            cAbiSamples,
            expected,
            repetitions);

        auto scalarSamples = measure(
            [&]() { scalarTarget(scenario, output.data()); },
            repetitions,
            outputBytes);
        printSamples(
            "scalar_target",
            scenario,
            scalarSamples,
            expected,
            repetitions);
    }

    std::vector<FusedScenario> fusedScenarios;
    for (const int32_t batch : {1, 8, 64, 1024}) {
        fusedScenarios.push_back(
            makeFusedScenario(
                "fused_" + std::to_string(batch) +
                    "_a4_constant",
                batch,
                4,
                true));
    }
    fusedScenarios.push_back(
        makeFusedScenario("fused_64_a1_dynamic", 64, 1, false));
    fusedScenarios.push_back(
        makeFusedScenario("fused_64_a8_dynamic", 64, 8, false));

    for (const auto& scenario : fusedScenarios) {
        const size_t outputBytes =
            static_cast<size_t>(scenario.activeRows) * 32U;
        std::vector<char> output(outputBytes, '\0');
        const int32_t rows =
            static_cast<int32_t>(scenario.dataArgs[0].size());
        const int repetitions = repetitionsFor(
            static_cast<size_t>(rows));

        streamingFused(scenario, output.data());
        const uint64_t expected = checksum(output.data(), outputBytes);
        std::fill(output.begin(), output.end(), '\0');
        materializedFused(scenario, output.data());
        if (checksum(output.data(), outputBytes) != expected) {
            std::cerr << "materialized fused mismatch\n";
            return 3;
        }

        auto sourceSamples = measure(
            [&]() { streamingFused(scenario, output.data()); },
            repetitions,
            outputBytes);
        printFusedSamples(
            "fused_source_stream_frozen",
            scenario,
            sourceSamples,
            expected,
            repetitions);

        auto inlineSamples = measure(
            [&]() { fusedSubopCall(scenario, output.data(), false); },
            repetitions,
            outputBytes);
        printFusedSamples(
            "fused_subop_inline_v1",
            scenario,
            inlineSamples,
            expected,
            repetitions);

        auto cAbiSamples = measure(
            [&]() { fusedSubopCall(scenario, output.data(), true); },
            repetitions,
            outputBytes);
        printFusedSamples(
            "fused_subop_c_abi_v1",
            scenario,
            cAbiSamples,
            expected,
            repetitions);

        auto materializedSamples = measure(
            [&]() { materializedFused(scenario, output.data()); },
            repetitions,
            outputBytes);
        printFusedSamples(
            "fused_materialized_scalar",
            scenario,
            materializedSamples,
            expected,
            repetitions);
    }
    return 0;
}
