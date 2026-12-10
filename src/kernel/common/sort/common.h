/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: sort micro-operator ABI version and algorithm thresholds
 *
 * OmniSubOperator sort micro-operator: shared ABI version and algorithm
 * thresholds. All sort kernel headers include this file.
 *
 * The return codes live in the project-wide shared header
 * kernel/common/error_code.h (OMNI_SUBOP_OK / OMNI_SUBOP_ERR_*), the same
 * family the string micro-operators use; it is included here so that every
 * sort header keeps getting them transitively.
 */

#ifndef OMNI_SUBOP_SORT_COMMON_H
#define OMNI_SUBOP_SORT_COMMON_H

#include "kernel/common/error_code.h"
#include "kernel/common/export.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Algorithm thresholds. Values match both engines' existing implementations:
 *   Omni pages_index.cpp: QUICK_SORT_SMALL_LEN = 7
 *   velox PrefixSortAlgorithm.h: kSmallSort = 7, kMediumSort = 40
 */
#define OMNI_SUBOP_SORT_SMALL_THRESHOLD 7
#define OMNI_SUBOP_SORT_MEDIUM_THRESHOLD 40

#ifdef __cplusplus
} // extern "C"
#endif

#endif // OMNI_SUBOP_SORT_COMMON_H
