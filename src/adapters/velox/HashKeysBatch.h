/*
 * OmniSubOperator - keyHasher micro-operator
 * velox adapter: translates engine hasher/vector types into C ABI
 * KeyColumn/RowColInfo, performs pure-schema coverage decision, and
 * normalizes/pre-hashes row-form varlen/complex columns (design doc
 * §6.4.3: engine behavior stays in the adapter, kernel has zero
 * callbacks).
 *
 * API calls verified against the subop_2026_1230_dev branch headers
 * (DecodedVector::data<char>/nulls()/indices(), BaseVector::hashValueAt,
 * HashStringAllocator::contiguousString/headerOf/prepareRead,
 * ContainerRowSerde::hash) — same surface opDev uses in HashTable.cpp.
 *
 * This header is compiled into the velox plugin (or directly into the
 * engine when OMNI_SUBOP_ENABLED is used). It includes velox headers
 * and therefore must NOT be included by the kernel.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OMNI_SUBOP_ADAPTER_VELOX_HASH_KEYS_BATCH_H
#define OMNI_SUBOP_ADAPTER_VELOX_HASH_KEYS_BATCH_H

/* velox engine headers — required for adapter translation.
 * These are NOT included by the kernel (engine-independent constraint). */

#include "velox/exec/VectorHasher.h"
#include "velox/vector/DecodedVector.h"
#include "velox/vector/FlatVector.h"
#include "velox/common/memory/HashStringAllocator.h"
#include "velox/exec/RowContainer.h"
#include "velox/exec/ContainerRowSerde.h"

/* OmniSubOperator C ABI + XXH3 primitive (same math as the kernel core) */
#include "kernel/common/keyhasher/hash_keys_batch.h"
#include "kernel/common/keyhasher/hash_keys_rows_batch.h"
#include "kernel/common/keyhasher/hash_primitives.h"

#include <string>
#include <vector>

