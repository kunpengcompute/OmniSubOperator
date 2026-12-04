/*
 * OmniSubOperator - Micro-operator library for OmniRuntime and Velox
 * keyHasher micro-operator: row-form dynamic library export.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "hash_keys_rows_batch.h"
#include "hash_keys_core.h"

int32_t omni_subop_hash_keys_rows_batch(
    const OmniSubOpHashRowsArgs* args,
    OmniSubOpHashKeysResult* result) {

    /* Validate args */
    if (!args || !result) return OMNI_SUBOP_ERR_INVALID_ARG;
    if (args->num_rows == 0) return OMNI_SUBOP_OK;  /* Nothing to do */
    if (args->num_rows < 0 || args->num_keys < 1 || !args->rows ||
        !args->cols || !args->hashes) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }

    /* Validate algo (only XXH3 this version) */
    if (args->algo != OMNI_SUBOP_HASH_XXH3) {
        return OMNI_SUBOP_ERR_UNSUPPORTED;
    }

    /* Non-FIXED columns require the adapter pre-hash matrix (varlen is
     * normalized by the adapter, complex is pre-hashed there — design doc
     * §6.4.3). Fail fast instead of producing hashes that cannot match the
     * column form. */
    for (int32_t c = 0; c < args->num_keys; c++) {
        if (args->cols[c].col_type != OMNI_SUBOP_COL_FIXED &&
            !args->prehashed) {
            return OMNI_SUBOP_ERR_INVALID_ARG;
        }
    }

    /* Initialize result */
    result->abi_version = OMNI_SUBOP_ABI_VERSION;
    result->packed_rows = 0;
    result->scalar_rows = 0;
    result->constant_hits = 0;
    result->dictionary_hits = 0;

    return omni_subop_hash_rows_core(args, result);
}
