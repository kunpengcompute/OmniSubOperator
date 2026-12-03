#include "kernel/Md5Context.h"
#include "kernel/Md5Core.h"
#include "kernel/md5_batch.h"
#include "kernel/md5_concat_ws.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using omni::subop::md5::detail::Md5ExecutionStats;
using omni::subop::md5::detail::Md5TestOptions;

#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
constexpr bool kHasIsal = true;
#else
constexpr bool kHasIsal = false;
#endif

constexpr const char* kAbc =
    "900150983cd24fb0d6963f7d28e17f72";
constexpr const char* kEmpty =
    "d41d8cd98f00b204e9800998ecf8427e";
constexpr const char* kACommaB =
    "b345e1dc09f20fdefdea469f09167892";
constexpr const char* kACommaEmpty =
    "3ded2184a3e467984dba5788f82cc430";
constexpr const char* kComma =
    "c0cb5f0fcf239ab3d9c1fcd31fff1efc";
constexpr const char* kAb =
    "187ef4436122d1cc2f40dc2b92f0eba0";

struct Value {
    std::string bytes;
    bool isNull = false;
};

Value nullValue() {
    return Value{"", true};
}

Value bytesValue(std::string value) {
    return Value{std::move(value), false};
}

struct InputContext {
    const std::vector<Value>* values = nullptr;
    int32_t getCalls = 0;
    int32_t getRunCalls = 0;
    int32_t maxRun = 0;
    int32_t failAtRunSlot = -1;
    bool failGet = false;
    bool invalidData = false;
    bool provideGetRun = true;
};

int32_t getInput(
    void* opaque,
    int32_t sourceRow,
    OmniSubOpMd5Input* out) {
    auto& context = *static_cast<InputContext*>(opaque);
    ++context.getCalls;
    if (context.failGet || sourceRow < 0 ||
        static_cast<size_t>(sourceRow) >= context.values->size()) {
        return -2;
    }
    const Value& value = (*context.values)[static_cast<size_t>(sourceRow)];
    out->data = value.isNull
        ? nullptr
        : reinterpret_cast<const uint8_t*>(value.bytes.data());
    out->size = value.isNull ? 0 : value.bytes.size();
    out->is_null = value.isNull ? 1 : 0;
    if (context.invalidData && !value.isNull) {
        out->data = nullptr;
        out->size = 1;
    }
    return 0;
}

int32_t getInputRun(
    void* opaque,
    const int32_t* sourceRows,
    int32_t count,
    OmniSubOpMd5Input* out) {
    auto& context = *static_cast<InputContext*>(opaque);
    ++context.getRunCalls;
    context.maxRun = std::max(context.maxRun, count);
    for (int32_t i = 0; i < count; ++i) {
        if (context.failAtRunSlot >= 0 && i >= context.failAtRunSlot) {
            return -3;
        }
        if (getInput(opaque, sourceRows[i], out + i) != 0) {
            return -2;
        }
    }
    return 0;
}

OmniSubOpMd5InputAccessor makeAccessor(InputContext& context) {
    OmniSubOpMd5InputAccessor accessor{};
    accessor.ctx = &context;
    accessor.get = &getInput;
    accessor.get_run = context.provideGetRun ? &getInputRun : nullptr;
    return accessor;
}

struct SinkContext {
    std::vector<char> buffer;
    char* reserveBase = nullptr;
    std::vector<std::optional<std::string>> outputs;
    std::vector<std::string> events;
    std::vector<size_t> hexOffsets;
    int32_t reserveCalls = 0;
    int32_t commitCalls = 0;
    int32_t finishCalls = 0;
    int32_t rowsWrittenBeforeFailure = 0;
    bool failReserve = false;
    bool failCommit = false;
    bool failFinish = false;
    int32_t failAfterWrites = -1;
    bool commitSorted = true;
    int32_t lastResult = -1;
};

char* reserveHex(void* opaque, int32_t nonNullRows) {
    auto& context = *static_cast<SinkContext*>(opaque);
    ++context.reserveCalls;
    context.events.push_back("reserve");
    if (context.failReserve || nonNullRows < 0) {
        return nullptr;
    }
    context.buffer.assign(
        static_cast<size_t>(nonNullRows) * 32U,
        '\0');
    context.reserveBase = context.buffer.empty() ? nullptr : context.buffer.data();
    return context.reserveBase;
}

int32_t commitRows(
    void* opaque,
    const OmniSubOpMd5OutputRow* rows,
    int32_t numRows) {
    auto& context = *static_cast<SinkContext*>(opaque);
    ++context.commitCalls;
    context.events.push_back("commit");
    if (context.failCommit && context.failAfterWrites == 0) {
        return -1;
    }
    for (int32_t i = 0; i < numRows; ++i) {
        const auto& row = rows[i];
        if (row.result_row <= context.lastResult) {
            context.commitSorted = false;
        }
        context.lastResult = row.result_row;
        if (static_cast<size_t>(row.result_row) >= context.outputs.size()) {
            context.outputs.resize(
                static_cast<size_t>(row.result_row) + 1);
        }
        if (row.is_null != 0) {
            context.outputs[static_cast<size_t>(row.result_row)] =
                std::nullopt;
        } else {
            if (row.hex == nullptr || context.reserveBase == nullptr) {
                return -1;
            }
            context.hexOffsets.push_back(
                static_cast<size_t>(row.hex - context.reserveBase));
            context.outputs[static_cast<size_t>(row.result_row)] =
                std::string(row.hex, 32);
        }
        ++context.rowsWrittenBeforeFailure;
        if (context.failCommit &&
            context.failAfterWrites >= 0 &&
            context.rowsWrittenBeforeFailure >= context.failAfterWrites) {
            return -1;
        }
    }
    return 0;
}

