/*
 * Velox adapter for omni_subop_md5_batch.
 */

#ifndef OMNI_SUBOP_ADAPTER_VELOX_MD5_H
#define OMNI_SUBOP_ADAPTER_VELOX_MD5_H

#include "kernel/md5_batch.h"

#if defined(OMNI_SUBOP_INLINE_CORE)
#include "kernel/Md5Core.h"
#endif

#include "velox/expression/EvalCtx.h"
#include "velox/expression/VectorFunction.h"
#include "velox/vector/DecodedVector.h"
#include "velox/vector/FlatVector.h"

#include <limits>
#include <vector>

namespace omni::subop::velox {

struct Md5InputContext {
    const facebook::velox::DecodedVector *decoded = nullptr;
    std::vector<facebook::velox::StringView> *scratch = nullptr;
    size_t nextScratch = 0;
};

inline int32_t getMd5Input(
    void *opaque,
    int32_t sourceRow,
    OmniSubOpMd5Input *out) try {
    auto &context = *static_cast<Md5InputContext *>(opaque);
    if (sourceRow < 0 || sourceRow >= context.decoded->size()) {
        return -1;
    }
    if (context.decoded->isNullAt(sourceRow)) {
        out->data = nullptr;
        out->size = 0;
        out->is_null = 1;
        return 0;
    }
    if (context.scratch == nullptr ||
        context.nextScratch >= context.scratch->size()) {
        return -1;
    }
    auto &stable = (*context.scratch)[context.nextScratch++];
    stable =
        context.decoded->valueAt<facebook::velox::StringView>(sourceRow);
    out->data = reinterpret_cast<const uint8_t *>(stable.data());
    out->size = stable.size();
    out->is_null = 0;
    return 0;
} catch (...) {
    return -1;
}

inline int32_t getMd5InputRun(
    void *opaque,
    const int32_t *sourceRows,
    int32_t count,
    OmniSubOpMd5Input *out)
{
    for (int32_t i = 0; i < count; ++i) {
        const int32_t rc = getMd5Input(opaque, sourceRows[i], out + i);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

struct Md5SinkContext {
    facebook::velox::FlatVector<facebook::velox::StringView> *result = nullptr;
};

inline char *reserveMd5Hex(void *opaque, int32_t nonNullRows) try {
    auto &context = *static_cast<Md5SinkContext *>(opaque);
    if (nonNullRows < 0 ||
        static_cast<uint64_t>(nonNullRows) >
            std::numeric_limits<size_t>::max() / 32U) {
        return nullptr;
    }
    return context.result->getRawStringBufferWithSpace(
        static_cast<size_t>(nonNullRows) * 32U, true);
} catch (...) {
    return nullptr;
}

inline int32_t commitMd5Rows(
    void *opaque,
    const OmniSubOpMd5OutputRow *rows,
    int32_t numRows) try {
    auto &context = *static_cast<Md5SinkContext *>(opaque);
    for (int32_t i = 0; i < numRows; ++i) {
        if (rows[i].result_row < 0 ||
            rows[i].result_row >= context.result->size()) {
            return -1;
        }
        if (rows[i].is_null != 0) {
            context.result->setNull(rows[i].result_row, true);
        } else {
            context.result->setNoCopy(
                rows[i].result_row,
                facebook::velox::StringView(rows[i].hex, 32));
        }
    }
    return 0;
} catch (...) {
    return -1;
}

inline int32_t finishMd5Rows(void *)
{
    return 0;
}

inline int32_t Md5(
    const facebook::velox::SelectivityVector &rows,
    std::vector<facebook::velox::VectorPtr> &args,
    const facebook::velox::TypePtr &outputType,
    facebook::velox::exec::EvalCtx &evalContext,
    facebook::velox::VectorPtr &result)
{
    using namespace facebook::velox;

    if (args.size() != 1 || args[0] == nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    evalContext.ensureWritable(rows, outputType, result);
    auto *flatResult =
        static_cast<FlatVector<StringView> *>(result.get());
    // Allocate null storage before the kernel commits so commit_rows does not
    // publish a partial batch while allocating.
    flatResult->mutableNulls(result->size());

    std::vector<int32_t> selectedRows;
    const auto numRows = rows.countSelected();
    if (numRows == 0) {
        return OMNI_SUBOP_OK;
    }
    if (!rows.isAllSelected()) {
        selectedRows.reserve(static_cast<size_t>(numRows));
        rows.applyToSelected(
            [&](vector_size_t row) { selectedRows.push_back(row); });
    }

    exec::LocalDecodedVector decoded(evalContext, *args[0], rows);
    std::vector<StringView> scratch(
        static_cast<size_t>(numRows));
    Md5InputContext inputContext{decoded.get(), &scratch, 0};
    OmniSubOpMd5InputAccessor accessor{};
    accessor.ctx = &inputContext;
    accessor.get = &getMd5Input;
    accessor.get_run = &getMd5InputRun;

    Md5SinkContext sinkContext{flatResult};
    OmniSubOpMd5OutputSink sink{};
    sink.ctx = &sinkContext;
    sink.reserve_hex = &reserveMd5Hex;
    sink.commit_rows = &commitMd5Rows;
    sink.finish = &finishMd5Rows;

    OmniSubOpMd5BatchArgs argsNative{};
    argsNative.num_rows = numRows;
    argsNative.min_multibuffer_rows = 0;
    argsNative.row_map.source_rows =
        selectedRows.empty() ? nullptr : selectedRows.data();
    argsNative.row_map.result_rows =
        selectedRows.empty() ? nullptr : selectedRows.data();
    argsNative.input = accessor;
    argsNative.output = sink;

#if defined(OMNI_SUBOP_INLINE_CORE)
    return omni::subop::md5::detail::runMd5Batch(&argsNative);
#else
    return omni_subop_md5_batch(&argsNative);
#endif
}

} // namespace omni::subop::velox

#endif // OMNI_SUBOP_ADAPTER_VELOX_MD5_H
