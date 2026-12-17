/*
 * OmniSubOperator - Micro-operator library for OmniRuntime and Velox
 * Hash primitive: XXH3_64bits wrapper (vendored from xxhash, same source
 * as velox opDev branch for bit-identical reproduction).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_HASH_PRIMITIVES_H
#define OMNI_SUBOP_HASH_PRIMITIVES_H

#include <stddef.h>
#include <stdint.h>

/* xxhash.h is vendored alongside this file; the define silences its
 * "already included" guard when both engine and plugin inline it. */
#define XXH_INLINE_ALL
#include "xxhash.h"
#undef XXH_INLINE_ALL

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * XXH3_64bits wrapper — the sole hash primitive for the keyHasher
 * micro-operator (design doc §6.4, D2). All hash computation in the
 * kernel goes through this thin wrapper to keep the call site auditable
 * and the vendored version pinned.
 * ---------------------------------------------------------------------------
 */

static inline uint64_t omni_subop_xxh3_64(const void* input, size_t length) {
    return XXH3_64bits(input, length);
}

static inline uint64_t omni_subop_xxh3_64_seed(const void* input, size_t length,
                                                uint64_t seed) {
    return XXH3_64bits_withSeed(input, length, seed);
}

/* Null-column hash constant used in PER_COLUMN mode (same value as
 * opDev kNullColumnHash = 0, HashTable.cpp). This is NOT a primitive
 * call; it is a placeholder written directly into the per-column hash
 * slot when the column value is null. */
#define OMNI_SUBOP_NULL_COLUMN_HASH 0

#ifdef __cplusplus
}
#endif

#endif /* OMNI_SUBOP_HASH_PRIMITIVES_H */