int32_t finishRows(void* opaque) {
    auto& context = *static_cast<SinkContext*>(opaque);
    ++context.finishCalls;
    context.events.push_back("finish");
    return context.failFinish ? -1 : 0;
}

OmniSubOpMd5OutputSink makeSink(SinkContext& context) {
    OmniSubOpMd5OutputSink sink{};
    sink.ctx = &context;
    sink.reserve_hex = &reserveHex;
    sink.commit_rows = &commitRows;
    sink.finish = &finishRows;
    return sink;
}

struct BatchRun {
    int32_t rc = 0;
    SinkContext sink;
    InputContext input;
    Md5ExecutionStats stats;
};

BatchRun runBatch(
    const std::vector<Value>& values,
    const std::vector<int32_t>& sourceRows = {},
    const std::vector<int32_t>& resultRows = {},
    uint32_t minRows = 0,
    Md5TestOptions options = {},
    int32_t resultBase = 0,
    size_t outputSlots = 32) {
    BatchRun result;
    result.input.values = &values;
    result.sink.outputs.resize(outputSlots);
    options.stats = &result.stats;
    auto accessor = makeAccessor(result.input);

    OmniSubOpMd5RowMap rowMap{};
    rowMap.source_rows = sourceRows.empty() ? nullptr : sourceRows.data();
    rowMap.result_rows = resultRows.empty() ? nullptr : resultRows.data();
    rowMap.result_base = resultBase;

    OmniSubOpMd5BatchArgs args{};
    args.num_rows = static_cast<int32_t>(
        sourceRows.empty() ? values.size() : sourceRows.size());
    args.min_multibuffer_rows = minRows;
    args.row_map = rowMap;
    args.input = accessor;
    args.output = makeSink(result.sink);

    result.rc =
        omni::subop::md5::detail::runMd5Batch(&args, options);
    return result;
}

struct StreamingInputContext {
    const std::vector<Value>* values = nullptr;
    std::string current;
    int32_t getCalls = 0;
    int32_t getRunCalls = 0;
};

int32_t getStreamingInput(
    void* opaque,
    int32_t sourceRow,
    OmniSubOpMd5Input* out) {
    auto& context = *static_cast<StreamingInputContext*>(opaque);
    ++context.getCalls;
    if (sourceRow < 0 ||
        static_cast<size_t>(sourceRow) >= context.values->size()) {
        return -1;
    }
    const auto& value = (*context.values)[static_cast<size_t>(sourceRow)];
    if (value.isNull) {
        out->data = nullptr;
        out->size = 0;
        out->is_null = 1;
        return 0;
    }
    context.current = value.bytes;
    out->data =
        reinterpret_cast<const uint8_t*>(context.current.data());
    out->size = context.current.size();
    out->is_null = 0;
    return 0;
}

OmniSubOpMd5InputAccessor makeStreamingAccessor(
    StreamingInputContext& context) {
    OmniSubOpMd5InputAccessor accessor{};
    accessor.ctx = &context;
    accessor.get = &getStreamingInput;
    accessor.get_run = nullptr;
    return accessor;
}

struct FusedRun {
    int32_t rc = 0;
    SinkContext sink;
    InputContext separatorInput;
    std::vector<StreamingInputContext> dataInputs;
};

FusedRun runFused(
    const std::vector<Value>& separators,
    const std::vector<std::vector<Value>>& dataArgs,
    bool constantSeparator,
    const std::vector<int32_t>& sourceRows = {},
    const std::vector<int32_t>& resultRows = {}) {
    FusedRun result;
    result.sink.outputs.resize(32);
    result.separatorInput.values = &separators;
    result.dataInputs.resize(dataArgs.size());

    std::vector<OmniSubOpMd5InputAccessor> dataAccessors(dataArgs.size());
    for (size_t i = 0; i < dataArgs.size(); ++i) {
        result.dataInputs[i].values = &dataArgs[i];
        dataAccessors[i] = makeStreamingAccessor(result.dataInputs[i]);
    }

    OmniSubOpMd5RowMap rowMap{};
    rowMap.source_rows = sourceRows.empty() ? nullptr : sourceRows.data();
    rowMap.result_rows = resultRows.empty() ? nullptr : resultRows.data();

    OmniSubOpMd5ConcatWsArgs args{};
    args.num_rows = static_cast<int32_t>(separators.size());
    args.row_map = rowMap;
    args.separator_is_constant = constantSeparator ? 1 : 0;
    args.separator = makeAccessor(result.separatorInput);
    args.num_data_args = static_cast<uint32_t>(dataArgs.size());
    args.data_args = dataAccessors.empty() ? nullptr : dataAccessors.data();
    args.output = makeSink(result.sink);

    result.rc = omni_subop_md5_concat_ws_batch(&args);
    return result;
}

void testContext() {
    using omni::subop::md5::Md5Context;

    Md5Context context;
    context.Update(reinterpret_cast<const uint8_t*>("a"), 1);
    context.Update(reinterpret_cast<const uint8_t*>("bc"), 2);
    char hex[32];
    context.FinishHex(hex);
    CHECK(std::string(hex, sizeof(hex)) == kAbc);

    context.Reset();
    context.Update(nullptr, 0);
    context.FinishHex(hex);
    CHECK(std::string(hex, sizeof(hex)) == kEmpty);
}

