/*
 * OmniOperator adapter for omni_subop_md5_concat_ws_batch.
 */

#ifndef OMNI_SUBOP_ADAPTER_OMNIRUNTIME_MD5_CONCAT_WS_H
#define OMNI_SUBOP_ADAPTER_OMNIRUNTIME_MD5_CONCAT_WS_H

#include "adapters/omniruntime/Md5.h"
#include "kernel/md5_concat_ws.h"

#include <vector>

namespace omni::subop::omniruntime {

inline int32_t Md5ConcatWs(
    const std::vector<BaseVector*>& inputs,
    int32_t numRows,
    OmniMd5StringVector* output) {
    if (inputs.empty() || numRows < 0 || output == nullptr ||
        output->GetSize() < numRows ||
        inputs.size() - 1 > std::numeric_limits<uint32_t>::max()) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    for (auto* input : inputs) {
        if (input == nullptr || input->GetSize() < numRows) {
            return OMNI_SUBOP_ERR_INVALID_ARG;
        }
    }
#ifdef OMNI_SUBOP_TEST_INJECTION
    ++md5AdapterTestState.adapterCalls;
    md5AdapterTestState.lastStatus = OMNI_SUBOP_ERR_INTERNAL;
    if (md5TestModeIs("adapter_exception")) {
        throw std::runtime_error("injected Omni fused adapter exception");
    }
    if (md5TestModeIs("core_failure")) {
        return OMNI_SUBOP_ERR_INTERNAL;
    }
#endif

    auto container = UnsafeStringVector::GetContainer(output);

    Md5InputContext separatorContext{inputs[0]};
    OmniSubOpMd5InputAccessor separator{};
    separator.ctx = &separatorContext;
    separator.get = &getMd5Input;
    separator.get_run = &getMd5InputRun;

    std::vector<Md5InputContext> dataContexts;
    std::vector<OmniSubOpMd5InputAccessor> dataAccessors;
    dataContexts.reserve(inputs.size() - 1);
    dataAccessors.reserve(inputs.size() - 1);
    for (size_t i = 1; i < inputs.size(); ++i) {
        dataContexts.push_back(Md5InputContext{inputs[i]});
    }
    for (auto& context : dataContexts) {
        OmniSubOpMd5InputAccessor accessor{};
        accessor.ctx = &context;
        accessor.get = &getMd5Input;
        accessor.get_run = &getMd5InputRun;
        dataAccessors.push_back(accessor);
    }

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

    OmniSubOpMd5ConcatWsArgs args{};
    args.num_rows = numRows;
    args.separator_is_constant =
        inputs[0]->GetEncoding() == OMNI_ENCODING_CONST ? 1 : 0;
    args.separator = separator;
    args.num_data_args = static_cast<uint32_t>(dataAccessors.size());
    args.data_args =
        dataAccessors.empty() ? nullptr : dataAccessors.data();
    args.output = sink;
    const int32_t rc = omni_subop_md5_concat_ws_batch(&args);
#ifdef OMNI_SUBOP_TEST_INJECTION
    md5AdapterTestState.lastStatus = rc;
#endif
    return rc;
}

} // namespace omni::subop::omniruntime

#endif // OMNI_SUBOP_ADAPTER_OMNIRUNTIME_MD5_CONCAT_WS_H
