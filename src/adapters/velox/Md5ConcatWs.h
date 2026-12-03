/*
 * Velox adapter for omni_subop_md5_concat_ws_batch.
 */

#ifndef OMNI_SUBOP_ADAPTER_VELOX_MD5_CONCAT_WS_H
#define OMNI_SUBOP_ADAPTER_VELOX_MD5_CONCAT_WS_H

#include "kernel/md5_concat_ws.h"

#if defined(OMNI_SUBOP_INLINE_CORE)
#include "kernel/Md5Core.h"
#endif

#include "velox/expression/EvalCtx.h"
#include "velox/expression/VectorFunction.h"
#include "velox/vector/ConstantVector.h"
#include "velox/vector/DecodedVector.h"
#include "velox/vector/FlatVector.h"

#include <memory>
#include <limits>
#include <string>
#include <vector>

namespace omni::subop::velox {

struct Md5ConcatColumnContext {
    const facebook::velox::DecodedVector *decoded = nullptr;
    const std::string *constant = nullptr;
    bool constantNull = false;
    bool isConstant = false;
    std::vector<facebook::velox::StringView> *stableScratch = nullptr;
    size_t nextScratch = 0;
    facebook::velox::StringView current;
};

inline int32_t getMd5ConcatColumn(
    void *opaque,
    int32_t sourceRow,
    OmniSubOpMd5Input *out) try {
    auto &context =
        *static_cast<Md5ConcatColumnContext *>(opaque);
    if (context.constant != nullptr) {
        out->data = reinterpret_cast<const uint8_t *>(
            context.constant->data());
        out->size = context.constant->size();
        out->is_null = 0;
        return 0;
    }
    if (context.constantNull) {
        out->data = nullptr;
        out->size = 0;
        out->is_null = 1;
        return 0;
    }
    if (context.isConstant) {
        out->data = reinterpret_cast<const uint8_t *>(context.current.data());
        out->size = context.current.size();
        out->is_null = 0;
        return 0;
    }
    if (sourceRow < 0 || sourceRow >= context.decoded->size()) {
        return -1;
    }
    if (context.decoded->isNullAt(sourceRow)) {
        out->data = nullptr;
        out->size = 0;
        out->is_null = 1;
        return 0;
    }
    facebook::velox::StringView *stable = &context.current;
    if (context.stableScratch != nullptr) {
        if (context.nextScratch >= context.stableScratch->size()) {
            return -1;
        }
        stable =
            &(*context.stableScratch)[context.nextScratch++];
    }
    *stable =
        context.decoded->valueAt<facebook::velox::StringView>(sourceRow);
    out->data = reinterpret_cast<const uint8_t *>(stable->data());
    out->size = stable->size();
    out->is_null = 0;
    return 0;
} catch (...) {
    return -1;
}

inline int32_t getMd5ConcatColumnRun(
    void *opaque,
    const int32_t *sourceRows,
    int32_t count,
    OmniSubOpMd5Input *out)
{
    for (int32_t i = 0; i < count; ++i) {
        const int32_t rc =
            getMd5ConcatColumn(opaque, sourceRows[i], out + i);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

struct Md5ConcatSinkContext {
    facebook::velox::FlatVector<facebook::velox::StringView> *result = nullptr;
};

inline char *reserveMd5ConcatHex(void *opaque, int32_t nonNullRows) try {
    auto &context = *static_cast<Md5ConcatSinkContext *>(opaque);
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

inline int32_t commitMd5ConcatRows(
    void *opaque,
    const OmniSubOpMd5OutputRow *rows,
    int32_t numRows) try {
    auto &context = *static_cast<Md5ConcatSinkContext *>(opaque);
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

inline int32_t finishMd5ConcatRows(void *)
{
    return 0;
}

inline OmniSubOpMd5InputAccessor makeMd5ConcatAccessor(
    Md5ConcatColumnContext &context)
{
    OmniSubOpMd5InputAccessor accessor{};
    accessor.ctx = &context;
    accessor.get = &getMd5ConcatColumn;
    accessor.get_run = &getMd5ConcatColumnRun;
    return accessor;
}

inline int32_t Md5ConcatWs(
    const facebook::velox::SelectivityVector &rows,
    std::vector<facebook::velox::VectorPtr> &args,
    const facebook::velox::TypePtr &outputType,
    facebook::velox::exec::EvalCtx &evalContext,
    facebook::velox::VectorPtr &result)
{
    using namespace facebook::velox;

    if (args.empty()) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    for (const auto &arg : args) {
        if (arg == nullptr) {
            return OMNI_SUBOP_ERR_INVALID_ARG;
        }
    }
    evalContext.ensureWritable(rows, outputType, result);
    auto *flatResult =
        static_cast<FlatVector<StringView> *>(result.get());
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

    std::vector<std::unique_ptr<exec::LocalDecodedVector>> decodedStorage;
    decodedStorage.reserve(args.size());
    std::vector<std::unique_ptr<std::string>> constantStorage;
    constantStorage.reserve(args.size());

    Md5ConcatColumnContext separatorContext;
    bool constantSeparator = false;
    if (args[0]->isConstantEncoding()) {
        constantSeparator = true;
        const auto *constant =
            static_cast<const ConstantVector<StringView>*>(args[0].get());
        if (constant->isNullAt(0)) {
            separatorContext.constantNull = true;
        } else {
            separatorContext.isConstant = true;
            separatorContext.current = constant->valueAt(0);
        }
    } else {
        decodedStorage.emplace_back(
            std::make_unique<exec::LocalDecodedVector>(
                evalContext, *args[0], rows));
        separatorContext.decoded = decodedStorage.back()->get();
    }
    std::vector<StringView> separatorScratch(
        constantSeparator ? 0 : static_cast<size_t>(numRows));
    separatorContext.stableScratch = &separatorScratch;

    std::vector<Md5ConcatColumnContext> dataContexts;
    dataContexts.reserve(args.size());
    for (size_t arg = 1;
         !separatorContext.constantNull && arg < args.size();) {
        if (!constantSeparator || !args[arg]->isConstantEncoding()) {
            Md5ConcatColumnContext context;
            if (args[arg]->isConstantEncoding()) {
                const auto *constant =
                    static_cast<const ConstantVector<StringView>*>(
                        args[arg].get());
                if (constant->isNullAt(0)) {
                    context.constantNull = true;
                } else {
                    context.isConstant = true;
                    context.current = constant->valueAt(0);
                }
            } else {
                decodedStorage.emplace_back(
                    std::make_unique<exec::LocalDecodedVector>(
                        evalContext, *args[arg], rows));
                context.decoded = decodedStorage.back()->get();
            }
            dataContexts.push_back(context);
            ++arg;
            continue;
        }

        const auto *first =
            static_cast<const ConstantVector<StringView>*>(
                args[arg].get());
        if (first->isNullAt(0)) {
            ++arg;
            continue;
        }

        std::string merged = first->valueAt(0).str();
        const auto &separator = separatorContext.current;
        size_t next = arg + 1;
        for (; next < args.size(); ++next) {
            if (!args[next]->isConstantEncoding()) {
                break;
            }
            const auto *constant =
                static_cast<const ConstantVector<StringView>*>(
                    args[next].get());
            if (constant->isNullAt(0)) {
                break;
            }
            merged.append(separator.data(), separator.size());
            merged.append(constant->valueAt(0).str());
        }
        constantStorage.emplace_back(
            std::make_unique<std::string>(std::move(merged)));
        Md5ConcatColumnContext context;
        context.constant = constantStorage.back().get();
        dataContexts.push_back(context);
        arg = next;
    }

    std::vector<OmniSubOpMd5InputAccessor> dataAccessors;
    dataAccessors.reserve(dataContexts.size());
    for (auto &context : dataContexts) {
        dataAccessors.push_back(makeMd5ConcatAccessor(context));
    }

    Md5ConcatSinkContext sinkContext{flatResult};
    OmniSubOpMd5OutputSink sink{};
    sink.ctx = &sinkContext;
    sink.reserve_hex = &reserveMd5ConcatHex;
    sink.commit_rows = &commitMd5ConcatRows;
    sink.finish = &finishMd5ConcatRows;

    OmniSubOpMd5ConcatWsArgs argsNative{};
    argsNative.num_rows = numRows;
    argsNative.row_map.source_rows =
        selectedRows.empty() ? nullptr : selectedRows.data();
    argsNative.row_map.result_rows =
        selectedRows.empty() ? nullptr : selectedRows.data();
    argsNative.separator_is_constant = constantSeparator ? 1 : 0;
    argsNative.separator = makeMd5ConcatAccessor(separatorContext);
    argsNative.num_data_args =
        static_cast<uint32_t>(dataAccessors.size());
    argsNative.data_args =
        dataAccessors.empty() ? nullptr : dataAccessors.data();
    argsNative.output = sink;

#if defined(OMNI_SUBOP_INLINE_CORE)
    return omni::subop::md5::detail::runMd5ConcatWs(&argsNative);
#else
    return omni_subop_md5_concat_ws_batch(&argsNative);
#endif
}

} // namespace omni::subop::velox

#endif // OMNI_SUBOP_ADAPTER_VELOX_MD5_CONCAT_WS_H