void testOrdinaryBoundaries() {
    struct Golden {
        uint32_t length;
        const char* expected;
    };
    const std::vector<Golden> golden{
        {0, kEmpty},
        {1, "9dd4e461268c8034f5c8564e155c67a6"},
        {55, "04364420e25c512fd958a70738aa8f72"},
        {56, "668a72d5ba17f08e62dabcafad6db14b"},
        {119, "ab347a5f68c8a443cfcddc633f12c24f"},
        {120, "fb98667f98096de92620b64f46e1c5b5"},
        {183, "f5b8d6a7b4d7200a499f3a3035dedc94"},
        {184, "a473eda9461f29a9a3f7729f5e29dd2f"},
        {247, "1d428f97b365e13cfdd732792dbd7b2a"},
        {248, "6ea7a10266e1ebccc64da3356d547b15"},
    };

    std::vector<Value> values;
    for (const auto& item : golden) {
        values.push_back(bytesValue(std::string(item.length, 'x')));
    }
    values.insert(values.begin() + 3, nullValue());
    values.push_back(bytesValue(std::string{
        '\0',
        static_cast<char>(0xff),
        static_cast<char>(0x80),
        'A'}));

    const auto result = runBatch(values);
    CHECK(result.rc == OMNI_SUBOP_OK);
    CHECK(result.sink.reserveCalls == 1);
    CHECK(result.sink.commitCalls == 1);
    CHECK(result.sink.finishCalls == 1);
    CHECK(result.sink.commitSorted);
    CHECK(!result.sink.outputs[3].has_value());

    size_t goldenIndex = 0;
    for (size_t row = 0; row < values.size(); ++row) {
        if (row == 3) {
            continue;
        }
        if (goldenIndex < golden.size()) {
            CHECK(
                result.sink.outputs[row].has_value() &&
                *result.sink.outputs[row] == golden[goldenIndex].expected);
        }
        ++goldenIndex;
    }
    CHECK(
        result.sink.outputs[values.size() - 1] ==
        std::optional<std::string>(
            "f18b726f4fc449cfd32cbe8e92bceb40"));
}

void testCompactOutputLayout() {
    const std::vector<Value> values{
        bytesValue("a"), nullValue(), bytesValue("b")};
    const auto result = runBatch(values);
    CHECK(result.rc == OMNI_SUBOP_OK);
    CHECK(result.sink.hexOffsets == std::vector<size_t>({0, 32}));
    CHECK(result.sink.buffer.size() == 64);
    CHECK(
        result.sink.events ==
        std::vector<std::string>({"reserve", "commit", "finish"}));
}

void testSparseRowsAndRuns() {
    std::vector<Value> values;
    for (int32_t row = 0; row < 130; ++row) {
        values.push_back(bytesValue(
            row % 2 == 0 ? "a" : std::string(128, 'x')));
    }
    std::vector<int32_t> sourceRows;
    std::vector<int32_t> resultRows;
    for (int32_t i = 0; i < 65; ++i) {
        sourceRows.push_back(129 - i);
        resultRows.push_back(i * 3 + 2);
    }

    const auto result =
        runBatch(values, sourceRows, resultRows, 8);
    CHECK(result.rc == OMNI_SUBOP_OK);
    CHECK(result.input.getRunCalls == 2);
    CHECK(result.input.maxRun == 64);
    CHECK(
        result.sink.outputs[2] ==
        std::optional<std::string>(
            "d69cb61a6ee87200676eb0d4b90edbcb"));
    CHECK(result.sink.commitSorted);
}

void testDuplicateSourceRows() {
    const std::vector<Value> values{
        bytesValue("ignored"),
        bytesValue("abc"),
        nullValue(),
        bytesValue(""),
    };
    const std::vector<int32_t> sourceRows{3, 1, 3, 2};
    const std::vector<int32_t> resultRows{2, 5, 9, 12};
    const auto result =
        runBatch(values, sourceRows, resultRows, 8);
    CHECK(result.rc == OMNI_SUBOP_OK);
    CHECK(result.sink.outputs[2] == std::optional<std::string>(kEmpty));
    CHECK(result.sink.outputs[5] == std::optional<std::string>(kAbc));
    CHECK(result.sink.outputs[9] == std::optional<std::string>(kEmpty));
    CHECK(!result.sink.outputs[12].has_value());
}

void testZeroAndAllNullContracts() {
    InputContext input;
    SinkContext sink;
    sink.outputs.resize(1);
    OmniSubOpMd5BatchArgs zeroArgs{};
    zeroArgs.output = makeSink(sink);
    CHECK(omni_subop_md5_batch(&zeroArgs) == OMNI_SUBOP_OK);
    CHECK(sink.reserveCalls == 0);
    CHECK(sink.commitCalls == 0);
    CHECK(sink.finishCalls == 1);

    sink = SinkContext{};
    sink.outputs.resize(4);
    const std::vector<Value> values{
        nullValue(), nullValue(), nullValue(), nullValue()};
    input.values = &values;
    OmniSubOpMd5BatchArgs nullArgs{};
    nullArgs.num_rows = 4;
    nullArgs.input = makeAccessor(input);
    nullArgs.output = makeSink(sink);
    CHECK(omni_subop_md5_batch(&nullArgs) == OMNI_SUBOP_OK);
    CHECK(sink.reserveCalls == 0);
    CHECK(sink.commitCalls == 1);
    CHECK(sink.finishCalls == 1);
    for (const auto& value : sink.outputs) {
        CHECK(!value.has_value());
    }
}

