/*
 * OmniSubOperator - Micro-operator library for OmniRuntime and Velox
 * nextBatch-skipPending micro-operator: dynamic library export.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "rlev2_batch.h"
#include "rlev2_core.h"

extern "C" {

int32_t omni_subop_rlev2_next_batch(
    OmniSubOpRlev2State* st,
    int64_t* out,
    int32_t num_values,
    int32_t* out_num) {
    if (st == nullptr || out_num == nullptr || num_values < 0 ||
        (num_values > 0 && out == nullptr)) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (num_values == 0) {
        *out_num = 0;
        return OMNI_SUBOP_OK;
    }
    if (st->buf_start == nullptr || st->buf_end == nullptr ||
        st->buf_end < st->buf_start) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    return omni_subop_rlev2_next_batch_impl(st, out, num_values, out_num);
}

int32_t omni_subop_rlev2_skip_values(
    OmniSubOpRlev2State* st,
    uint64_t num_values,
    uint64_t* out_skipped) {
    if (st == nullptr || out_skipped == nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (num_values == 0) {
        *out_skipped = 0;
        return OMNI_SUBOP_OK;
    }
    if (st->buf_start == nullptr || st->buf_end == nullptr ||
        st->buf_end < st->buf_start) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    return omni_subop_rlev2_skip_values_impl(st, num_values, out_skipped);
}

uint32_t omni_subop_abi_version(void) {
    return OMNI_SUBOP_ABI_VERSION;
}

const char* omni_subop_version_string(void) {
    return "0.1.0";
}

} /* extern "C" */
