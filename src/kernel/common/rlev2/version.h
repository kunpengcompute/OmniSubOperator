/*
 * OmniSubOperator - Micro-operator library for OmniRuntime and Velox
 * Library version and ABI version query.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_VERSION_H
#define OMNI_SUBOP_VERSION_H

#include "kernel/common/export.h"

#define OMNI_SUBOP_VERSION_MAJOR 0
#define OMNI_SUBOP_VERSION_MINOR 1
#define OMNI_SUBOP_VERSION_PATCH 0

/* ABI version: bump when any public struct layout changes.
 * v2: adds the rlev2_batch micro-operator (OmniSubOpRlev2State +
 * omni_subop_rlev2_next_batch / omni_subop_rlev2_skip_values with the
 * OMNI_SUBOP_NEED_INPUT continuation contract). Existing interfaces are
 * unchanged. */
#define OMNI_SUBOP_ABI_VERSION 2

#ifdef __cplusplus
extern "C" {
#endif

/* Returns the ABI version this library was built with.
 * Callers should compare against the header they compiled with. */
OMNI_SUBOP_API uint32_t omni_subop_abi_version(void);

/* Returns a static string "major.minor.patch" of the library version. */
OMNI_SUBOP_API const char* omni_subop_version_string(void);

#ifdef __cplusplus
}
#endif

#endif /* OMNI_SUBOP_VERSION_H */
