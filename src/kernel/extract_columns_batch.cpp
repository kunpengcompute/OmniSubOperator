/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: multi-column batch string extraction micro-operator entry point
 *
 * A thin wrapper over the inline core in ExtractColumnsBatchCore.h, for
 * engines that link the library instead of inlining the core.
 */

#include "kernel/extract_columns_batch.h"
#include "kernel/ExtractColumnsBatchCore.h"

extern "C" OMNI_SUBOP_API int32_t omni_subop_extract_columns_batch(
        const OmniSubOpExtractColumnsArgs *args,
        OmniSubOpExtractStringsResult *results)
{
    return ::omni::subop::core::ExtractColumnsBatch(args, results);
}