namespace omni_subop {
namespace velox_adapter {

/* ---------------------------------------------------------------------------
 * Coverage decision — pure schema function (design doc §6.4.1).
 * Exclusion-based classification matching opDev buildXXHashColumnInfos
 * (HashTable.cpp:734): only VARLEN (VARCHAR/VARBINARY) and COMPLEX
 * (ROW/ARRAY/MAP) are special-cased; everything else is FIXED.
 * This function is shared by both column-form and row-form hooks
 * (design doc §7.4 coverage-decision invariant).
 * --------------------------------------------------------------------------- */
inline bool IsCovered(const std::vector<facebook::velox::TypeKind>& keyKinds) {
    using facebook::velox::TypeKind;
    for (auto kind : keyKinds) {
        if (kind == TypeKind::UNKNOWN) {
            return false;
        }
        /* VARLEN / ROW / ARRAY / MAP / all fixed-width kinds: covered */
    }
    return true;
}

/* ---------------------------------------------------------------------------
 * Column-form translation: hashers → KeyColumn[]
 * Template: opDev buildXXHashColumnInfos (HashTable.cpp:744)
 * --------------------------------------------------------------------------- */
struct ColumnFormScratch {
    /* For varlen columns: PER-COLUMN string descriptor arrays. Each column
     * must own its own buffer — a single shared array would alias every
     * varlen column onto the last one filled (the fill loop overwrites the
     * buffer per column while all c.values keep pointing at it), collapsing
     * multi-varlen keys onto one column's strings. Same structure as the
     * omniruntime adapter's SerKeyScratch::varlenRefs. */
    std::vector<std::vector<OmniSubOpStringRef>> varlen_refs;
    /* For complex columns: PER-COLUMN pre-hashed u64 arrays (same aliasing
     * constraint as varlen_refs). */
    std::vector<std::vector<uint64_t>> prehashed;
    /* For null-bearing columns: PER-COLUMN materialized null bitmaps in the
     * C ABI polarity (1 = null). Velox nulls are validity bits (1 = valid —
     * common/base/Nulls.h: kNull = false, isBitNull = clear bit) and their
     * bit indexing varies by mapping form (constant reads bit 0; a
     * dictionary without extra nulls indexes the base position), so the
     * engine bitmap can never be passed through raw — translate row by row
     * via isNullAt into this buffer (2026-12 review: the raw passthrough
     * hashed every valid row with the null pattern and every real NULL by
     * garbage value bytes, so build-side (row form) and probe-side (column
     * form) hashes disagreed for the same key). */
    std::vector<std::vector<uint8_t>> null_bits;
    /* KeyColumn array (owned here to keep pointers alive) */
    std::vector<OmniSubOpKeyColumn> columns;
};

/* Materialize a SelectivityVector into the kernel's active_rows bitmap
 * (bit i = row i selected, LSB-first byte order). Only [0, end()) is
 * considered so bits outside the selection range are explicitly zero.
 * Shared by the plugin (kernel arg) and the adapter test — one source of
 * truth for the row selection, per the PR review. */
inline const uint8_t* MaterializeRowMask(
        const facebook::velox::SelectivityVector& rows,
        std::vector<uint8_t>& out) {
    out.clear();
    if (rows.isAllSelected()) {
        return nullptr; /* dense fast path */
    }
    const int32_t numRows = static_cast<int32_t>(rows.end());
    out.assign(static_cast<size_t>(numRows + 7) >> 3, 0);
    for (int32_t i = 0; i < numRows; ++i) {
        if (rows.isValid(i)) {
            out[static_cast<size_t>(i) >> 3] |=
                static_cast<uint8_t>(1u << (i & 7));
        }
    }
    return out.data();
}

inline bool FillKeyColumns(
        const std::vector<std::unique_ptr<facebook::velox::exec::VectorHasher>>& hashers,
        const facebook::velox::SelectivityVector& rows,
        ColumnFormScratch& scratch,
        OmniSubOpCombine& out_combine) {

    using namespace facebook::velox;
    using facebook::velox::exec::VectorHasher;

    const int32_t numKeys = (int32_t)hashers.size();
    scratch.columns.assign(numKeys, OmniSubOpKeyColumn{});
    scratch.varlen_refs.resize(numKeys);
    scratch.prehashed.resize(numKeys);
    scratch.null_bits.resize(numKeys);
    /* Sparse selection: the varlen/pre-hash expansion loops skip
     * unselected rows below (the kernel only reads selected rows via
     * active_rows; expanding the skipped slots is wasted work). */
    const bool sparseRows = !rows.isAllSelected();
    bool allFixed = true;

    for (int32_t i = 0; i < numKeys; ++i) {
        auto& d = hashers[i]->decodedVector();
        auto& c = scratch.columns[i];
        auto kind = d.base()->typeKind();
        const int32_t rowsNum = d.size();
        const bool isConstant = d.isConstantMapping();
        const bool isFlat = d.isIdentityMapping();

        c.values = nullptr;
        c.indices = nullptr;
        c.dict_size = 0;
        c.nulls = nullptr;
        c.has_nulls = 0;

        if (kind == TypeKind::VARCHAR || kind == TypeKind::VARBINARY) {
            /* Varlen columns are translated to a ROW-MAJOR descriptor array
             * (adapter resolves constant/dictionary; the kernel reads
             * entry [i] with a flat layout). Per-column buffer. */
            c.col_type = OMNI_SUBOP_COL_VARLEN;
            c.element_size = 0;
            c.layout = OMNI_SUBOP_KEY_FLAT;
            allFixed = false;
            auto& refs = scratch.varlen_refs[i];
            refs.resize(rowsNum);
            const auto* strViews =
                reinterpret_cast<const StringView*>(d.data<char>());
            if (isConstant) {
                /* data() holds a single constant StringView */
                for (int32_t r = 0; r < rowsNum; ++r) {
                    if (sparseRows && !rows.isValid(r)) continue;
                    refs[r].data = strViews[0].data();
                    refs[r].size = (uint32_t)strViews[0].size();
                }
            } else {
                /* flat: direct row values; dictionary: d.index(r) resolves */
                for (int32_t r = 0; r < rowsNum; ++r) {
                    if (sparseRows && !rows.isValid(r)) continue;
                    const auto& sv = isFlat ? strViews[r]
                                            : strViews[d.index(r)];
                    refs[r].data = sv.data();
                    refs[r].size = (uint32_t)sv.size();
                }
            }
            c.values = refs.data();
        } else if (kind == TypeKind::ROW || kind == TypeKind::ARRAY ||
                   kind == TypeKind::MAP) {
            /* Complex columns are pre-hashed to a ROW-MAJOR u64 array
             * (same call as opDev xxhashMixedColumns Phase1). Per-column. */
            c.col_type = OMNI_SUBOP_COL_PREHASHED;
            c.element_size = 0;
            c.layout = OMNI_SUBOP_KEY_FLAT;
            allFixed = false;
            auto& pre = scratch.prehashed[i];
            pre.resize(rowsNum);
            auto* base = d.base();
            for (int32_t r = 0; r < rowsNum; ++r) {
                if (sparseRows && !rows.isValid(r)) continue;
                /* d.index(r) resolves constant/dictionary/flat uniformly */
                pre[r] = base->hashValueAt(d.index(r));
            }
            c.values = pre.data();
        } else {
            /* Fixed-width: zero-copy tri-form (opDev ci.rawData /
             * ci.indices) — dictionary resolution stays in the kernel. */
            c.col_type = OMNI_SUBOP_COL_FIXED;
            c.element_size =
                (int32_t)d.base()->type()->cppSizeInBytes();
            if (isConstant) {
                c.layout = OMNI_SUBOP_KEY_CONSTANT;
                c.values = d.data<char>();
            } else if (isFlat) {
                c.layout = OMNI_SUBOP_KEY_FLAT;
                c.values = d.data<char>();
            } else {
                c.layout = OMNI_SUBOP_KEY_DICTIONARY;
                c.values = d.data<char>();      /* dict body */
                c.indices = d.indices();
                c.dict_size = (int32_t)d.base()->size();
            }
        }

        /* Null bitmap: translate velox VALIDITY bits into the C ABI's
         * 1 = null bits — the engine bitmap must never pass through raw.
         * Velox: 1 = valid (common/base/Nulls.h declares the polarity —
         * kNull = false, isBitNull = clear bit, setNull = clearBit); ABI:
         * 1 = null. The bits are also indexed differently per mapping form
         * (constant reads bit 0; a dictionary without extra nulls indexes
         * the base position), so materialize row by row via isNullAt —
         * every form lands in the same row-indexed ABI layout.
         * nulls() MUST still be called with the same rows argument decode()
         * used (velox asserts partialRowsDecoded_ == (rows != nullptr)); it
         * also triggers velox's lazy null materialization for those rows,
         * which isNullAt below reads. nulls() is non-const, hence the
         * const_cast (same as opDev's buildXXHashColumnInfos). Unselected
         * rows keep bit 0 (valid): the kernel only reads nulls of active
         * rows. */
        if (d.mayHaveNulls()) {
            const_cast<facebook::velox::DecodedVector&>(d).nulls(&rows);
            auto& bits = scratch.null_bits[i];
            bits.assign((static_cast<size_t>(rowsNum) + 7) >> 3, 0);
            if (sparseRows) {
                for (int32_t r = 0; r < rowsNum; ++r) {
                    if (!rows.isValid(r)) {
                        continue;
                    }
                    if (d.isNullAt(r)) {
                        bits[static_cast<size_t>(r) >> 3] |=
                            static_cast<uint8_t>(1u << (r & 7));
                    }
                }
            } else {
                for (int32_t r = 0; r < rowsNum; ++r) {
                    if (d.isNullAt(r)) {
                        bits[static_cast<size_t>(r) >> 3] |=
                            static_cast<uint8_t>(1u << (r & 7));
                    }
                }
            }
            c.nulls = bits.data();
            c.has_nulls = 1;
        }
    }

    out_combine = allFixed ? OMNI_SUBOP_COMBINE_PACK_FIXED
                           : OMNI_SUBOP_COMBINE_PER_COLUMN;
    return true;
}

/* ---------------------------------------------------------------------------
 * Row-form translation: RowContainer → RowColInfo[]
 * Template: opDev buildXXHashRowColInfos (HashTable.cpp:1380)
 * --------------------------------------------------------------------------- */
struct RowFormScratch {
    std::vector<OmniSubOpRowColInfo> columns;
    /* Pre-hash matrix for non-FIXED columns (row-major num_rows × num_keys);
     * empty when all columns are fixed-width. */
    std::vector<uint64_t> prehash_matrix;
};

inline bool FillRowColInfos(
        const facebook::velox::exec::RowContainer* container,
        int32_t numKeys,
        RowFormScratch& scratch) {

    using namespace facebook::velox;
    using facebook::velox::exec::RowContainer;

    scratch.columns.assign(numKeys, OmniSubOpRowColInfo{});
    for (int32_t i = 0; i < numKeys; ++i) {
        auto column = container->columnAt(i);
        auto kind = container->columnTypes()[i]->kind();
        auto& ci = scratch.columns[i];

        if (kind == TypeKind::VARCHAR || kind == TypeKind::VARBINARY) {
            ci.col_type = OMNI_SUBOP_COL_VARLEN;
            ci.element_size = 0;
            ci.offset = column.offset();
        } else if (kind == TypeKind::ROW || kind == TypeKind::ARRAY ||
                   kind == TypeKind::MAP) {
            ci.col_type = OMNI_SUBOP_COL_PREHASHED;
            ci.element_size = 0;
            ci.offset = column.offset();
        } else {
            ci.col_type = OMNI_SUBOP_COL_FIXED;
            ci.element_size =
                (int32_t)container->columnTypes()[i]->cppSizeInBytes();
            ci.offset = column.offset();
        }

        ci.null_byte = column.nullByte();
        ci.null_mask = column.nullMask();
    }
    return true;
}

/* ---------------------------------------------------------------------------
 * Row-form varlen normalization (design doc §6.4.3, App-C #2).
 * Called per-row for varlen columns to ensure contiguous string data.
 * Uses HashStringAllocator::contiguousString (same call as opDev).
 * --------------------------------------------------------------------------- */
inline facebook::velox::StringView NormalizeRowStringView(
        const char* row,
        const OmniSubOpRowColInfo& ci,
        std::string& scratch) {
    const auto* sv =
        reinterpret_cast<const facebook::velox::StringView*>(row + ci.offset);
    /* Normalize: nearly always zero-copy, copies only non-contiguous */
    return facebook::velox::StringView(
        facebook::velox::HashStringAllocator::contiguousString(*sv, scratch));
}

/* ---------------------------------------------------------------------------
 * Row-form complex pre-hash (design doc §6.4.3).
 * Uses ContainerRowSerde::hash via stream (same call as opDev
 * xxhashRowKeysBatch, HashTable.cpp:1452). Matches the column-form
 * complex pre-hash for the same logical value (velox stores complex
 * keys serialized in rows; VectorHasher/base hashValueAt and the serde
 * hash agree by velox's own insert/rehash invariant).
 * --------------------------------------------------------------------------- */
inline uint64_t PreHashRowComplex(
        const char* row,
        const OmniSubOpRowColInfo& ci,
        const facebook::velox::TypePtr& type) {
    const auto* view =
        reinterpret_cast<const std::string_view*>(row + ci.offset);
    auto stream = facebook::velox::HashStringAllocator::prepareRead(
        facebook::velox::HashStringAllocator::headerOf(view->data()));
    return facebook::velox::exec::ContainerRowSerde::hash(*stream, type.get());
}

/* ---------------------------------------------------------------------------
 * Row-form pre-hash matrix filling (design doc §6.4.3: varlen normalized
 * by adapter, complex pre-hashed by adapter; kernel zero callbacks).
 * After FillRowColInfos: for every non-FIXED column, compute the
 * per-column hash of each row (same math as the column form's
 * PER_COLUMN path) into scratch.prehash_matrix. Null rows are skipped —
 * the kernel null-checks the row itself and applies
 * OMNI_SUBOP_NULL_COLUMN_HASH.
 * --------------------------------------------------------------------------- */
inline void PreHashRowKeys(
        char* const* rows,
        int32_t numRows,
        int32_t numKeys,
        const facebook::velox::exec::RowContainer* container,
        RowFormScratch& scratch) {

    int32_t nonFixed = 0;
    for (int32_t c = 0; c < numKeys; ++c) {
        if (scratch.columns[c].col_type != OMNI_SUBOP_COL_FIXED) {
            ++nonFixed;
        }
    }
    if (nonFixed == 0) {
        scratch.prehash_matrix.clear();
        return;
    }

    scratch.prehash_matrix.assign((size_t)numRows * numKeys, 0);
    std::string storage;
    for (int32_t r = 0; r < numRows; ++r) {
        const char* row = rows[r];
        for (int32_t c = 0; c < numKeys; ++c) {
            const auto& ci = scratch.columns[c];
            if (ci.col_type == OMNI_SUBOP_COL_FIXED) {
                continue;
            }
            if ((row[ci.null_byte] & ci.null_mask) != 0) {
                continue;  /* kernel applies null hash itself */
            }
            if (ci.col_type == OMNI_SUBOP_COL_VARLEN) {
                auto sv = NormalizeRowStringView(row, ci, storage);
                scratch.prehash_matrix[(size_t)r * numKeys + c] =
                    omni_subop_xxh3_64(sv.data(), sv.size());
            } else {
                scratch.prehash_matrix[(size_t)r * numKeys + c] =
                    PreHashRowComplex(row, ci, container->columnTypes()[c]);
            }
        }
    }
}

} /* namespace velox_adapter */
} /* namespace omni_subop */

#endif /* OMNI_SUBOP_ADAPTER_VELOX_HASH_KEYS_BATCH_H */
