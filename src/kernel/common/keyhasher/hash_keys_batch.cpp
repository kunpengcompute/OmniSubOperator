/*
 * OmniSubOperator - Micro-operator library for OmniRuntime and Velox
 * keyHasher micro-operator: column-form dynamic library export.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "hash_keys_batch.h"
#include "hash_keys_core.h"
#include "version.h"

int32_t omni_subop_hash_keys_batch(
    const OmniSubOpHashKeysArgs* args,
    OmniSubOpHashKeysResult* result) {

    /* Validate args */
    if (!args || !result) return OMNI_SUBOP_ERR_INVALID_ARG;
    if (args->num_rows == 0) return OMNI_SUBOP_OK;  /* Nothing to do */
    if (args->num_rows < 0 || args->num_keys < 1 || !args->keys ||
        !args->hashes) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }

    /* Validate algo (only XXH3 this version) */
    if (args->algo != OMNI_SUBOP_HASH_XXH3) {
        return OMNI_SUBOP_ERR_UNSUPPORTED;
    }

    /* Validate combine strategy */
    if (args->combine != OMNI_SUBOP_COMBINE_PACK_FIXED &&
        args->combine != OMNI_SUBOP_COMBINE_PER_COLUMN) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }

    /* Initialize result */
    result->abi_version = OMNI_SUBOP_ABI_VERSION;
    result->packed_rows = 0;
    result->scalar_rows = 0;
    result->constant_hits = 0;
    result->dictionary_hits = 0;

    /* Dispatch by combine strategy */
    if (args->combine == OMNI_SUBOP_COMBINE_PACK_FIXED) {
        return omni_subop_hash_pack_fixed(args, result);
    } else {
        return omni_subop_hash_per_column(args, result);
    }
}

/* The library-level version/ABI functions are defined exactly once for
 * the whole library (rlev2_batch.cpp, reporting ABI v2 — the highest
 * across the merged micro-operators): two per-operator definitions of
 * the same symbols collide at link time. The declarations in this
 * directory's version.h remain valid. */