void testMappingAndCallbackFailures() {
    const std::vector<Value> values{
        bytesValue("a"), bytesValue("b")};

    {
        const std::vector<int32_t> sourceRows{-1, 0};
        const auto result = runBatch(values, sourceRows);
        CHECK(result.rc == OMNI_SUBOP_ERR_INVALID_ARG);
        CHECK(result.input.getCalls == 0);
    }
    {
        const std::vector<int32_t> resultRows{4, 4};
        const auto result = runBatch(values, {}, resultRows);
        CHECK(result.rc == OMNI_SUBOP_ERR_INVALID_ARG);
    }
    {
        const auto result = runBatch(
            values,
            {},
            {},
            0,
            {},
            std::numeric_limits<int32_t>::max());
        CHECK(result.rc == OMNI_SUBOP_ERR_INVALID_ARG);
    }

    InputContext input;
    input.values = &values;
    SinkContext sink;
    OmniSubOpMd5BatchArgs args{};
    args.num_rows = 2;
    args.input = makeAccessor(input);
    CHECK(
        omni_subop_md5_batch(&args) ==
        OMNI_SUBOP_ERR_SINK_UNSUPPORTED);

    args.input.get = nullptr;
    args.output = makeSink(sink);
    CHECK(
        omni_subop_md5_batch(&args) ==
        OMNI_SUBOP_ERR_INVALID_ARG);

    {
        InputContext badInput;
        badInput.values = &values;
        badInput.failGet = true;
        SinkContext badSink;
        OmniSubOpMd5BatchArgs badArgs{};
        badArgs.num_rows = 2;
        badArgs.input = makeAccessor(badInput);
        badArgs.output = makeSink(badSink);
        CHECK(
            omni_subop_md5_batch(&badArgs) ==
            OMNI_SUBOP_ERR_ACCESSOR);
        CHECK(badSink.commitCalls == 0);
    }

    {
        InputContext badRun;
        badRun.values = &values;
        badRun.failAtRunSlot = 1;
        SinkContext badSink;
        OmniSubOpMd5BatchArgs badArgs{};
        badArgs.num_rows = 2;
        badArgs.input = makeAccessor(badRun);
        badArgs.output = makeSink(badSink);
        CHECK(
            omni_subop_md5_batch(&badArgs) ==
            OMNI_SUBOP_ERR_ACCESSOR);
    }

    {
        InputContext invalid;
        invalid.values = &values;
        invalid.invalidData = true;
        SinkContext badSink;
        OmniSubOpMd5BatchArgs badArgs{};
        badArgs.num_rows = 2;
        badArgs.input = makeAccessor(invalid);
        badArgs.output = makeSink(badSink);
        CHECK(
            omni_subop_md5_batch(&badArgs) ==
            OMNI_SUBOP_ERR_ACCESSOR);
    }
}

