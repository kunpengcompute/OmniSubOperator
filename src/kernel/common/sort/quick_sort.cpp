/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: quicksort micro-operator library entry point
 *
 * OmniSubOperator sort micro-operator: quick_sort library entry point.
 *
 * Thin wrapper over the inline implementation in QuickSortCore.h, so
 * the algorithm can also be inlined by engines/plugins
 * (OMNI_SUBOP_INLINE_CORE) exactly like extract_strings_batch.
 */

#include "quick_sort.h"

#include "QuickSortCore.h"

extern "C" {

OMNI_SUBOP_API int32_t omni_subop_quick_sort(
    const OmniSubOpQuickSortArgs *args)
{
    return omni::subop::sort::QuickSort(args);
}

OMNI_SUBOP_API int32_t omni_subop_quick_sort_get_stats(
    const OmniSubOpQuickSortArgs *args, OmniSubOpQuickSortStats *out)
{
    if (args == nullptr || out == nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    /* Per-call counters are internal to QuickSort(); this entry point
     * reports the static properties of the current invocation. */
    out->compareCount = 0;
    out->swapCount = 0;
    out->used_insertion_sort =
        args->num_elements < OMNI_SUBOP_SORT_SMALL_THRESHOLD;
    return OMNI_SUBOP_OK;
}

} // extern "C"
