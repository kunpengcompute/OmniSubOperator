/*
 * Shared MD5 batch implementation.
 *
 * The C ABI wrappers and the optional Velox inline-core build include this
 * header. Engine vector types never cross this boundary.
 */

#ifndef OMNI_SUBOP_KERNEL_MD5_CORE_H
#define OMNI_SUBOP_KERNEL_MD5_CORE_H

#include "Md5Context.h"
#include "md5_batch.h"
#include "md5_concat_ws.h"

// CMake defines OMNI_SUBOP_WANT_ISAL_CRYPTO_MD5 whenever the option is ON, and
// the ISA-L interface target supplies OMNI_HAVE_ISAL_CRYPTO_MD5. If the two
// ever disagree the build asked for the vector path but did not get it, which
// must not compile into a silent scalar fallback.
#if defined(OMNI_SUBOP_WANT_ISAL_CRYPTO_MD5) && \
    !defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
#error \
    "OMNI_SUBOP_ENABLE_ISAL_CRYPTO_MD5=ON but OMNI_HAVE_ISAL_CRYPTO_MD5 is not defined"
#endif

#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
#include <isa-l_crypto/md5_mb.h>
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace omni::subop::md5 {

inline constexpr int32_t kScalarThreshold = 55;
inline constexpr int32_t kRunRows = 64;
inline constexpr size_t kContextPoolSize = 64;
inline constexpr size_t kPrefetchDistance = 8;
inline constexpr size_t kBucketCount = 4;
inline constexpr size_t kHexLength = 32;

namespace detail {

struct ResultMeta {
    int32_t resultRow = 0;
    int32_t hexIndex = -1;
    int32_t isNull = 0;
};

struct Md5ExecutionStats {
    int32_t managerInitCalls = 0;
    int32_t submitCalls = 0;
    int32_t flushCalls = 0;
    int32_t completionAttempts = 0;
    int32_t completionCalls = 0;
    int32_t scalarRows = 0;
    int32_t multibufferRows = 0;
    int32_t scalarFallbackRows = 0;
    int32_t prefetchCalls = 0;
};

/*
 * Diagnostics for the last ISA-L -> scalar recomputation on this thread.
 * Written by the kernel whenever a batch falls back, read by the adapters
 * through omni_subop_md5_last_fallback() so a warning can say what happened.
 */
struct IsalFallbackDiag {
    int32_t rows = 0;
    int32_t stage = 0; /* 1 init, 2 submit, 3 completion */
};

inline thread_local IsalFallbackDiag g_isalFallbackDiag;

/*
 * Internal-only controls used by the standalone tests. They never cross the
 * public ABI and the production wrappers always use defaultOptions().
 */
struct Md5TestOptions {
    bool failIsalInit = false;
    int32_t failSubmitAfterCompletions = -1;
    int32_t failFlushAfterCompletions = -1;
    int32_t invalidCompletionOrdinal = -1;
    int32_t duplicateCompletionOrdinal = -1;
    int32_t omitCompletionOrdinal = -1;
    int32_t errorCompletionOrdinal = -1;
    int32_t incompleteCompletionOrdinal = -1;
    Md5ExecutionStats* stats = nullptr;

    static Md5TestOptions defaultOptions() {
        return {};
    }
};

inline int32_t validateRowMap(
    const OmniSubOpMd5RowMap& rowMap,
    int32_t numRows) {
    if (numRows == 0) {
        return OMNI_SUBOP_OK;
    }

    if (rowMap.result_rows != nullptr) {
        int32_t previous = -1;
        for (int32_t row = 0; row < numRows; ++row) {
            const int32_t result = rowMap.result_rows[row];
            if (result < 0 || result <= previous) {
                return OMNI_SUBOP_ERR_INVALID_ARG;
            }
            previous = result;
        }
        return OMNI_SUBOP_OK;
    }

    if (rowMap.result_base < 0) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    const int64_t last =
        static_cast<int64_t>(rowMap.result_base) + numRows - 1;
    if (last > std::numeric_limits<int32_t>::max()) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    return OMNI_SUBOP_OK;
}

inline int32_t resultRowAt(
    const OmniSubOpMd5RowMap& rowMap,
    int32_t row) {
    return rowMap.result_rows != nullptr
        ? rowMap.result_rows[row]
        : rowMap.result_base + row;
}

inline int32_t validateInput(
    const OmniSubOpMd5Input& input) {
    // The sentinel detects a get_run implementation that did not fill a slot.
    if (input.is_null == std::numeric_limits<int32_t>::min()) {
        return OMNI_SUBOP_ERR_ACCESSOR;
    }
    if (input.is_null == 0 && input.size != 0 && input.data == nullptr) {
        return OMNI_SUBOP_ERR_ACCESSOR;
    }
    return OMNI_SUBOP_OK;
}

inline int32_t readAccessorRows(
    const OmniSubOpMd5InputAccessor& accessor,
    const int32_t* sourceRows,
    int32_t numRows,
    OmniSubOpMd5Input* out) {
    for (int32_t start = 0; start < numRows;) {
        const int32_t count = std::min(kRunRows, numRows - start);
        std::array<int32_t, kRunRows> sourceChunk{};
        for (int32_t i = 0; i < count; ++i) {
            sourceChunk[static_cast<size_t>(i)] =
                sourceRows != nullptr ? sourceRows[start + i] : start + i;
        }

        for (int32_t i = 0; i < count; ++i) {
            out[start + i].is_null = std::numeric_limits<int32_t>::min();
        }

        if (accessor.get_run != nullptr) {
            if (accessor.get_run(
                    accessor.ctx,
                    sourceChunk.data(),
                    count,
                    out + start) != 0) {
                return OMNI_SUBOP_ERR_ACCESSOR;
            }
        } else {
            for (int32_t i = 0; i < count; ++i) {
                if (accessor.get(
                        accessor.ctx,
                        sourceChunk[static_cast<size_t>(i)],
                        out + start + i) != 0) {
                    return OMNI_SUBOP_ERR_ACCESSOR;
                }
            }
        }

        for (int32_t i = 0; i < count; ++i) {
            const int32_t rc = validateInput(out[start + i]);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
        }
        start += count;
    }
    return OMNI_SUBOP_OK;
}

inline int32_t validateOutput(
    const OmniSubOpMd5OutputSink& output,
    int32_t numRows) {
    if (numRows == 0) {
        return OMNI_SUBOP_OK;
    }
    if (output.commit_rows == nullptr || output.finish == nullptr) {
        return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
    }
    return OMNI_SUBOP_OK;
}

inline int32_t publishRows(
    const OmniSubOpMd5OutputSink& output,
    const std::vector<ResultMeta>& meta,
    char* hexBase) {
    std::vector<OmniSubOpMd5OutputRow> rows(meta.size());
    for (size_t i = 0; i < meta.size(); ++i) {
        rows[i].result_row = meta[i].resultRow;
        rows[i].is_null = static_cast<uint32_t>(meta[i].isNull);
        rows[i].hex = meta[i].isNull != 0
            ? nullptr
            : hexBase + static_cast<size_t>(meta[i].hexIndex) * kHexLength;
    }

    if (output.commit_rows(
            output.ctx,
            rows.data(),
            static_cast<int32_t>(rows.size())) != 0) {
        return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
    }
    if (output.finish(output.ctx) != 0) {
        return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
    }
    return OMNI_SUBOP_OK;
}

inline void computeScalar(
    Md5Context& context,
    const OmniSubOpMd5Input& input,
    char* hex) {
    context.Reset();
    context.Update(input.data, input.size);
    context.FinishHex(hex);
}

inline size_t bucketForSize(uint64_t size) {
    if (size <= 119) {
        return 0;
    }
    if (size <= 183) {
        return 1;
    }
    if (size <= 247) {
        return 2;
    }
    return 3;
}

class CompletionTracker final {
 public:
    explicit CompletionTracker(size_t count)
        : completed_(count, 0) {}

    bool complete(size_t index) {
        if (index >= completed_.size() || completed_[index] != 0) {
            return false;
        }
        completed_[index] = 1;
        ++completedCount_;
        return true;
    }

    size_t completedCount() const {
        return completedCount_;
    }

    bool allCompleted() const {
        return completedCount_ == completed_.size();
    }

 private:
    std::vector<uint8_t> completed_;
    size_t completedCount_ = 0;
};

#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
inline bool computeIsalRows(
    const std::vector<int32_t>& multibufferRows,
    const std::vector<OmniSubOpMd5Input>& inputs,
    const std::vector<ResultMeta>& meta,
    char* hexBase,
    const Md5TestOptions& options,
    Md5ExecutionStats& stats) {
    if (multibufferRows.empty()) {
        return true;
    }

    ISAL_MD5_HASH_CTX_MGR manager;
    ++stats.managerInitCalls;
    if (options.failIsalInit ||
        isal_md5_ctx_mgr_init(&manager) != 0) {
        return false;
    }

    std::array<ISAL_MD5_HASH_CTX, kContextPoolSize> contextStorage{};
    std::array<ISAL_MD5_HASH_CTX*, kContextPoolSize> freeContexts{};
    size_t freeContextCount = kContextPoolSize;
    for (size_t i = 0; i < kContextPoolSize; ++i) {
        freeContexts[i] = &contextStorage[i];
    }

    CompletionTracker tracker(multibufferRows.size());
    int32_t completionOrdinal = 0;
    auto processCompleted = [&](ISAL_MD5_HASH_CTX* context) {
        if (context == nullptr) {
            return true;
        }
        ++stats.completionAttempts;
        const int32_t ordinal = completionOrdinal++;
        if (options.errorCompletionOrdinal == ordinal) {
            context->error = ISAL_HASH_CTX_ERROR_ALREADY_PROCESSING;
        }
        if (options.incompleteCompletionOrdinal == ordinal) {
            context->status = ISAL_HASH_CTX_STS_PROCESSING;
        }
        if (isal_hash_ctx_error(context) != ISAL_HASH_CTX_ERROR_NONE ||
            !isal_hash_ctx_complete(context)) {
            return false;
        }
        if (options.omitCompletionOrdinal == ordinal) {
            return false;
        }

        const uintptr_t dense =
            reinterpret_cast<uintptr_t>(context->user_data);
        if (options.invalidCompletionOrdinal == ordinal) {
            return false;
        }
        if (dense >= multibufferRows.size() ||
            !tracker.complete(static_cast<size_t>(dense))) {
            return false;
        }
        if (options.duplicateCompletionOrdinal == ordinal &&
            !tracker.complete(static_cast<size_t>(dense))) {
            return false;
        }

        const auto* digest =
            reinterpret_cast<const uint8_t*>(context->job.result_digest);
        Md5Context::DigestToHex(
            digest,
            hexBase + static_cast<size_t>(
                meta[static_cast<size_t>(multibufferRows[dense])].hexIndex) *
                kHexLength);
        ++stats.completionCalls;
        freeContexts[freeContextCount++] = context;
        return true;
    };

    for (size_t i = 0; i < multibufferRows.size(); ++i) {
        if (i + kPrefetchDistance < multibufferRows.size()) {
            const int32_t futureRow =
                multibufferRows[i + kPrefetchDistance];
            __builtin_prefetch(inputs[futureRow].data, 0, 1);
            ++stats.prefetchCalls;
        }

        if (options.failSubmitAfterCompletions >= 0 &&
            stats.completionCalls >=
                options.failSubmitAfterCompletions) {
            return false;
        }

        if (freeContextCount == 0) {
            ISAL_MD5_HASH_CTX* forced = nullptr;
            ++stats.flushCalls;
            if (isal_md5_ctx_mgr_flush(&manager, &forced) != 0 ||
                !processCompleted(forced) ||
                forced == nullptr ||
                freeContextCount == 0) {
                return false;
            }
        }

        ISAL_MD5_HASH_CTX* current = freeContexts[--freeContextCount];
        const int32_t batchRow = multibufferRows[i];
        const OmniSubOpMd5Input& input = inputs[batchRow];
        isal_hash_ctx_init(current);
        current->user_data =
            reinterpret_cast<void*>(static_cast<uintptr_t>(i));

        ISAL_MD5_HASH_CTX* completedContext = nullptr;
        ++stats.submitCalls;
        if (isal_md5_ctx_mgr_submit(
                &manager,
                current,
                &completedContext,
                input.data,
                static_cast<uint32_t>(input.size),
                ISAL_HASH_ENTIRE) != 0 ||
            !processCompleted(completedContext)) {
            return false;
        }
    }

    ISAL_MD5_HASH_CTX* flushed = nullptr;
    do {
        ++stats.flushCalls;
        if (isal_md5_ctx_mgr_flush(&manager, &flushed) != 0 ||
            !processCompleted(flushed)) {
            return false;
        }
        if (options.failFlushAfterCompletions >= 0 &&
            stats.completionCalls >=
                options.failFlushAfterCompletions &&
            flushed != nullptr) {
            return false;
        }
    } while (flushed != nullptr);

    return tracker.allCompleted();
}
#endif

inline int32_t runMd5Batch(
    const OmniSubOpMd5BatchArgs* args,
    const Md5TestOptions& options = Md5TestOptions::defaultOptions()) {
    if (args == nullptr || args->num_rows < 0) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (args->num_rows == 0) {
        if (args->output.finish != nullptr &&
            args->output.finish(args->output.ctx) != 0) {
            return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }
        return OMNI_SUBOP_OK;
    }

    if (args->input.get == nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    int32_t rc = validateOutput(args->output, args->num_rows);
    if (rc != OMNI_SUBOP_OK) {
        return rc;
    }
    rc = validateRowMap(args->row_map, args->num_rows);
    if (rc != OMNI_SUBOP_OK) {
        return rc;
    }
    if (args->row_map.source_rows != nullptr) {
        for (int32_t row = 0; row < args->num_rows; ++row) {
            if (args->row_map.source_rows[row] < 0) {
                return OMNI_SUBOP_ERR_INVALID_ARG;
            }
        }
    }

    std::vector<OmniSubOpMd5Input> inputs(
        static_cast<size_t>(args->num_rows));
    rc = readAccessorRows(
        args->input,
        args->row_map.source_rows,
        args->num_rows,
        inputs.data());
    if (rc != OMNI_SUBOP_OK) {
        return rc;
    }

    std::vector<ResultMeta> meta(static_cast<size_t>(args->num_rows));
    std::vector<int32_t> scalarRows;
    std::array<std::vector<int32_t>, kBucketCount> buckets;
    scalarRows.reserve(static_cast<size_t>(args->num_rows));

    int32_t nonNullRows = 0;
    for (int32_t row = 0; row < args->num_rows; ++row) {
        auto& rowMeta = meta[static_cast<size_t>(row)];
        rowMeta.resultRow = resultRowAt(args->row_map, row);
        if (inputs[static_cast<size_t>(row)].is_null != 0) {
            rowMeta.isNull = 1;
            continue;
        }

        rowMeta.hexIndex = nonNullRows++;
        const uint64_t size = inputs[static_cast<size_t>(row)].size;
#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
        if (size <= static_cast<uint64_t>(kScalarThreshold) ||
            size > std::numeric_limits<uint32_t>::max()) {
            scalarRows.push_back(row);
        } else {
            buckets[bucketForSize(size)].push_back(row);
        }
#else
        (void)size;
        scalarRows.push_back(row);
#endif
    }

    for (size_t bucket = 0; bucket < buckets.size(); ++bucket) {
        if (buckets[bucket].size() < args->min_multibuffer_rows) {
            scalarRows.insert(
                scalarRows.end(),
                buckets[bucket].begin(),
                buckets[bucket].end());
            buckets[bucket].clear();
        }
    }

    std::vector<int32_t> multibufferRows;
    for (const auto& bucket : buckets) {
        multibufferRows.insert(
            multibufferRows.end(),
            bucket.begin(),
            bucket.end());
    }

    if (options.stats != nullptr) {
        options.stats->scalarRows =
            static_cast<int32_t>(scalarRows.size());
        options.stats->multibufferRows =
            static_cast<int32_t>(multibufferRows.size());
    }

    char* hexBase = nullptr;
    if (nonNullRows != 0) {
        if (args->output.reserve_hex == nullptr) {
            return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }
        hexBase = args->output.reserve_hex(args->output.ctx, nonNullRows);
        if (hexBase == nullptr) {
            return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }
    }

    Md5Context scalar;
    for (const int32_t row : scalarRows) {
        computeScalar(
            scalar,
            inputs[static_cast<size_t>(row)],
            hexBase + static_cast<size_t>(
                meta[static_cast<size_t>(row)].hexIndex) * kHexLength);
    }

    bool isalSucceeded = multibufferRows.empty();
#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
    Md5ExecutionStats localStats;
    auto& executionStats =
        options.stats != nullptr ? *options.stats : localStats;
    if (!multibufferRows.empty()) {
        isalSucceeded = computeIsalRows(
            multibufferRows,
            inputs,
            meta,
            hexBase,
            options,
            executionStats);
        if (!isalSucceeded) {
            g_isalFallbackDiag.rows = nonNullRows;
            g_isalFallbackDiag.stage =
                executionStats.submitCalls == 0
                ? 1
                : (executionStats.submitCalls <
                           static_cast<int32_t>(multibufferRows.size())
                       ? 2
                       : 3);
        }
    }
#endif

    if (!isalSucceeded) {
        if (options.stats != nullptr) {
            options.stats->scalarFallbackRows = nonNullRows;
        }
        for (int32_t row = 0; row < args->num_rows; ++row) {
            const auto& input = inputs[static_cast<size_t>(row)];
            if (input.is_null != 0) {
                continue;
            }
            computeScalar(
                scalar,
                input,
                hexBase + static_cast<size_t>(
                    meta[static_cast<size_t>(row)].hexIndex) * kHexLength);
        }
    }

    const int32_t publishRc = publishRows(args->output, meta, hexBase);
    if (publishRc != OMNI_SUBOP_OK) {
        return publishRc;
    }
    // A scalar-only build routes every row through scalarRows, so
    // isalSucceeded stays true and the caller sees plain OK. Only an ISA-L
    // build can reach the fallback branch above.
    return isalSucceeded ? OMNI_SUBOP_OK : OMNI_SUBOP_OK_ISAL_FALLBACK;
}

inline int32_t runMd5ConcatWs(
    const OmniSubOpMd5ConcatWsArgs* args) {
    if (args == nullptr || args->num_rows < 0) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (args->num_rows == 0) {
        if (args->output.finish != nullptr &&
            args->output.finish(args->output.ctx) != 0) {
            return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }
        return OMNI_SUBOP_OK;
    }
    if (args->separator.get == nullptr ||
        (args->num_data_args != 0 && args->data_args == nullptr)) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (args->num_data_args == 0 && args->data_args != nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }

    int32_t rc = validateOutput(args->output, args->num_rows);
    if (rc != OMNI_SUBOP_OK) {
        return rc;
    }
    rc = validateRowMap(args->row_map, args->num_rows);
    if (rc != OMNI_SUBOP_OK) {
        return rc;
    }
    if (args->row_map.source_rows != nullptr) {
        for (int32_t row = 0; row < args->num_rows; ++row) {
            if (args->row_map.source_rows[row] < 0) {
                return OMNI_SUBOP_ERR_INVALID_ARG;
            }
        }
    }
    for (uint32_t arg = 0; arg < args->num_data_args; ++arg) {
        if (args->data_args[arg].get == nullptr) {
            return OMNI_SUBOP_ERR_INVALID_ARG;
        }
    }

    std::vector<ResultMeta> meta(static_cast<size_t>(args->num_rows));
    std::vector<OmniSubOpMd5Input> separators;
    OmniSubOpMd5Input constantSeparator{};

    if (args->separator_is_constant != 0) {
        constantSeparator.is_null = std::numeric_limits<int32_t>::min();
        if (args->separator.get(
                args->separator.ctx,
                0,
                &constantSeparator) != 0 ||
            validateInput(constantSeparator) != OMNI_SUBOP_OK) {
            return OMNI_SUBOP_ERR_ACCESSOR;
        }
    } else {
        separators.resize(static_cast<size_t>(args->num_rows));
        rc = readAccessorRows(
            args->separator,
            args->row_map.source_rows,
            args->num_rows,
            separators.data());
        if (rc != OMNI_SUBOP_OK) {
            return rc;
        }
    }

    int32_t activeCount = 0;
    for (int32_t row = 0; row < args->num_rows; ++row) {
        auto& rowMeta = meta[static_cast<size_t>(row)];
        rowMeta.resultRow = resultRowAt(args->row_map, row);
        const OmniSubOpMd5Input& separator =
            args->separator_is_constant != 0
            ? constantSeparator
            : separators[static_cast<size_t>(row)];
        if (separator.is_null != 0) {
            rowMeta.isNull = 1;
        } else {
            rowMeta.hexIndex = activeCount++;
        }
    }

    if (activeCount == 0) {
        return publishRows(args->output, meta, nullptr);
    }

    if (args->output.reserve_hex == nullptr) {
        return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
    }
    char* hexBase =
        args->output.reserve_hex(args->output.ctx, activeCount);
    if (hexBase == nullptr) {
        return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
    }

    Md5Context context;
    for (int32_t row = 0; row < args->num_rows; ++row) {
        const auto& rowMeta = meta[static_cast<size_t>(row)];
        if (rowMeta.isNull != 0) {
            continue;
        }

        const OmniSubOpMd5Input& separator =
            args->separator_is_constant != 0
            ? constantSeparator
            : separators[static_cast<size_t>(row)];
        const int32_t sourceRow = args->row_map.source_rows != nullptr
            ? args->row_map.source_rows[row]
            : row;

        context.Reset();
        bool hasValue = false;
        for (uint32_t arg = 0; arg < args->num_data_args; ++arg) {
            OmniSubOpMd5Input value{};
            value.is_null = std::numeric_limits<int32_t>::min();
            if (args->data_args[arg].get(
                    args->data_args[arg].ctx,
                    sourceRow,
                    &value) != 0) {
                return OMNI_SUBOP_ERR_ACCESSOR;
            }
            rc = validateInput(value);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
            if (value.is_null != 0) {
                continue;
            }
            if (hasValue) {
                context.Update(separator.data, separator.size);
            }
            context.Update(value.data, value.size);
            hasValue = true;
        }
        context.FinishHex(
            hexBase +
            static_cast<size_t>(rowMeta.hexIndex) * kHexLength);
    }

    return publishRows(args->output, meta, hexBase);
}

} // namespace detail
} // namespace omni::subop::md5

#endif // OMNI_SUBOP_KERNEL_MD5_CORE_H
