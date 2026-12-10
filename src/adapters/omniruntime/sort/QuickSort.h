/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: OmniOperator adapter for the quicksort micro-operator
 *
 * OmniSubOperator OmniOperator (omniruntime) adapter for the quicksort
 * micro-operator.
 *
 * Include this header from an OmniOperator translation unit
 * (core/src/operator/pages_index.cpp at the ColumnarSort dispatch)
 * and link against libomni_subop (or define OMNI_SUBOP_INLINE_CORE
 * to compile the kernel into the TU).
 *
 * API:
 *
 *   1. QuickSortOf<RawType>(...)  — 类型无关的统一入口（推荐）
 *      `if constexpr` 在编译期把 RawType 路由到下面的类型化实现，
 *      没有运行期 switch，未支持的类型由 static_assert 直接报错。
 *
 *   2. QuickSortFloat / QuickSortDouble / QuickSortVarChar /
 *      QuickSortDecimal128 — 类型化薄封装，分别对应 kernel 的
 *      omni_subop_quick_sort_f32/f64/varchar/dec128。可直接调用，也是
 *      单元测试与引擎自定义路由（如 Omni 的 Decimal128）的接入点。
 *
 * 语义：使用 kernel 固定的 Spark 对齐语义（NaN=最大、NaN==NaN、-0==+0、
 * 精确比较、varchar 不忽略尾随空格）。需要自定义语义或复合键时，直接在
 * 引擎侧调用 kernel 的通用回调入口 omni_subop_quick_sort
 * （kernel/common/sort/quick_sort.h）；本适配层不再提供回调版封装，避免同一算法
 * 出现两套语义路径。
 *
 * 槽约定与 kernel 一致：values 为 8 字节槽数组（Omni 的 int64_t values[]）；
 * VarChar 额外传 varcharLength；NULL 行必须已由调用方移出 [from, to)。
 */

#ifndef OMNI_SUBOP_ADAPTER_OMNIRUNTIME_QUICK_SORT_H
#define OMNI_SUBOP_ADAPTER_OMNIRUNTIME_QUICK_SORT_H

#include "kernel/common/sort/quick_sort.h"
#include "kernel/common/sort/quick_sort_typed.h"

#if defined(OMNI_SUBOP_INLINE_CORE)
#include "kernel/common/sort/QuickSortCore.h"
#include "kernel/common/sort/QuickSortTypedCore.h"
#endif

#include <cstring>
#include <string_view>
#include <type_traits>
#include <utility>

