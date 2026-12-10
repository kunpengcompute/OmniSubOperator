/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: per-datatype quicksort inline core
 *
 * OmniSubOperator sort micro-operator: inline core of the per-datatype
 * quicksort paths.
 *
 * The algorithm itself is NOT duplicated here: TypedQuickSort() binds the
 * datatype's accessor to a set of inline lambdas and calls the shared
 * QuickSort3WayCore() (QuickSortCore.h). Because the lambdas are concrete
 * types (not function pointers) the compiler inlines the comparison and the
 * swap into the partition loop, which is exactly what OmniOperator's
 * per-type QuickSort *implementations achieve with their own templates.
 *
 * Used by:
 *   - kernel/common/sort/quick_sort_typed.cpp  (the C ABI entry points)
 *   - adapters/.../sort/QuickSort.h    (OMNI_SUBOP_INLINE_CORE)
 */

#ifndef OMNI_SUBOP_QUICK_SORT_TYPED_CORE_H
#define OMNI_SUBOP_QUICK_SORT_TYPED_CORE_H

#include <cmath>
#include <cstring>
#include <cstdint>
#include <utility>

#include "common.h"
#include "QuickSortCore.h"

namespace omni {
namespace subop {
namespace sort {

/* ------------------------------------------------------------------ */
/* 8-byte slot access                                                   */
/* ------------------------------------------------------------------ */

inline double SlotLoadF64(const int64_t *keys, int32_t i)
{
    double v;
    std::memcpy(&v, &keys[i], sizeof(double));
    return v;
}

/* OmniOperator stores a float in the low 4 bytes of the 8-byte slot. */
inline float SlotLoadF32(const int64_t *keys, int32_t i)
{
    float v;
    std::memcpy(&v, &keys[i], sizeof(float));
    return v;
}

inline const void *SlotLoadPtr(const int64_t *keys, int32_t i)
{
    return reinterpret_cast<const void *>(keys[i]);
}

/* ------------------------------------------------------------------ */
/* floating-point comparison (Spark-aligned semantics)                  */
/*                                                                      */
/* NaN is the maximum, NaN == NaN, -0 == +0, and the comparison is       */
/* exact (no epsilon). Mirrors the fix applied to OmniOperator's          */
/* DoubleCompare / FloatCompare and the total-order encoding used by the  */
/* velox prefix sort.                                                    */
/* ------------------------------------------------------------------ */

inline int32_t CompareF64(double a, double b)
{
    const bool an = std::isnan(a);
    const bool bn = std::isnan(b);
    if (an || bn) {
        if (an &&bn) {
            return 0;
        }
        return an ? 1 : -1;
    }
    if (a == b) { /* also true for -0.0 vs +0.0 */
        return 0;
    }
    return a < b ? -1 : 1;
}

inline int32_t CompareF32(float a, float b)
{
    const bool an = std::isnan(a);
    const bool bn = std::isnan(b);
    if (an || bn) {
        if (an &&bn) {
            return 0;
        }
        return an ? 1 : -1;
    }
    if (a == b) {
        return 0;
    }
    return a < b ? -1 : 1;
}

/* ------------------------------------------------------------------ */
/* 128-bit two's-complement decimal                                     */
/*                                                                      */
/* Layout is byte-compatible with OmniOperator Decimal128                 */
/* ({ uint64_t lowBits; int64_t highBits; }). Comparing (high, low) as    */
/* (signed, unsigned) is equivalent to a signed 128-bit compare.          */
/* ------------------------------------------------------------------ */

struct Dec128Value {
    uint64_t low;
    int64_t high;
};

inline int32_t CompareDec128(const Dec128Value &a, const Dec128Value &b)
{
    if (a.high != b.high) {
        return a.high < b.high ? -1 : 1;
    }
    if (a.low != b.low) {
        return a.low < b.low ? -1 : 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* varchar comparison: memcmp over the common prefix, then length       */
/* (trailing spaces are significant - no padding semantics)             */
/* ------------------------------------------------------------------ */

inline int32_t CompareVarChar(const char *a, uint32_t alen,
                             const char *b, uint32_t blen)
{
    const uint32_t n = alen < blen ? alen : blen;
    if (n != 0) {
        const int cmp = std::memcmp(a, b, n);
        if (cmp != 0) {
            return cmp < 0 ? -1 : 1;
        }
    }
    if (alen == blen) {
        return 0;
    }
    return alen < blen ? -1 : 1;
}

/* ================================================================== */
/* Accessors                                                            */
/*                                                                      */
/* Each accessor exposes:                                               */
/*   using Pivot = ...;                                                 */
/*   Pivot pivot(int32_t i) const;              值拷贝（pivot 不参与 swap）*/
/*   int32_t rawCmp(int32_t i, int32_t j) const;         自然序比较      */
/*   int32_t rawCmpPivot(int32_t i, const Pivot &) const;                */
/*   void swap(int32_t i, int32_t j) const;                              */
/*   void rangeSwap(int32_t i, int32_t j, int32_t n) const;              */
/* ================================================================== */

struct F64Access {
    using Pivot = double;

    int64_t *keys;
    uint64_t *addresses;

    Pivot pivot(int32_t i) const { return SlotLoadF64(keys, i); }
    int32_t rawCmp(int32_t i, int32_t j) const
    {
        return CompareF64(SlotLoadF64(keys, i), SlotLoadF64(keys, j));
    }
    int32_t rawCmpPivot(int32_t i, const Pivot &p) const
    {
        return CompareF64(SlotLoadF64(keys, i), p);
    }
    void swap(int32_t i, int32_t j) const
    {
        std::swap(keys[i], keys[j]);
        std::swap(addresses[i], addresses[j]);
    }
    void rangeSwap(int32_t i, int32_t j, int32_t n) const
    {
        for (int32_t k = 0; k < n; ++k) {
            swap(i + k, j + k);
        }
    }
};

struct F32Access {
    using Pivot = float;

    int64_t *keys;
    uint64_t *addresses;

    Pivot pivot(int32_t i) const { return SlotLoadF32(keys, i); }
    int32_t rawCmp(int32_t i, int32_t j) const
    {
        return CompareF32(SlotLoadF32(keys, i), SlotLoadF32(keys, j));
    }
    int32_t rawCmpPivot(int32_t i, const Pivot &p) const
    {
        return CompareF32(SlotLoadF32(keys, i), p);
    }
    /* The slot is always 8 bytes wide (OmniOperator representation); the
     * upper half is zero for float values, so swapping the whole slot is
     * both correct and simpler than a 4-byte swap. */
    void swap(int32_t i, int32_t j) const
    {
        std::swap(keys[i], keys[j]);
        std::swap(addresses[i], addresses[j]);
    }
    void rangeSwap(int32_t i, int32_t j, int32_t n) const
    {
        for (int32_t k = 0; k < n; ++k) {
            swap(i + k, j + k);
        }
    }
};

struct Dec128Access {
    using Pivot = Dec128Value;

    int64_t *keys;
    uint64_t *addresses;

    static Dec128Value Load(const int64_t *k, int32_t i)
    {
        Dec128Value v{0, 0};
        std::memcpy(&v, reinterpret_cast<const void *>(k[i]), sizeof(Dec128Value));
        return v;
    }
    Pivot pivot(int32_t i) const { return Load(keys, i); }
    int32_t rawCmp(int32_t i, int32_t j) const
    {
        return CompareDec128(Load(keys, i), Load(keys, j));
    }
    int32_t rawCmpPivot(int32_t i, const Pivot &p) const
    {
        return CompareDec128(Load(keys, i), p);
    }
    /* The slot holds a pointer to the 128-bit value; only the pointer is
     * swapped (matches OmniOperator's values[] swap). */
    void swap(int32_t i, int32_t j) const
    {
        std::swap(keys[i], keys[j]);
        std::swap(addresses[i], addresses[j]);
    }
    void rangeSwap(int32_t i, int32_t j, int32_t n) const
    {
        for (int32_t k = 0; k < n; ++k) {
            swap(i + k, j + k);
        }
    }
};

struct VarCharAccess {
    struct Pivot {
        const char *data;
        uint32_t len;
    };

    int64_t *keys;
    /* Parallel to keys: the lengths are permuted together with the key slot
     * and the address (see swap below), so this must be mutable. */
    uint32_t *lengths;
    uint64_t *addresses;

    Pivot pivot(int32_t i) const
    {
        return Pivot{static_cast<const char *>(SlotLoadPtr(keys, i)), lengths[i]};
    }
    int32_t rawCmp(int32_t i, int32_t j) const
    {
        return CompareVarChar(static_cast<const char *>(SlotLoadPtr(keys, i)), lengths[i],
                              static_cast<const char *>(SlotLoadPtr(keys, j)), lengths[j]);
    }
    int32_t rawCmpPivot(int32_t i, const Pivot &p) const
    {
        return CompareVarChar(static_cast<const char *>(SlotLoadPtr(keys, i)), lengths[i],
                              p.data, p.len);
    }
    /* varchar carries a third parallel array (the lengths), which must be
     * swapped together with the key slot and the address. */
    void swap(int32_t i, int32_t j) const
    {
        std::swap(keys[i], keys[j]);
        std::swap(lengths[i], lengths[j]);
        std::swap(addresses[i], addresses[j]);
    }
    void rangeSwap(int32_t i, int32_t j, int32_t n) const
    {
        for (int32_t k = 0; k < n; ++k) {
            swap(i + k, j + k);
        }
    }
};

/* ================================================================== */
/* TypedQuickSort: bind the accessor to inline lambdas and run the      */
/* shared 3-way quicksort core.                                         */
/* ================================================================== */

/* Applies the sort direction to a natural-order comparison result.
 * A compile-time constant, so the partition loop specializes per
 * direction instead of branching per comparison. */
template <bool Ascending>
inline int32_t ApplyDirection(int32_t cmp)
{
    return Ascending ? cmp : -cmp;
}

template <bool Ascending, typename Access>
inline void TypedQuickSort(int32_t from, int32_t to, const Access &acc)
{
    using Pivot = typename Access::Pivot;

    /* Value-copied pivot (as in OmniOperator's per-type implementations):
     * the accessor's pivot() copies the key so swaps cannot invalidate it. */
    Pivot pivotBuf{};

    auto getKey = [&acc](int32_t i, void *buf) {
        *static_cast<Pivot *>(buf) = acc.pivot(i);
    };
    auto cmpKey = [&acc](int32_t i, const void *buf) -> int32_t {
        return ApplyDirection<Ascending>(
            acc.rawCmpPivot(i, *static_cast<const Pivot *>(buf)));
    };
    auto cmp = [&acc](int32_t i, int32_t j) -> int32_t {
        return ApplyDirection<Ascending>(acc.rawCmp(i, j));
    };
    auto swapFn = [&acc](int32_t i, int32_t j) { acc.swap(i, j); };
    auto rangeSwap = [&acc](int32_t i, int32_t j, int32_t n) {
        acc.rangeSwap(i, j, n);
    };

    QuickSort3WayCore(from, to, getKey, cmpKey, cmp, swapFn, rangeSwap,
                      static_cast<void *>(&pivotBuf));
}

} // namespace sort
} // namespace subop
} // namespace omni

#endif // OMNI_SUBOP_QUICK_SORT_TYPED_CORE_H
