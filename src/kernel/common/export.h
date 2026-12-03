/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: export macro definitions
 *
 * OmniSubOperator: shared micro-operator library for native engines
 * (velox / OmniOperator). Export macro definitions.
 *
 * The macros are language neutral so the same header can be included from C
 * and C++ translation units.
 */

#ifndef OMNI_SUBOP_EXPORT_H
#define OMNI_SUBOP_EXPORT_H

#if defined(OMNI_SUBOP_BUILD) && defined(__GNUC__)
#define OMNI_SUBOP_API __attribute__((visibility("default")))
#else
#define OMNI_SUBOP_API
#endif

#ifdef __cplusplus
#define OMNI_SUBOP_NOEXCEPT noexcept
#else
#define OMNI_SUBOP_NOEXCEPT
#endif

#endif // OMNI_SUBOP_EXPORT_H