namespace omni {
namespace subop {
namespace sort {

/* ================================================================== */
/* 类型化薄封装                                                        */
/*                                                                     */
/* 与 kernel 的 per-type C ABI 一一对应，可直接调用，也是 QuickSortOf   */
/* 与引擎自定义路由（Decimal128）的落点。                               */
/* ================================================================== */

inline int32_t QuickSortFloat(int64_t *values, uint64_t *addresses,
                              int32_t from, int32_t to, bool ascending)
{
    if (values == nullptr || addresses == nullptr || from < 0 || to < from) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (to - from <= 1) {
        return OMNI_SUBOP_OK;
    }
#if defined(OMNI_SUBOP_INLINE_CORE)
    const F32Access acc{values, addresses};
    if (ascending) {
        TypedQuickSort<true>(from, to, acc);
    } else {
        TypedQuickSort<false>(from, to, acc);
    }
    return OMNI_SUBOP_OK;
#else
    return omni_subop_quick_sort_f32(values, addresses, from, to,
                                     ascending ? 1 : 0);
#endif
}

inline int32_t QuickSortDouble(int64_t *values, uint64_t *addresses,
                               int32_t from, int32_t to, bool ascending)
{
    if (values == nullptr || addresses == nullptr || from < 0 || to < from) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (to - from <= 1) {
        return OMNI_SUBOP_OK;
    }
#if defined(OMNI_SUBOP_INLINE_CORE)
    const F64Access acc{values, addresses};
    if (ascending) {
        TypedQuickSort<true>(from, to, acc);
    } else {
        TypedQuickSort<false>(from, to, acc);
    }
    return OMNI_SUBOP_OK;
#else
    return omni_subop_quick_sort_f64(values, addresses, from, to,
                                     ascending ? 1 : 0);
#endif
}

inline int32_t QuickSortVarChar(int64_t *values, uint32_t *varcharLength,
                                uint64_t *addresses,
                                int32_t from, int32_t to, bool ascending)
{
    if (values == nullptr || varcharLength == nullptr || addresses == nullptr
        || from < 0 || to < from) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (to - from <= 1) {
        return OMNI_SUBOP_OK;
    }
#if defined(OMNI_SUBOP_INLINE_CORE)
    const VarCharAccess acc{values, varcharLength, addresses};
    if (ascending) {
        TypedQuickSort<true>(from, to, acc);
    } else {
        TypedQuickSort<false>(from, to, acc);
    }
    return OMNI_SUBOP_OK;
#else
    return omni_subop_quick_sort_varchar(values, varcharLength, addresses,
                                         from, to, ascending ? 1 : 0);
#endif
}

inline int32_t QuickSortDecimal128(int64_t *values, uint64_t *addresses,
                                   int32_t from, int32_t to, bool ascending)
{
    if (values == nullptr || addresses == nullptr || from < 0 || to < from) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (to - from <= 1) {
        return OMNI_SUBOP_OK;
    }
#if defined(OMNI_SUBOP_INLINE_CORE)
    const Dec128Access acc{values, addresses};
    if (ascending) {
        TypedQuickSort<true>(from, to, acc);
    } else {
        TypedQuickSort<false>(from, to, acc);
    }
    return OMNI_SUBOP_OK;
#else
    return omni_subop_quick_sort_dec128(values, addresses, from, to,
                                        ascending ? 1 : 0);
#endif
}

/* ================================================================== */
/* 统一入口：编译期路由                                                */
/*                                                                     */
/* QuickSortOf<RawType>() 是类型无关的单一入口。`if constexpr` 在编译期 */
/* 选择上面的类型化实现，运行期没有 switch；未支持的类型由 static_assert */
/* 直接报错，而不是静默走错路径。                                       */
/*                                                                     */
/* 内置支持：double / float / std::string_view。                        */
/* 引擎自定义类型（如 OmniOperator 的 Decimal128）有两种接入方式：       */
/*   1. 直接调用 QuickSortDecimal128(...)                              */
/*   2. 在引擎 TU 内特化：                                              */
/*        namespace omni::subop::sort {                                */
/*        template <> struct QuickSortTraits<omniruntime::type::Decimal128> { */
/*            static constexpr bool kSupported = true;                  */
/*            static int32_t Run(int64_t *v, uint32_t *, uint64_t *a,   */
/*                 int32_t f, int32_t t, bool asc) {                    */
/*                return QuickSortDecimal128(v, a, f, t, asc);          */
/*            }                                                        */
/*        };                                                           */
/*        }                                                            */
/* 整数类型不在本入口内：Omni 走 QuickSortAscSIMD/DescSIMD（见设计文档   */
/* §2.1）。需要标量实现时，在引擎 TU 内特化 QuickSortTraits，或直接调用  */
/* kernel 的通用回调入口 omni_subop_quick_sort（kernel/common/sort/quick_sort.h）。*/
/* ================================================================== */

template <typename T> struct QuickSortTraits {
    static constexpr bool kSupported = false;
};

template <> struct QuickSortTraits<double> {
    static constexpr bool kSupported = true;
    static int32_t Run(int64_t *values, uint32_t */*varcharLength */,
                       uint64_t *addresses, int32_t from, int32_t to,
                       bool ascending)
    {
        return QuickSortDouble(values, addresses, from, to, ascending);
    }
};

template <> struct QuickSortTraits<float> {
    static constexpr bool kSupported = true;
    static int32_t Run(int64_t *values, uint32_t */*varcharLength */,
                       uint64_t *addresses, int32_t from, int32_t to,
                       bool ascending)
    {
        return QuickSortFloat(values, addresses, from, to, ascending);
    }
};

template <> struct QuickSortTraits<std::string_view> {
    static constexpr bool kSupported = true;
    static int32_t Run(int64_t *values, uint32_t *varcharLength,
                       uint64_t *addresses, int32_t from, int32_t to,
                       bool ascending)
    {
        return QuickSortVarChar(values, varcharLength, addresses, from, to,
                                ascending);
    }
};

template <typename> struct AlwaysFalse : std::false_type {};

/*
 * 类型无关入口。RawType 为 Omni 的列类型，ascending 为升序标志。
 * 失败时返回 OMNI_SUBOP_SORT_ *错误码，调用方可回退内建实现。
 */
template <typename RawType>
inline int32_t QuickSortOf(int64_t *values, uint32_t *varcharLength,
                           uint64_t *addresses, int32_t from, int32_t to,
                           bool ascending)
{
    if constexpr (QuickSortTraits<RawType>::kSupported) {
        return QuickSortTraits<RawType>::Run(values, varcharLength, addresses,
                                             from, to, ascending);
    } else {
        static_assert(AlwaysFalse<RawType>::value,
                      "RawType has no typed quicksort path: call "
                      "QuickSortDecimal128()/QuickSortVarChar() directly, "
                      "specialize QuickSortTraits<RawType>, or call the "
                      "kernel's generic omni_subop_quick_sort() for custom "
                      "semantics");
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
}

} // namespace sort
} // namespace subop
} // namespace omni

#endif // OMNI_SUBOP_ADAPTER_OMNIRUNTIME_QUICK_SORT_H
