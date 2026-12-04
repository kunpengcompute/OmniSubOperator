/*
 * OmniSubOperator - keyHasher micro-operator
 * OmniOperator adapter: translates engine decoded key columns (serialize /
 * multi-column path) into the C ABI KeyColumn[], plus the schema-based
 * coverage decision for that path (design doc §6.4.2 D2-b, App-C #4).
 *
 * Compiled into the OmniOperator engine under OMNI_SUBOP_ENABLED (header
 * only; includes engine headers and therefore must NOT be included by the
 * kernel). The engine-side glue (omni_subop_hash_hook.cpp) includes this
 * header — it is the only translation between omniruntime DecodedVector
 * and the C ABI, shared by every hash production site of the serialized
 * path so that all sites produce identical math (same-table-same-source).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_ADAPTER_OMNIRUNTIME_HASH_KEYS_BATCH_H
#define OMNI_SUBOP_ADAPTER_OMNIRUNTIME_HASH_KEYS_BATCH_H

#include <stddef.h>
#include <stdint.h>
#include <string_view>
#include <vector>

#include "type/data_type.h"
#include "vector/decoded_vector.h"

/* OmniSubOperator C ABI */
#include "kernel/common/keyhasher/hash_keys_batch.h"

namespace omni_subop {
namespace omniruntime_adapter {

/* ---------------------------------------------------------------------------
 * Coverage decision for the serialized/multi-column path — pure schema
 * function (design doc §6.4.2): fixed-width and VARCHAR-family key columns
 * are covered (kernel packs them directly); complex types (ARRAY/MAP/ROW)
 * stay on the native fold for now (engine-specific complex hash, deferred).
 * Table-level constant: answer only depends on the key schema.
 * --------------------------------------------------------------------------- */
inline bool IsCoveredSerKeySchema(const std::vector<int32_t>& keyTypeIds) {
    for (int32_t id : keyTypeIds) {
        switch (id) {
            case omniruntime::type::OMNI_BOOLEAN:
            case omniruntime::type::OMNI_BYTE:
            case omniruntime::type::OMNI_SHORT:
            case omniruntime::type::OMNI_INT:
            case omniruntime::type::OMNI_LONG:
            case omniruntime::type::OMNI_FLOAT:
            case omniruntime::type::OMNI_DOUBLE:
            case omniruntime::type::OMNI_DATE32:
            case omniruntime::type::OMNI_DATE64:
            case omniruntime::type::OMNI_TIME32:
            case omniruntime::type::OMNI_TIME64:
            case omniruntime::type::OMNI_TIMESTAMP:
            case omniruntime::type::OMNI_DECIMAL64:
            case omniruntime::type::OMNI_DECIMAL128:
            case omniruntime::type::OMNI_VARCHAR:
            case omniruntime::type::OMNI_CHAR:
            case omniruntime::type::OMNI_VARBINARY:
                continue;
            default:
                return false;  /* ARRAY/MAP/ROW and anything else: native */
        }
    }
    return true;
}

/* Fixed-width element size per data type id (bytes). 0 = not fixed. */
inline int32_t FixedElementSize(int32_t typeId) {
    switch (typeId) {
        case omniruntime::type::OMNI_BOOLEAN:
        case omniruntime::type::OMNI_BYTE:      return 1;
        case omniruntime::type::OMNI_SHORT:     return 2;
        case omniruntime::type::OMNI_INT:
        case omniruntime::type::OMNI_DATE32:
        case omniruntime::type::OMNI_TIME32:
        case omniruntime::type::OMNI_FLOAT:     return 4;
        case omniruntime::type::OMNI_LONG:
        case omniruntime::type::OMNI_DATE64:
        case omniruntime::type::OMNI_TIME64:
        case omniruntime::type::OMNI_TIMESTAMP:
        case omniruntime::type::OMNI_DOUBLE:
        case omniruntime::type::OMNI_DECIMAL64: return 8;
        case omniruntime::type::OMNI_DECIMAL128: return 16;
        default:                   return 0;
    }
}

/* Typed flat-values pointer per element width. DecodedVector::FlatValues<T>()
 * is valid for FLAT and DICTIONARY (dict body) layouts of fixed types. */
inline const void* FixedFlatValues(const omniruntime::vec::DecodedVector& d,
                                   int32_t width) {
    switch (width) {
        case 1:  return d.FlatValues<int8_t>();
        case 2:  return d.FlatValues<int16_t>();
        case 4:  return d.FlatValues<int32_t>();
        case 8:  return d.FlatValues<int64_t>();
        case 16: return d.FlatValues<omniruntime::type::Decimal128>();
        default: return nullptr;
    }
}

/* ---------------------------------------------------------------------------
 * Scratch buffers owned per batch call; pointers handed to the kernel stay
 * alive until the call returns.
 * --------------------------------------------------------------------------- */
struct SerKeyScratch {
    std::vector<OmniSubOpKeyColumn> columns;
    /* VARLEN columns: per-row string descriptors (row-major, FLAT layout) */
    std::vector<std::vector<OmniSubOpStringRef>> varlenRefs;
    /* CONSTANT fixed columns: single-value staging (decoded const value) */
    std::vector<std::vector<unsigned char>> constVals;
    /* Sliced null bitmaps when rowBegin is not bitmap-aligned (per column) */
    std::vector<std::vector<unsigned char>> nullBits;
};

/*
 * Column-form translation: decoded key columns -> KeyColumn[].
 *
 * Fixed-width columns are zero-copy through the decoded layout tri-form
 * (FLAT/DICTIONARY values+indices, CONSTANT staged value); VARCHAR-family
 * columns are translated to row-major OmniSubOpStringRef descriptors with
 * a FLAT layout (constant/dictionary resolved per row; the strings
 * themselves stay in the vector's contiguous storage, no copy).
 *
 * Rows are hashed from the absolute range [rowBegin, rowBegin + numRows):
 * FLAT value pointers are offset in place, DICTIONARY indices arrays are
 * offset in place, and null bitmaps are re-sliced into local bytes when
 * rowBegin is not bitmap-aligned. Pass rowBegin = 0 for full-range calls.
 *
 * Null bitmap: omniruntime null bits use 1 = null, matching the C ABI.
 * All sites of the serialized path MUST go through this one translation so
 * their hashes are identical by construction (design §7).
 *
 * Returns the combine strategy for the caller to pass to the kernel.
 */
inline OmniSubOpCombine FillSerKeyColumns(
        const omniruntime::vec::DecodedVector* decodedCols,
        const std::vector<int32_t>& keyTypeIds,
        int32_t rowBegin,
        int32_t numRows,
        SerKeyScratch& scratch) {

    using omniruntime::vec::DVecLayout;
    const int32_t numKeys = static_cast<int32_t>(keyTypeIds.size());
    scratch.columns.assign(numKeys, OmniSubOpKeyColumn{});
    scratch.varlenRefs.resize(numKeys);
    scratch.constVals.resize(numKeys);
    scratch.nullBits.resize(numKeys);

    bool allFixed = true;
    for (int32_t i = 0; i < numKeys; ++i) {
        auto& d = decodedCols[i];
        auto& c = scratch.columns[i];
        const int32_t typeId = keyTypeIds[i];
        const int32_t width = FixedElementSize(typeId);
        const auto layout = d.GetLayout();

        c.indices = nullptr;
        c.dict_size = 0;
        if (d.HasNull()) {
            const uint8_t* srcNulls = reinterpret_cast<const uint8_t*>(d.Nulls());
            if ((rowBegin & 7) == 0) {
                /* byte-aligned: offset the bitmap in place */
                c.nulls = srcNulls + (rowBegin >> 3);
                c.has_nulls = 1;
            } else {
                /* unaligned: re-slice into local bytes */
                auto& bits = scratch.nullBits[i];
                bits.assign(static_cast<size_t>(numRows + 7) / 8, 0);
                for (int32_t r = 0; r < numRows; ++r) {
                    size_t abs = static_cast<size_t>(rowBegin + r);
                    if (srcNulls[abs >> 3] & (1u << (abs & 7))) {
                        bits[static_cast<size_t>(r) >> 3] |=
                            static_cast<unsigned char>(1u << (r & 7));
                    }
                }
                c.nulls = bits.data();
                c.has_nulls = 1;
            }
        } else {
            c.nulls = nullptr;
            c.has_nulls = 0;
        }

        if (width > 0) {
            c.col_type = OMNI_SUBOP_COL_FIXED;
            c.element_size = width;
            if (layout == DVecLayout::Constant) {
                /* stage the single constant value so values points at it */
                auto& stage = scratch.constVals[i];
                stage.resize(width);
                switch (width) {
                    case 1: *reinterpret_cast<int8_t*>(stage.data()) =
                        d.GetConstValue<int8_t>(); break;
                    case 2: *reinterpret_cast<int16_t*>(stage.data()) =
                        d.GetConstValue<int16_t>(); break;
                    case 4: *reinterpret_cast<int32_t*>(stage.data()) =
                        d.GetConstValue<int32_t>(); break;
                    case 8: *reinterpret_cast<int64_t*>(stage.data()) =
                        d.GetConstValue<int64_t>(); break;
                    case 16: {
                        auto v = d.GetConstValue<omniruntime::type::Decimal128>();
                        memcpy(stage.data(), &v, 16);
                        break;
                    }
                    default: break;
                }
                c.layout = OMNI_SUBOP_KEY_CONSTANT;
                c.values = stage.data();
            } else if (layout == DVecLayout::Flat) {
                c.layout = OMNI_SUBOP_KEY_FLAT;
                c.values = static_cast<const unsigned char*>(
                              FixedFlatValues(d, width)) +
                          static_cast<size_t>(rowBegin) * width;
            } else {  /* Dictionary: values = dict body, indices resolve rows */
                c.layout = OMNI_SUBOP_KEY_DICTIONARY;
                c.values = FixedFlatValues(d, width);
                c.indices = d.Ids() + rowBegin;
                c.dict_size = d.Base()->GetSize();
            }
        } else {
            /* VARCHAR family: row-major string descriptors, FLAT layout.
             * DecodedVector::GetValue<string_view> is only safe for the
             * DICTIONARY layout — its FLAT branch raw-casts the vector to
             * Vector<string_view>, but flat string vectors are
             * Vector<LargeStringContainer<std::string_view>> (see
             * NativeAndVectorType) and would be misread. Use the typed
             * vector APIs directly, mirroring the engine's probe-side
             * SerHashVarcharCol dispatch. */
            c.col_type = OMNI_SUBOP_COL_VARLEN;
            c.element_size = 0;
            c.layout = OMNI_SUBOP_KEY_FLAT;
            allFixed = false;
            auto& refs = scratch.varlenRefs[i];
            refs.resize(numRows);
            auto* base = d.Base();
            if (layout == DVecLayout::Constant) {
                /* Constant layout: route through DecodedVector::GetValue —
                 * the engine's own typed accessor for the layout — instead
                 * of raw-casting d.Base() (the underlying vector type is
                 * not guaranteed to be ConstVector<string_view>). */
                for (int32_t r = 0; r < numRows; ++r) {
                    auto sv = d.GetValue<std::string_view>(rowBegin + r);
                    refs[r].data = reinterpret_cast<const char*>(sv.data());
                    refs[r].size = static_cast<uint32_t>(sv.size());
                }
            } else if (layout == DVecLayout::Dictionary) {
                auto* v = static_cast<omniruntime::vec::Vector<
                    omniruntime::vec::DictionaryContainer<std::string_view>>*>(base);
                for (int32_t r = 0; r < numRows; ++r) {
                    auto sv = v->GetValue(rowBegin + r);
                    refs[r].data = reinterpret_cast<const char*>(sv.data());
                    refs[r].size = static_cast<uint32_t>(sv.size());
                }
            } else {
                auto* v = static_cast<omniruntime::vec::Vector<
                    omniruntime::vec::LargeStringContainer<std::string_view>>*>(base);
                for (int32_t r = 0; r < numRows; ++r) {
                    auto sv = v->GetValue(rowBegin + r);
                    refs[r].data = reinterpret_cast<const char*>(sv.data());
                    refs[r].size = static_cast<uint32_t>(sv.size());
                }
            }
            c.values = refs.data();
        }
    }
    return allFixed ? OMNI_SUBOP_COMBINE_PACK_FIXED
                    : OMNI_SUBOP_COMBINE_PER_COLUMN;
}

/*
 * Row-form gather for build-side hashing: KeyColumn[] from RowContainer
 * rows (the stored build rows). Produces the SAME math as FillSerKeyColumns
 * for the same tuple: fixed columns gather raw value bytes row-major
 * (FLAT), varchar gathers stored strings, null bitmaps built per column.
 * Used by the join serialized build path so build and probe hashes agree.
 */
template <typename RowNullFn, typename RowFixedFn, typename RowVarcharFn>
inline OmniSubOpCombine FillSerKeyColumnsFromRows(
        int32_t numRows,
        const std::vector<int32_t>& keyTypeIds,
        SerKeyScratch& scratch,
        RowNullFn&& isNullAt,        /* (col, row) -> bool */
        RowFixedFn&& fixedValueAt,   /* (col, row, dst16) -> void, copies width bytes */
        RowVarcharFn&& varcharAt) {  /* (col, row) -> std::string_view */

    const int32_t numKeys = static_cast<int32_t>(keyTypeIds.size());
    scratch.columns.assign(numKeys, OmniSubOpKeyColumn{});
    scratch.varlenRefs.resize(numKeys);
    /* row-major fixed staging + per-column null bitmaps */
    scratch.constVals.resize(numKeys);
    std::vector<std::vector<unsigned char>> nullBits(numKeys);

    bool allFixed = true;
    for (int32_t i = 0; i < numKeys; ++i) {
        auto& c = scratch.columns[i];
        const int32_t width = FixedElementSize(keyTypeIds[i]);

        auto& bits = nullBits[i];
        bits.assign(static_cast<size_t>(numRows + 7) / 8, 0);

        if (width > 0) {
            c.col_type = OMNI_SUBOP_COL_FIXED;
            c.element_size = width;
            c.layout = OMNI_SUBOP_KEY_FLAT;
            auto& stage = scratch.constVals[i];
            stage.resize(static_cast<size_t>(numRows) * width);
            bool hasNull = false;
            for (int32_t r = 0; r < numRows; ++r) {
                if (isNullAt(i, r)) {
                    bits[r >> 3] |= static_cast<unsigned char>(1u << (r & 7));
                    hasNull = true;
                    memset(stage.data() + static_cast<size_t>(r) * width, 0,
                           static_cast<size_t>(width));
                } else {
                    fixedValueAt(i, r, stage.data() + static_cast<size_t>(r) * width);
                }
            }
            c.values = stage.data();
            c.has_nulls = hasNull ? 1 : 0;
            c.nulls = hasNull ? bits.data() : nullptr;
        } else {
            c.col_type = OMNI_SUBOP_COL_VARLEN;
            c.element_size = 0;
            c.layout = OMNI_SUBOP_KEY_FLAT;
            allFixed = false;
            auto& refs = scratch.varlenRefs[i];
            refs.resize(numRows);
            bool hasNull = false;
            for (int32_t r = 0; r < numRows; ++r) {
                if (isNullAt(i, r)) {
                    bits[r >> 3] |= static_cast<unsigned char>(1u << (r & 7));
                    hasNull = true;
                    refs[r].data = nullptr;
                    refs[r].size = 0;
                } else {
                    auto sv = varcharAt(i, r);
                    refs[r].data = reinterpret_cast<const char*>(sv.data());
                    refs[r].size = static_cast<uint32_t>(sv.size());
                }
            }
            c.values = refs.data();
            c.has_nulls = hasNull ? 1 : 0;
            c.nulls = hasNull ? bits.data() : nullptr;
        }
    }
    return allFixed ? OMNI_SUBOP_COMBINE_PACK_FIXED
                    : OMNI_SUBOP_COMBINE_PER_COLUMN;
}

} /* namespace omniruntime_adapter */
} /* namespace omni_subop */

#endif /* OMNI_SUBOP_ADAPTER_OMNIRUNTIME_HASH_KEYS_BATCH_H */
