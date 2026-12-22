/*
 * OmniOperator adapter for omni_subop_md5_batch.
 */

#ifndef OMNI_SUBOP_ADAPTER_OMNIRUNTIME_MD5_H
#define OMNI_SUBOP_ADAPTER_OMNIRUNTIME_MD5_H

#include "kernel/md5_batch.h"

#include "type/string_Impl.h"
#include "vector/unsafe_string_container.h"
#include "vector/unsafe_vector.h"
#include "vector/vector.h"
#include "vector/vector_helper.h"

#include <limits>
#include <string_view>
#ifdef OMNI_SUBOP_TEST_INJECTION
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#endif

namespace omni::subop::omniruntime {

using ::omniruntime::vec::BaseVector;
using ::omniruntime::vec::LargeStringContainer;
using ::omniruntime::vec::OMNI_ENCODING_CONST;
using ::omniruntime::vec::Vector;
using ::omniruntime::vec::unsafe::UnsafeStringContainer;
using ::omniruntime::vec::unsafe::UnsafeStringVector;

using OmniMd5StringVector =
    Vector<LargeStringContainer<std::string_view>>;

#ifdef OMNI_SUBOP_TEST_INJECTION
struct Md5AdapterTestState {
    int32_t adapterCalls = 0;
    int32_t commitCalls = 0;
    int32_t finishCalls = 0;
    int32_t rowsCommitted = 0;
    int32_t lastStatus = OMNI_SUBOP_OK;
};

inline thread_local Md5AdapterTestState md5AdapterTestState;

inline bool md5TestModeIs(const char* mode) {
    const char* selected = std::getenv("OMNI_SUBOP_TEST_INJECTION_MODE");
    return selected != nullptr && std::strcmp(selected, mode) == 0;
}
#endif

struct Md5InputContext {
    BaseVector* input = nullptr;
};

inline bool isNullAt(BaseVector* vector, int32_t row) {
    const int32_t index =
        vector->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row;
    return vector->IsNull(index);
}

inline int32_t getMd5Input(
    void* opaque,
    int32_t sourceRow,
    OmniSubOpMd5Input* out) try {
    const auto& context = *static_cast<const Md5InputContext*>(opaque);
    if (context.input == nullptr || out == nullptr || sourceRow < 0 ||
        sourceRow >= context.input->GetSize()) {
        return -1;
    }
    if (isNullAt(context.input, sourceRow)) {
        out->data = nullptr;
        out->size = 0;
        out->is_null = 1;
        return 0;
    }
    const auto value =
        ::omniruntime::vec::VectorHelper::GetStringValueFromVector(
            context.input, sourceRow);
    out->data = reinterpret_cast<const uint8_t*>(value.data());
    out->size = value.size();
    out->is_null = 0;
    return 0;
} catch (...) {
    return -1;
}

inline int32_t getMd5InputRun(
    void* opaque,
    const int32_t* sourceRows,
    int32_t count,
    OmniSubOpMd5Input* out) {
    for (int32_t i = 0; i < count; ++i) {
        const int32_t rc = getMd5Input(opaque, sourceRows[i], out + i);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

struct Md5SinkContext {
    OmniMd5StringVector* output = nullptr;
    LargeStringContainer<std::string_view>* container = nullptr;
    int32_t* offsets = nullptr;
    int32_t resultOffset = 0;
    int32_t numRows = 0;
    char* hexBase = nullptr;
    int32_t reservedRows = 0;
};

inline char* reserveMd5Hex(void* opaque, int32_t nonNullRows) try {
    auto& context = *static_cast<Md5SinkContext*>(opaque);
    if (context.output == nullptr || context.container == nullptr ||
        context.offsets == nullptr || context.resultOffset != 0 ||
        context.numRows < 0 || nonNullRows < 0 ||
        nonNullRows > context.numRows ||
        static_cast<int64_t>(context.resultOffset) + context.numRows >
            context.output->GetSize()) {
        return nullptr;
    }
    const int32_t start = context.offsets[context.resultOffset];
    if (start < 0) {
        return nullptr;
    }
    const size_t bytes =
        static_cast<size_t>(start) +
        static_cast<size_t>(nonNullRows) * 32U;
    if (bytes > static_cast<size_t>(
                    std::numeric_limits<int32_t>::max())) {
        return nullptr;
    }
    char* base = UnsafeStringContainer::GetBufferWithSpace(
        context.container, bytes);
    if (base == nullptr ||
        UnsafeStringContainer::GetCapacityInBytes(context.container) < bytes) {
        return nullptr;
    }
    context.hexBase = base + start;
    context.reservedRows = nonNullRows;
    return context.hexBase;
} catch (...) {
    return nullptr;
}

inline int32_t commitMd5Rows(
    void* opaque,
    const OmniSubOpMd5OutputRow* rows,
    int32_t numRows) try {
    auto& context = *static_cast<Md5SinkContext*>(opaque);
#ifdef OMNI_SUBOP_TEST_INJECTION
    ++md5AdapterTestState.commitCalls;
#endif
    if (context.output == nullptr || context.offsets == nullptr ||
        context.resultOffset != 0 || numRows < 0 ||
        numRows != context.numRows || numRows > context.output->GetSize() ||
        (numRows != 0 && rows == nullptr) || context.offsets[0] != 0) {
        return -1;
    }
    int32_t nonNullRows = 0;
    for (int32_t i = 0; i < numRows; ++i) {
        const int32_t index = rows[i].result_row;
        // The next offset has not been written yet. Only the current prefix
        // is valid while committing a newly allocated dense output.
        if (index != i || context.offsets[index] < 0) {
            return -1;
        }
        if (rows[i].is_null != 0) {
            static_cast<BaseVector*>(context.output)->SetNull(index);
            context.offsets[index + 1] = context.offsets[index];
        } else {
            if (context.hexBase == nullptr ||
                nonNullRows >= context.reservedRows ||
                rows[i].hex != context.hexBase +
                    static_cast<size_t>(nonNullRows) * 32U ||
                context.offsets[index] >
                std::numeric_limits<int32_t>::max() - 32) {
                return -1;
            }
            context.output->SetNotNull(index);
            context.offsets[index + 1] = context.offsets[index] + 32;
            ++nonNullRows;
        }
#ifdef OMNI_SUBOP_TEST_INJECTION
        ++md5AdapterTestState.rowsCommitted;
        if (i == 0 && md5TestModeIs("commit_half_write")) {
            return -1;
        }
#endif
    }
    return nonNullRows == context.reservedRows ? 0 : -1;
} catch (...) {
    return -1;
}

inline int32_t finishMd5Rows(void* opaque) try {
    auto& context = *static_cast<Md5SinkContext*>(opaque);
#ifdef OMNI_SUBOP_TEST_INJECTION
    ++md5AdapterTestState.finishCalls;
    if (md5TestModeIs("finish_failure")) {
        return -1;
    }
#endif
    if (context.numRows > 0) {
        context.container->SetLastOffsetPosition(
            context.resultOffset + context.numRows - 1);
    }
    return 0;
} catch (...) {
    return -1;
}

inline int32_t Md5(
    BaseVector* input,
    int32_t numRows,
    OmniMd5StringVector* output) {
    if (input == nullptr || numRows < 0 || output == nullptr ||
        input->GetSize() < numRows || output->GetSize() < numRows) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
#ifdef OMNI_SUBOP_TEST_INJECTION
    ++md5AdapterTestState.adapterCalls;
    md5AdapterTestState.lastStatus = OMNI_SUBOP_ERR_INTERNAL;
    if (md5TestModeIs("adapter_exception")) {
        throw std::runtime_error("injected Omni adapter exception");
    }
    if (md5TestModeIs("core_failure")) {
        return OMNI_SUBOP_ERR_INTERNAL;
    }
#endif
    auto container = UnsafeStringVector::GetContainer(output);

    Md5InputContext inputContext{input};
    OmniSubOpMd5InputAccessor accessor{};
    accessor.ctx = &inputContext;
    accessor.get = &getMd5Input;
    accessor.get_run = &getMd5InputRun;

    Md5SinkContext sinkContext{
        output,
        container.get(),
        UnsafeStringContainer::GetOffsets(container.get()),
        0,
        numRows};
    OmniSubOpMd5OutputSink sink{};
    sink.ctx = &sinkContext;
    sink.reserve_hex = &reserveMd5Hex;
    sink.commit_rows = &commitMd5Rows;
    sink.finish = &finishMd5Rows;

    OmniSubOpMd5BatchArgs args{};
    args.num_rows = numRows;
    args.min_multibuffer_rows = 8;
    args.input = accessor;
    args.output = sink;
    const int32_t rc = omni_subop_md5_batch(&args);
#ifdef OMNI_SUBOP_TEST_INJECTION
    md5AdapterTestState.lastStatus = rc;
#endif
    return rc;
}

} // namespace omni::subop::omniruntime

#endif // OMNI_SUBOP_ADAPTER_OMNIRUNTIME_MD5_H