void testSinkHalfWriteFailures() {
    const std::vector<Value> values{
        bytesValue("a"), bytesValue("b")};

    {
        InputContext input;
        input.values = &values;
        SinkContext sink;
        sink.failReserve = true;
        OmniSubOpMd5BatchArgs args{};
        args.num_rows = 2;
        args.input = makeAccessor(input);
        args.output = makeSink(sink);
        CHECK(
            omni_subop_md5_batch(&args) ==
            OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
        CHECK(sink.events == std::vector<std::string>({"reserve"}));
    }

    {
        InputContext input;
        input.values = &values;
        SinkContext sink;
        sink.failCommit = true;
        sink.failAfterWrites = 1;
        OmniSubOpMd5BatchArgs args{};
        args.num_rows = 2;
        args.input = makeAccessor(input);
        args.output = makeSink(sink);
        CHECK(
            omni_subop_md5_batch(&args) ==
            OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
        CHECK(sink.rowsWrittenBeforeFailure == 1);
        CHECK(sink.finishCalls == 0);
    }

    {
        InputContext input;
        input.values = &values;
        SinkContext sink;
        sink.failFinish = true;
        OmniSubOpMd5BatchArgs args{};
        args.num_rows = 2;
        args.input = makeAccessor(input);
        args.output = makeSink(sink);
        CHECK(
            omni_subop_md5_batch(&args) ==
            OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
        CHECK(sink.commitCalls == 1);
        CHECK(sink.finishCalls == 1);
    }
}

void testBranchThresholdsAndSingleManager() {
    for (int32_t count : {7, 8, 9}) {
        std::vector<Value> values;
        for (int32_t i = 0; i < count; ++i) {
            values.push_back(bytesValue(std::string(128, 'x')));
        }
        const auto result = runBatch(values, {}, {}, 8);
        CHECK(result.rc == OMNI_SUBOP_OK);
        if (count < 8 || !kHasIsal) {
            CHECK(result.stats.scalarRows == count);
            CHECK(result.stats.multibufferRows == 0);
            CHECK(result.stats.managerInitCalls == 0);
        } else {
            CHECK(result.stats.scalarRows == 0);
            CHECK(result.stats.multibufferRows == count);
#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
            CHECK(result.stats.managerInitCalls == 1);
            CHECK(result.stats.submitCalls == count);
            CHECK(result.stats.completionCalls == count);
            CHECK(result.stats.flushCalls >= 1);
            CHECK(result.stats.prefetchCalls == std::max(0, count - 8));
            std::cout
                << "ISA_L_BUCKET rows=" << count
                << " manager_init=" << result.stats.managerInitCalls
                << " submit=" << result.stats.submitCalls
                << " flush=" << result.stats.flushCalls
                << " completed=" << result.stats.completionCalls
                << " prefetch=" << result.stats.prefetchCalls
                << "\n";
#else
            CHECK(result.stats.managerInitCalls == 0);
#endif
        }
    }

    std::vector<Value> mixed;
    const std::vector<std::pair<uint32_t, const char*>> bucketGolden{
        {56, "668a72d5ba17f08e62dabcafad6db14b"},
        {120, "fb98667f98096de92620b64f46e1c5b5"},
        {184, "a473eda9461f29a9a3f7729f5e29dd2f"},
        {248, "6ea7a10266e1ebccc64da3356d547b15"},
    };
    for (const auto& item : bucketGolden) {
        for (int32_t i = 0; i < 8; ++i) {
            mixed.push_back(bytesValue(std::string(item.first, 'x')));
        }
    }
    const auto mixedResult = runBatch(mixed, {}, {}, 8);
    CHECK(mixedResult.rc == OMNI_SUBOP_OK);
    CHECK(mixedResult.stats.multibufferRows == (kHasIsal ? 32 : 0));
    CHECK(mixedResult.stats.scalarRows == (kHasIsal ? 0 : 32));
    CHECK(mixedResult.stats.scalarFallbackRows == 0);
#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
    CHECK(mixedResult.stats.managerInitCalls == 1);
    CHECK(mixedResult.stats.submitCalls == 32);
    CHECK(mixedResult.stats.completionCalls == 32);
    CHECK(mixedResult.stats.flushCalls >= 1);
    CHECK(mixedResult.stats.prefetchCalls == 24);
    std::cout
        << "ISA_L_MIXED buckets=4 rows="
        << mixedResult.stats.multibufferRows
        << " manager_init=" << mixedResult.stats.managerInitCalls
        << " submit=" << mixedResult.stats.submitCalls
        << " flush=" << mixedResult.stats.flushCalls
        << " completed=" << mixedResult.stats.completionCalls
        << " prefetch=" << mixedResult.stats.prefetchCalls
        << "\n";
#else
    CHECK(mixedResult.stats.managerInitCalls == 0);
#endif
    for (size_t bucket = 0; bucket < bucketGolden.size(); ++bucket) {
        for (size_t i = 0; i < 8; ++i) {
            CHECK(
                mixedResult.sink.outputs[bucket * 8 + i] ==
                std::optional<std::string>(bucketGolden[bucket].second));
        }
    }
}

void testBucketSizeMatrix() {
    const std::vector<uint32_t> bucketLengths{56, 120, 184, 248};
    for (const uint32_t length : bucketLengths) {
        for (const int32_t count : {0, 1, 7, 8, 9, 63, 64, 65}) {
            std::vector<Value> values;
            values.reserve(static_cast<size_t>(count));
            for (int32_t row = 0; row < count; ++row) {
                values.push_back(
                    bytesValue(std::string(length, 'q')));
            }
            const auto result = runBatch(values, {}, {}, 8);
            CHECK(result.rc == OMNI_SUBOP_OK);
            if (count == 0) {
                CHECK(result.stats.managerInitCalls == 0);
                CHECK(result.stats.submitCalls == 0);
                continue;
            }
            if (count < 8 || !kHasIsal) {
                CHECK(result.stats.scalarRows == count);
                CHECK(result.stats.multibufferRows == 0);
                CHECK(result.stats.managerInitCalls == 0);
            } else {
                CHECK(result.stats.scalarRows == 0);
                CHECK(result.stats.multibufferRows == count);
#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
                CHECK(result.stats.managerInitCalls == 1);
                CHECK(result.stats.submitCalls == count);
                CHECK(result.stats.completionCalls == count);
                CHECK(
                    result.stats.prefetchCalls ==
                    std::max(0, count - 8));
                std::cout
                    << "ISA_L_MATRIX length=" << length
                    << " rows=" << count
                    << " manager_init=" << result.stats.managerInitCalls
                    << " submit=" << result.stats.submitCalls
                    << " completed=" << result.stats.completionCalls
                    << " prefetch=" << result.stats.prefetchCalls
                    << "\n";
#else
                CHECK(result.stats.managerInitCalls == 0);
#endif
            }
            CHECK(
                static_cast<size_t>(
                    std::count_if(
                        result.sink.outputs.begin(),
                        result.sink.outputs.end(),
                        [](const auto& value) {
                            return value.has_value();
                        })) == static_cast<size_t>(count));
        }
    }
}

void testSparseN50S100Dispatch() {
    std::vector<Value> values(
        100,
        bytesValue(std::string(17, 'x')));
    std::vector<int32_t> sourceRows;
    std::vector<int32_t> resultRows;
    for (int32_t i = 0; i < 50; ++i) {
        const int32_t row = i * 2 + 1;
        sourceRows.push_back(row);
        resultRows.push_back(row);
        if (i < 30) {
            values[static_cast<size_t>(row)] =
                bytesValue(std::string(17, 'x'));
        } else {
            values[static_cast<size_t>(row)] =
                bytesValue(std::string(128, 'x'));
        }
    }

    const auto result =
        runBatch(values, sourceRows, resultRows, 8, {}, 0, 100);
    CHECK(result.rc == OMNI_SUBOP_OK);
    CHECK(result.sink.outputs.size() == 100);
    CHECK(
        static_cast<size_t>(std::count_if(
            result.sink.outputs.begin(),
            result.sink.outputs.end(),
            [](const auto& value) { return value.has_value(); })) == 50);
    CHECK(result.stats.scalarRows == (kHasIsal ? 30 : 50));
    CHECK(result.stats.multibufferRows == (kHasIsal ? 20 : 0));
    CHECK(result.stats.scalarFallbackRows == 0);
#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
    CHECK(result.stats.managerInitCalls == 1);
    CHECK(result.stats.submitCalls == 20);
    CHECK(result.stats.completionCalls == 20);
    std::cout
        << "O-10 N=50 S=100 scalar_rows="
        << result.stats.scalarRows
        << " multibuffer_rows=" << result.stats.multibufferRows
        << " last_result_row=" << resultRows.back()
        << " last_non_null="
        << (result.sink.outputs[resultRows.back()].has_value() ? 1 : 0)
        << "\n";
#endif
}

std::vector<Value> recoveryValues() {
    std::vector<Value> values;
    for (int32_t i = 0; i < 80; ++i) {
        values.push_back(bytesValue(std::string(128, 'x')));
    }
    for (int32_t i = 0; i < 30; ++i) {
        values.push_back(bytesValue(std::string(17, 'x')));
    }
    return values;
}

void checkRecovery(
    const char* label,
    const std::vector<Value>& values,
    const BatchRun& baseline,
    Md5TestOptions options) {
    const auto recovered = runBatch(values, {}, {}, 8, options);
    // The batch succeeded, but it took the scalar recomputation path, so the
    // kernel reports the dedicated non-error code instead of plain OK.
    CHECK(recovered.rc == OMNI_SUBOP_OK_ISAL_FALLBACK);
    CHECK(
        recovered.stats.scalarFallbackRows ==
        static_cast<int32_t>(values.size()));
    for (size_t i = 0; i < values.size(); ++i) {
        CHECK(
            recovered.sink.outputs[i] ==
            baseline.sink.outputs[i]);
    }
    std::cout
        << "ISA_L_RECOVERY case=" << label
        << " completed_before_error=" << recovered.stats.completionCalls
        << " fallback_rows=" << recovered.stats.scalarFallbackRows
        << "\n";
}

void testIsalFaultRecovery() {
    omni::subop::md5::detail::CompletionTracker tracker(3);
    CHECK(!tracker.complete(3));
    CHECK(tracker.complete(0));
    CHECK(!tracker.complete(0));
    CHECK(!tracker.allCompleted());
    CHECK(tracker.complete(1));
    CHECK(tracker.complete(2));
    CHECK(tracker.allCompleted());

#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
    const auto values = recoveryValues();
    const auto baseline = runBatch(values, {}, {}, 8);
    CHECK(baseline.rc == OMNI_SUBOP_OK);
    CHECK(baseline.stats.managerInitCalls == 1);

    Md5TestOptions initFailure;
    initFailure.failIsalInit = true;
    checkRecovery("init", values, baseline, initFailure);

    Md5TestOptions submitFailure;
    submitFailure.failSubmitAfterCompletions = 1;
    checkRecovery("submit_after_completion", values, baseline, submitFailure);

    Md5TestOptions flushFailure;
    flushFailure.failFlushAfterCompletions = 1;
    checkRecovery("flush_after_completion", values, baseline, flushFailure);

    Md5TestOptions invalidCompletion;
    invalidCompletion.invalidCompletionOrdinal = 1;
    checkRecovery("invalid_completion", values, baseline, invalidCompletion);

    Md5TestOptions duplicateCompletion;
    duplicateCompletion.duplicateCompletionOrdinal = 1;
    checkRecovery(
        "duplicate_completion",
        values,
        baseline,
        duplicateCompletion);

    Md5TestOptions omittedCompletion;
    omittedCompletion.omitCompletionOrdinal = 1;
    checkRecovery(
        "omitted_completion",
        values,
        baseline,
        omittedCompletion);

    Md5TestOptions errorCompletion;
    errorCompletion.errorCompletionOrdinal = 1;
    checkRecovery("context_error", values, baseline, errorCompletion);

    Md5TestOptions incompleteCompletion;
    incompleteCompletion.incompleteCompletionOrdinal = 1;
    checkRecovery("context_incomplete", values, baseline, incompleteCompletion);

    auto partial = runBatch(
        values,
        {},
        {},
        8,
        submitFailure);
    CHECK(partial.stats.completionCalls > 0);
    CHECK(partial.stats.completionCalls < partial.stats.multibufferRows);
#endif
}

/*
 * The adapters decide between "fine" and "fine, but tell the operator" from
 * the return code alone, so the code has to be exact: a failing batch must
 * report the fallback code, and inputs that never enter the multi-buffer
 * path must never report it.
 */
void testIsalFallbackSignal() {
#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
    const auto values = recoveryValues();
    const auto baseline = runBatch(values, {}, {}, 8);
    CHECK(baseline.rc == OMNI_SUBOP_OK);
    CHECK(baseline.stats.scalarFallbackRows == 0);

    Md5TestOptions initFailure;
    initFailure.failIsalInit = true;
    const auto failed = runBatch(values, {}, {}, 8, initFailure);
    CHECK(failed.rc == OMNI_SUBOP_OK_ISAL_FALLBACK);
    CHECK(
        failed.stats.scalarFallbackRows ==
        static_cast<int32_t>(values.size()));

    // The next batch must still try ISA-L instead of latching the failure.
    const auto after = runBatch(values, {}, {}, 8);
    CHECK(after.rc == OMNI_SUBOP_OK);
    CHECK(after.stats.scalarFallbackRows == 0);
    CHECK(after.stats.managerInitCalls == 1);
    for (size_t i = 0; i < values.size(); ++i) {
        CHECK(after.sink.outputs[i] == baseline.sink.outputs[i]);
    }

    // Rows at or below the scalar threshold never reach ISA-L.
    std::vector<Value> shortValues;
    for (int32_t i = 0; i < 16; ++i) {
        shortValues.push_back(bytesValue(std::string(17, 'x')));
    }
    const auto shortRun = runBatch(shortValues, {}, {}, 8);
    CHECK(shortRun.rc == OMNI_SUBOP_OK);
    CHECK(shortRun.stats.multibufferRows == 0);
    CHECK(shortRun.stats.scalarFallbackRows == 0);

    // A bucket smaller than min_multibuffer_rows is a designed scalar path.
    std::vector<Value> fewLongValues;
    for (int32_t i = 0; i < 4; ++i) {
        fewLongValues.push_back(bytesValue(std::string(128, 'x')));
    }
    const auto smallBucket = runBatch(fewLongValues, {}, {}, 8);
    CHECK(smallBucket.rc == OMNI_SUBOP_OK);
    CHECK(smallBucket.stats.multibufferRows == 0);
    CHECK(smallBucket.stats.scalarFallbackRows == 0);
#endif
}

void testFusedSemantics() {
    const std::vector<Value> separators{
        bytesValue(","),
        bytesValue(","),
        nullValue(),
        bytesValue(","),
        bytesValue(","),
        bytesValue(""),
    };
    const std::vector<std::vector<Value>> dataArgs{
        {
            bytesValue("a"),
            bytesValue("a"),
            bytesValue("unused"),
            nullValue(),
            bytesValue(""),
            bytesValue("a"),
        },
        {
            bytesValue("b"),
            bytesValue(""),
            bytesValue("unused"),
            nullValue(),
            bytesValue(""),
            bytesValue("b"),
        },
        {
            nullValue(),
            nullValue(),
            bytesValue("unused"),
            nullValue(),
            nullValue(),
            nullValue(),
        },
    };

    const auto result = runFused(separators, dataArgs, false);
    CHECK(result.rc == OMNI_SUBOP_OK);
    CHECK(result.sink.outputs[0] == std::optional<std::string>(kACommaB));
    CHECK(result.sink.outputs[1] == std::optional<std::string>(kACommaEmpty));
    CHECK(!result.sink.outputs[2].has_value());
    CHECK(result.sink.outputs[3] == std::optional<std::string>(kEmpty));
    CHECK(result.sink.outputs[4] == std::optional<std::string>(kComma));
    CHECK(result.sink.outputs[5] == std::optional<std::string>(kAb));
    for (const auto& input : result.dataInputs) {
        CHECK(input.getRunCalls == 0);
        CHECK(input.getCalls == 5);
    }
    CHECK(result.separatorInput.getRunCalls == 1);
    CHECK(result.separatorInput.maxRun == 6);
    CHECK(
        result.sink.events ==
        std::vector<std::string>({"reserve", "commit", "finish"}));
}

void testFusedConstantAndSparseRows() {
    const std::vector<Value> separators{bytesValue(","), bytesValue(",")};
    const std::vector<std::vector<Value>> dataArgs{
        {bytesValue("a"), bytesValue("x"), bytesValue("a")},
        {bytesValue("b"), bytesValue("y"), bytesValue("b")},
    };
    const std::vector<int32_t> sourceRows{2, 0};
    const std::vector<int32_t> resultRows{3, 8};
    const auto result = runFused(
        separators,
        dataArgs,
        true,
        sourceRows,
        resultRows);
    CHECK(result.rc == OMNI_SUBOP_OK);
    CHECK(result.separatorInput.getCalls == 1);
    CHECK(result.separatorInput.getRunCalls == 0);
    CHECK(result.sink.outputs[3] == std::optional<std::string>(kACommaB));
    CHECK(result.sink.outputs[8] == std::optional<std::string>(kACommaB));
    CHECK(result.dataInputs[0].getCalls == 2);
    CHECK(result.dataInputs[1].getCalls == 2);
}

void testFusedNullSeparatorAndZeroRows() {
    const std::vector<Value> separators{nullValue(), nullValue()};
    const std::vector<std::vector<Value>> dataArgs{
        {bytesValue("a"), bytesValue("b")},
    };
    const auto result = runFused(separators, dataArgs, false);
    CHECK(result.rc == OMNI_SUBOP_OK);
    CHECK(result.sink.reserveCalls == 0);
    CHECK(result.dataInputs[0].getCalls == 0);
    CHECK(!result.sink.outputs[0].has_value());
    CHECK(!result.sink.outputs[1].has_value());

    SinkContext sink;
    OmniSubOpMd5ConcatWsArgs zero{};
    zero.output = makeSink(sink);
    CHECK(
        omni_subop_md5_concat_ws_batch(&zero) ==
        OMNI_SUBOP_OK);
    CHECK(sink.reserveCalls == 0);
    CHECK(sink.commitCalls == 0);
    CHECK(sink.finishCalls == 1);
}

void testFusedSeparatorOnlyAndAllNullData() {
    const std::vector<Value> separators{bytesValue(",")};
    const auto onlySeparator = runFused(separators, {}, true);
    CHECK(onlySeparator.rc == OMNI_SUBOP_OK);
    CHECK(onlySeparator.sink.outputs[0] == std::optional<std::string>(kEmpty));

    const std::vector<std::vector<Value>> allNull{
        {nullValue()}, {nullValue()}};
    const auto nullData = runFused(separators, allNull, true);
    CHECK(nullData.rc == OMNI_SUBOP_OK);
    CHECK(nullData.sink.outputs[0] == std::optional<std::string>(kEmpty));
}

void testFusedStreamingBoundedCurrentValue() {
    std::vector<Value> separators(65, bytesValue(","));
    std::vector<std::vector<Value>> dataArgs(3);
    for (int32_t row = 0; row < 65; ++row) {
        dataArgs[0].push_back(bytesValue("a"));
        dataArgs[1].push_back(bytesValue("b"));
        dataArgs[2].push_back(nullValue());
    }
    const auto result = runFused(separators, dataArgs, false);
    CHECK(result.rc == OMNI_SUBOP_OK);
    for (const auto& input : result.dataInputs) {
        CHECK(input.getCalls == 65);
        CHECK(input.getRunCalls == 0);
    }
    CHECK(result.separatorInput.getRunCalls == 2);
    CHECK(result.separatorInput.maxRun == 64);
    for (const auto& output : result.sink.outputs) {
        if (output.has_value()) {
            CHECK(*output == kACommaB);
        }
    }
}

void testFusedValidationAndFailures() {
    const std::vector<Value> separators{bytesValue(",")};
    const std::vector<std::vector<Value>> dataArgs{
        {bytesValue("a")}, {bytesValue("b")}};

    {
        auto result = runFused(separators, dataArgs, true);
        CHECK(result.rc == OMNI_SUBOP_OK);
    }
    {
        OmniSubOpMd5ConcatWsArgs args{};
        args.num_rows = 1;
        CHECK(
            omni_subop_md5_concat_ws_batch(&args) ==
            OMNI_SUBOP_ERR_INVALID_ARG);
    }
    {
        std::vector<Value> sep{bytesValue(",")};
        InputContext separator;
        separator.values = &sep;
        std::vector<OmniSubOpMd5InputAccessor> accessors(1);
        accessors[0].ctx = &separator;
        accessors[0].get = nullptr;
        SinkContext sink;
        OmniSubOpMd5ConcatWsArgs args{};
        args.num_rows = 1;
        args.separator = makeAccessor(separator);
        args.num_data_args = 1;
        args.data_args = accessors.data();
        args.output = makeSink(sink);
        CHECK(
            omni_subop_md5_concat_ws_batch(&args) ==
            OMNI_SUBOP_ERR_INVALID_ARG);
    }
    {
        std::vector<Value> sep{bytesValue(",")};
        InputContext separator;
        separator.values = &sep;
        SinkContext sink;
        sink.failCommit = true;
        sink.failAfterWrites = 1;
        OmniSubOpMd5ConcatWsArgs args{};
        args.num_rows = 1;
        args.separator = makeAccessor(separator);
        args.output = makeSink(sink);
        CHECK(
            omni_subop_md5_concat_ws_batch(&args) ==
            OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
        CHECK(sink.rowsWrittenBeforeFailure == 1);
        CHECK(sink.finishCalls == 0);
    }
    {
        std::vector<Value> sep{bytesValue(",")};
        InputContext separator;
        separator.values = &sep;
        SinkContext sink;
        sink.failFinish = true;
        OmniSubOpMd5ConcatWsArgs args{};
        args.num_rows = 1;
        args.separator = makeAccessor(separator);
        args.output = makeSink(sink);
        CHECK(
            omni_subop_md5_concat_ws_batch(&args) ==
            OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
        CHECK(sink.commitCalls == 1);
        CHECK(sink.finishCalls == 1);
    }
}

void testFusedRejectsUnfilledInput() {
    const std::vector<Value> separators{bytesValue(",")};
    InputContext input;
    input.values = &separators;
    const auto unfilled = +[](void*, int32_t, OmniSubOpMd5Input*) -> int32_t {
        return 0;
    };

    {
        SinkContext sink;
        OmniSubOpMd5ConcatWsArgs args{};
        args.num_rows = 1;
        args.separator_is_constant = 1;
        args.separator.get = unfilled;
        args.output = makeSink(sink);
        CHECK(omni_subop_md5_concat_ws_batch(&args) == OMNI_SUBOP_ERR_ACCESSOR);
        CHECK(sink.reserveCalls == 0);
        CHECK(sink.commitCalls == 0);
    }
    {
        SinkContext sink;
        OmniSubOpMd5InputAccessor data{};
        data.get = unfilled;
        OmniSubOpMd5ConcatWsArgs args{};
        args.num_rows = 1;
        args.separator = makeAccessor(input);
        args.num_data_args = 1;
        args.data_args = &data;
        args.output = makeSink(sink);
        CHECK(omni_subop_md5_concat_ws_batch(&args) == OMNI_SUBOP_ERR_ACCESSOR);
        CHECK(sink.commitCalls == 0);
        CHECK(sink.finishCalls == 0);
    }
}

void testCAbiContainsExceptions() {
    OmniSubOpMd5BatchArgs ordinary{};
    OmniSubOpMd5ConcatWsArgs fused{};
    auto throwingFinish = +[](void*) -> int32_t {
        throw std::runtime_error("injected callback exception");
    };
    ordinary.output.finish = throwingFinish;
    fused.output.finish = throwingFinish;
    CHECK(omni_subop_md5_batch(&ordinary) == OMNI_SUBOP_ERR_INTERNAL);
    CHECK(omni_subop_md5_concat_ws_batch(&fused) == OMNI_SUBOP_ERR_INTERNAL);
}

} // namespace
