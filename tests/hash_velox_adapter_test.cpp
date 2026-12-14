/*
 * OmniSubOperator - keyHasher micro-operator
 * velox ADAPTER regression test (needs velox headers + libvelox.so; run on
 * the engine build host via tests/run_velox_adapter_test.sh).
 *
 * Catches the varlen_refs aliasing bug class (2026-11 q74 ~688% incident):
 * ColumnFormScratch::varlen_refs was a single array shared by ALL varlen
 * key columns, so >=2 VARCHAR keys collapsed onto the last column's strings
 * (key space 60M -> ~6K, quadratic probe piles). Kernel-only tests never
 * exercised FillKeyColumns, which is why the bug escaped.
 *
 * Also catches the null-bit polarity bug class (2026-12 review): velox
 * nulls are VALIDITY bits (1 = valid, 0 = null — common/base/Nulls.h
 * kNull = false) while the C ABI wants 1 = null; the raw passthrough
 * hashed every valid row with the null pattern (all valid keys -> one
 * hash) and real NULLs by garbage value bytes. Scenarios E/F/G pin the
 * translation with real null-bearing velox vectors.
 *
 * Assertions per test:
 *   1. per-column values pointers are DISTINCT (the literal regression)
 *   2. hashes from adapter-built KeyColumn[] equal a hand-built reference
 *      (per-column buffers, same data) — translation correctness
 *   3. value sensitivity: changing ONLY one varlen column's value must
 *      change the row hash (aliased columns would be invisible)
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "velox/common/memory/Memory.h"
#include "velox/exec/VectorHasher.h"
#include "velox/type/Type.h"
#include "velox/vector/BaseVector.h"
#include "velox/vector/DecodedVector.h"
#include "velox/vector/FlatVector.h"
#include "velox/vector/SelectivityVector.h"

#include "kernel/common/keyhasher/hash_keys_batch.h"
#include "kernel/common/keyhasher/hash_primitives.h"
#include "adapters/velox/HashKeysBatch.h"

using namespace facebook::velox;
using facebook::velox::exec::VectorHasher;
using omni_subop::velox_adapter::ColumnFormScratch;
using omni_subop::velox_adapter::FillKeyColumns;

static int g_failures = 0;

#define ADAPTER_CHECK(cond, ...)                                        \
    do {                                                         \
        if (!(cond)) {                                           \
            ++g_failures;                                       \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                        \
            fprintf(stderr, "\n");                               \
        }                                                        \
    } while (0)

namespace {

VectorPtr makeStringVector(memory::MemoryPool* pool,
                           const std::vector<std::string>& values) {
    auto vec = BaseVector::create(VARCHAR(), (vector_size_t)values.size(), pool);
    auto* flat = vec->as<FlatVector<StringView>>();
    for (vector_size_t i = 0; i < (vector_size_t)values.size(); ++i) {
        flat->set(i, StringView(values[i].data(), values[i].size()));
    }
    return vec;
}

VectorPtr makeIntVector(memory::MemoryPool* pool,
                        const std::vector<int32_t>& values) {
    auto vec = BaseVector::create(INTEGER(), (vector_size_t)values.size(), pool);
    auto* flat = vec->as<FlatVector<int32_t>>();
    for (vector_size_t i = 0; i < (vector_size_t)values.size(); ++i) {
        flat->set(i, values[i]);
    }
    return vec;
}

/* Nullable variants: real velox vectors with actual nulls, so decoded
 * vectors carry a genuine velox nulls bitmap (validity bits: 1 = valid,
 * 0 = null — the polarity the 2026-12 review caught the adapter
 * mis-translating; every earlier scenario used nulls-free vectors and
 * never exercised the nulls() path). */
VectorPtr makeNullableIntVector(
    memory::MemoryPool* pool,
    const std::vector<std::optional<int32_t>>& values) {
    auto vec = BaseVector::create(INTEGER(), (vector_size_t)values.size(), pool);
    auto* flat = vec->as<FlatVector<int32_t>>();
    for (vector_size_t i = 0; i < (vector_size_t)values.size(); ++i) {
        if (values[i].has_value()) {
            flat->set(i, *values[i]);
        } else {
            flat->setNull(i, true);
        }
    }
    return vec;
}

VectorPtr makeNullableStringVector(
    memory::MemoryPool* pool,
    const std::vector<std::optional<std::string>>& values) {
    auto vec = BaseVector::create(VARCHAR(), (vector_size_t)values.size(), pool);
    auto* flat = vec->as<FlatVector<StringView>>();
    for (vector_size_t i = 0; i < (vector_size_t)values.size(); ++i) {
        if (values[i].has_value()) {
            flat->set(i, StringView(values[i]->data(), values[i]->size()));
        } else {
            flat->setNull(i, true);
        }
    }
    return vec;
}

/* Hand-built reference: per-column buffers the way the kernel ABI expects.
 * Mirrors exactly what FillKeyColumns SHOULD produce for the same vectors. */
struct RefScratch {
    std::vector<std::vector<OmniSubOpStringRef>> varlenRefs;
    std::vector<OmniSubOpKeyColumn> columns;
};

void buildReference(const std::vector<std::vector<std::string>>& varlenCols,
                    const std::vector<int32_t>* intCol,
                    RefScratch& ref) {
    const int32_t numVarlen = (int32_t)varlenCols.size();
    const int32_t numKeys = numVarlen + (intCol ? 1 : 0);
    const int32_t rows = (int32_t)varlenCols[0].size();
    ref.varlenRefs.resize(numVarlen);
    ref.columns.assign(numKeys, OmniSubOpKeyColumn{});
    for (int32_t c = 0; c < numVarlen; ++c) {
        ref.varlenRefs[c].resize(rows);
        for (int32_t r = 0; r < rows; ++r) {
            ref.varlenRefs[c][r].data = varlenCols[c][r].data();
            ref.varlenRefs[c][r].size = (uint32_t)varlenCols[c][r].size();
        }
        auto& col = ref.columns[c];
        col.col_type = OMNI_SUBOP_COL_VARLEN;
        col.element_size = 0;
        col.layout = OMNI_SUBOP_KEY_FLAT;
        col.values = ref.varlenRefs[c].data();
        col.nulls = nullptr;
        col.has_nulls = 0;
    }
    if (intCol) {
        auto& col = ref.columns[numVarlen];
        col.col_type = OMNI_SUBOP_COL_FIXED;
        col.element_size = 4;
        col.layout = OMNI_SUBOP_KEY_FLAT;
        col.values = intCol->data();
        col.nulls = nullptr;
        col.has_nulls = 0;
    }
}

void hashWithKernel(const OmniSubOpKeyColumn* keys, int32_t numKeys,
                    int32_t numRows, std::vector<uint64_t>& out,
                    const uint8_t* activeRows = nullptr) {
    OmniSubOpHashKeysArgs args = {};
    args.num_rows = numRows;
    args.active_rows = activeRows;
    args.keys = keys;
    args.num_keys = numKeys;
    args.algo = OMNI_SUBOP_HASH_XXH3;
    args.combine = OMNI_SUBOP_COMBINE_PER_COLUMN;
    args.hashes = out.data();
    OmniSubOpHashKeysResult result = {};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    ADAPTER_CHECK(ret == OMNI_SUBOP_OK, "kernel ret=%d", ret);
}

/* Runs one scenario: builds vectors, hashes through the ADAPTER, compares
 * against the hand-built reference and checks the aliasing properties. */
void runScenario(memory::MemoryPool* pool,
                 const std::vector<std::vector<std::string>>& varlenCols,
                 const std::vector<int32_t>* intCol,
                 const char* name) {
    const int32_t rows = (int32_t)varlenCols[0].size();
    const int32_t numKeys = (int32_t)varlenCols.size() + (intCol ? 1 : 0);
    SelectivityVector sel(rows, true);

    /* Build hashers + decoded vectors the way the engine does. */
    std::vector<std::unique_ptr<VectorHasher>> hashers;
    std::vector<VectorPtr> inputs;
    for (size_t c = 0; c < varlenCols.size(); ++c) {
        hashers.push_back(VectorHasher::create(VARCHAR(), (column_index_t)c));
        inputs.push_back(makeStringVector(pool, varlenCols[c]));
        hashers.back()->decode(*inputs.back(), sel);
    }
    if (intCol) {
        hashers.push_back(VectorHasher::create(INTEGER(), (column_index_t)hashers.size()));
        inputs.push_back(makeIntVector(pool, *intCol));
        hashers.back()->decode(*inputs.back(), sel);
    }

    /* Adapter path. */
    ColumnFormScratch scratch;
    OmniSubOpCombine combine = OMNI_SUBOP_COMBINE_PACK_FIXED;
    bool ok = FillKeyColumns(hashers, sel, scratch, combine);
    ADAPTER_CHECK(ok, "%s: FillKeyColumns returned false", name);
    ADAPTER_CHECK(combine == OMNI_SUBOP_COMBINE_PER_COLUMN,
          "%s: combine=%d (expected PER_COLUMN)", name, (int)combine);

    /* 1. The literal regression: varlen columns' values buffers must not
     * alias each other (they all pointed at one shared array before). */
    for (int32_t c = 0; c < (int32_t)varlenCols.size(); ++c) {
        for (int32_t d = c + 1; d < (int32_t)varlenCols.size(); ++d) {
            ADAPTER_CHECK(scratch.columns[c].values != scratch.columns[d].values,
                  "%s: varlen col %d and %d share the same values buffer "
                  "(varlen_refs aliasing regression)",
                  name, (int)c, (int)d);
        }
    }

    /* 2. Each varlen column must resolve ITS OWN strings (row 0 of each
     * column, read back through the adapter's descriptor array). */
    for (int32_t c = 0; c < (int32_t)varlenCols.size(); ++c) {
        const auto* refs = static_cast<const OmniSubOpStringRef*>(
            scratch.columns[c].values);
        ADAPTER_CHECK(refs[0].size == varlenCols[c][0].size() &&
                  memcmp(refs[0].data, varlenCols[c][0].data(),
                         refs[0].size) == 0,
              "%s: varlen col %d row 0 resolved wrong bytes", name, (int)c);
    }

    /* 3. Adapter hashes == hand-built reference hashes. With the aliasing
     * bug, the adapter hashed the LAST varlen column's strings for every
     * varlen column, so this comparison fails even though every other
     * assertion might pass. */
    std::vector<uint64_t> adapterHashes(rows, 0);
    hashWithKernel(scratch.columns.data(), numKeys, rows, adapterHashes);

    RefScratch ref;
    buildReference(varlenCols, intCol, ref);
    std::vector<uint64_t> refHashes(rows, 0);
    hashWithKernel(ref.columns.data(), numKeys, rows, refHashes);

    for (int32_t r = 0; r < rows; ++r) {
        ADAPTER_CHECK(adapterHashes[r] == refHashes[r],
              "%s: row %d adapter hash %016llx != reference %016llx", name,
              (int)r, (unsigned long long)adapterHashes[r],
              (unsigned long long)refHashes[r]);
    }
}

/* Sparse-selection regression (PR review: the plugin dropped the row mask
 * and the adapter expanded unselected rows). Asserts the plugin contract:
 * selected rows hash identically to the dense run, and unselected output
 * slots keep their pre-existing values. */
void runSparseScenario(memory::MemoryPool* pool) {
    using omni_subop::velox_adapter::MaterializeRowMask;
    const int32_t rows = 9; /* 9 rows -> mask spans 2 bytes */
    const uint64_t sentinel = 0xDEADBEEFCAFEULL;
    std::vector<std::vector<std::string>> varlenCols{
        {"r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8"}};
    std::vector<int32_t> ints{10, 11, 12, 13, 14, 15, 16, 17, 18};
    const int32_t numKeys = 2;

    /* Sparse selection: rows {1, 3, 8} — end() must cover the full range
     * the kernel hashes (num_rows == mask coverage is the plugin/kernel
     * contract; selecting row 8 keeps end() == 9 so the mask spans both
     * bytes). */
    SelectivityVector sel(rows, false);
    sel.setValid(1, true);
    sel.setValid(3, true);
    sel.setValid(8, true);
    sel.updateBounds();

    std::vector<std::unique_ptr<VectorHasher>> hashers;
    std::vector<VectorPtr> inputs;
    hashers.push_back(VectorHasher::create(VARCHAR(), (column_index_t)0));
    inputs.push_back(makeStringVector(pool, varlenCols[0]));
    hashers.back()->decode(*inputs.back(), sel);
    hashers.push_back(VectorHasher::create(INTEGER(), (column_index_t)1));
    inputs.push_back(makeIntVector(pool, ints));
    hashers.back()->decode(*inputs.back(), sel);

    /* Adapter path under the sparse selection + masked kernel call. */
    ColumnFormScratch scratch;
    OmniSubOpCombine combine = OMNI_SUBOP_COMBINE_PACK_FIXED;
    bool ok = FillKeyColumns(hashers, sel, scratch, combine);
    ADAPTER_CHECK(ok, "sparse: FillKeyColumns returned false");

    std::vector<uint8_t> maskBuf;
    const uint8_t* mask = MaterializeRowMask(sel, maskBuf);
    ADAPTER_CHECK(mask != nullptr, "sparse: mask materialized to null");

    std::vector<uint64_t> sparseHashes(rows, sentinel);
    hashWithKernel(scratch.columns.data(), numKeys, rows, sparseHashes,
                   mask);

    /* Reference: the same rows hashed densely (all selected). */
    RefScratch ref;
    buildReference(varlenCols, &ints, ref);
    std::vector<uint64_t> refHashes(rows, 0);
    hashWithKernel(ref.columns.data(), numKeys, rows, refHashes);

    for (int32_t r = 0; r < rows; ++r) {
        const bool selected = (r == 1 || r == 3 || r == 8);
        if (selected) {
            ADAPTER_CHECK(sparseHashes[r] == refHashes[r],
                  "sparse: selected row %d hash %016llx != dense reference "
                  "%016llx", (int)r,
                  (unsigned long long)sparseHashes[r],
                  (unsigned long long)refHashes[r]);
        } else {
            ADAPTER_CHECK(sparseHashes[r] == sentinel,
                  "sparse: unselected row %d output slot was overwritten "
                  "(%016llx != sentinel %016llx)", (int)r,
                  (unsigned long long)sparseHashes[r],
                  (unsigned long long)sentinel);
        }
    }
}

/* Null-bit polarity regression (2026-12 review: FillKeyColumns passed
 * velox VALIDITY bits — 1 = valid, 0 = null, common/base/Nulls.h kNull =
 * false — straight into the kernel's 1 = null ABI bitmap, so every valid
 * row was hashed with the null pattern ([0][zeros]: identical hash for
 * ALL valid keys) while real NULLs hashed garbage value bytes). Batch
 * shape [42, NULL, 17]: the materialized bitmap must carry a set bit ONLY
 * on the real NULL row, hashes must equal a hand-built 1 = null
 * reference, and distinct valid keys must hash differently. */
void runNullPolarityScenario(memory::MemoryPool* pool) {
    const int32_t rows = 3;
    const std::vector<std::optional<int32_t>> ints{42, std::nullopt, 17};

    SelectivityVector sel(rows, true);
    std::vector<std::unique_ptr<VectorHasher>> hashers;
    std::vector<VectorPtr> inputs;
    hashers.push_back(VectorHasher::create(INTEGER(), (column_index_t)0));
    inputs.push_back(makeNullableIntVector(pool, ints));
    hashers.back()->decode(*inputs.back(), sel);

    ColumnFormScratch scratch;
    OmniSubOpCombine combine = OMNI_SUBOP_COMBINE_PACK_FIXED;
    ADAPTER_CHECK(FillKeyColumns(hashers, sel, scratch, combine),
                  "null-polarity: FillKeyColumns returned false");
    ADAPTER_CHECK(combine == OMNI_SUBOP_COMBINE_PACK_FIXED,
                  "null-polarity: combine=%d (expected PACK_FIXED)",
                  (int)combine);

    /* 1. Polarity of the materialized bitmap per the C ABI (1 = null):
     * only the real NULL row may carry a set bit. With the old raw
     * passthrough the VALID rows carried the bits (velox 1 = valid). */
    const auto& col = scratch.columns[0];
    ADAPTER_CHECK(col.has_nulls == 1 && col.nulls != nullptr,
                  "null-polarity: nulls not propagated (has_nulls=%d)",
                  (int)col.has_nulls);
    for (int32_t r = 0; r < rows; ++r) {
        const int bit = (col.nulls[r >> 3] >> (r & 7)) & 1;
        ADAPTER_CHECK(bit == (r == 1),
                      "null-polarity: row %d null bit=%d expected %d — velox "
                      "validity bits leaked into the 1=null ABI bitmap",
                      (int)r, bit, r == 1 ? 1 : 0);
    }

    /* 2. Valid rows hash by value, the NULL row takes the null pattern —
     * both must equal a hand-built reference with 1 = null bits. */
    std::vector<int32_t> rawValues{42, 0, 17}; /* NULL slot value unused */
    std::vector<uint8_t> refNulls{0x02};       /* 1 = null: row 1 */
    OmniSubOpKeyColumn ref{};
    ref.col_type = OMNI_SUBOP_COL_FIXED;
    ref.element_size = 4;
    ref.layout = OMNI_SUBOP_KEY_FLAT;
    ref.values = rawValues.data();
    ref.nulls = refNulls.data();
    ref.has_nulls = 1;

    std::vector<uint64_t> adapterHashes(rows, 0), refHashes(rows, 0);
    hashWithKernel(scratch.columns.data(), 1, rows, adapterHashes);
    hashWithKernel(&ref, 1, rows, refHashes);
    for (int32_t r = 0; r < rows; ++r) {
        ADAPTER_CHECK(adapterHashes[r] == refHashes[r],
                      "null-polarity: row %d adapter hash %016llx != "
                      "reference %016llx",
                      (int)r, (unsigned long long)adapterHashes[r],
                      (unsigned long long)refHashes[r]);
    }

    /* 3. The literal failure mode: with the inverted bitmap the two valid
     * keys got the SAME null-pattern hash — distinct keys must differ. */
    ADAPTER_CHECK(adapterHashes[0] != adapterHashes[2],
                  "null-polarity: distinct keys 42 and 17 hashed identically "
                  "(null-pattern collapse)");
}

/* PER_COLUMN null treatment: a NULL in a varlen key column must take the
 * kernel's null branch (OMNI_SUBOP_NULL_COLUMN_HASH), not a hash of the
 * slot's arbitrary descriptor bytes. */
void runVarlenNullScenario(memory::MemoryPool* pool) {
    const int32_t rows = 3;
    const std::vector<std::optional<std::string>> strs{"aa", std::nullopt,
                                                       "bb"};
    const std::vector<int32_t> ints{7, 8, 9};

    SelectivityVector sel(rows, true);
    std::vector<std::unique_ptr<VectorHasher>> hashers;
    std::vector<VectorPtr> inputs;
    hashers.push_back(VectorHasher::create(VARCHAR(), (column_index_t)0));
    inputs.push_back(makeNullableStringVector(pool, strs));
    hashers.back()->decode(*inputs.back(), sel);
    hashers.push_back(VectorHasher::create(INTEGER(), (column_index_t)1));
    inputs.push_back(makeIntVector(pool, ints));
    hashers.back()->decode(*inputs.back(), sel);

    ColumnFormScratch scratch;
    OmniSubOpCombine combine = OMNI_SUBOP_COMBINE_PACK_FIXED;
    ADAPTER_CHECK(FillKeyColumns(hashers, sel, scratch, combine),
                  "varlen-null: FillKeyColumns returned false");
    ADAPTER_CHECK(combine == OMNI_SUBOP_COMBINE_PER_COLUMN,
                  "varlen-null: combine=%d (expected PER_COLUMN)",
                  (int)combine);

    const auto& strCol = scratch.columns[0];
    ADAPTER_CHECK(strCol.has_nulls == 1 && strCol.nulls != nullptr,
                  "varlen-null: varchar nulls not propagated");
    for (int32_t r = 0; r < rows; ++r) {
        const int bit = (strCol.nulls[r >> 3] >> (r & 7)) & 1;
        ADAPTER_CHECK(bit == (r == 1),
                      "varlen-null: varchar row %d null bit=%d expected %d",
                      (int)r, bit, r == 1 ? 1 : 0);
    }
    ADAPTER_CHECK(scratch.columns[1].has_nulls == 0,
                  "varlen-null: null-free INTEGER column reported has_nulls=1");

    /* Reference: PER_COLUMN, 1 = null bits on the VARCHAR column; the NULL
     * row's descriptor is irrelevant (the kernel null-checks first). */
    std::vector<OmniSubOpStringRef> refRefs(rows);
    for (int32_t r = 0; r < rows; ++r) {
        if (r == 1) {
            refRefs[r].data = "";
            refRefs[r].size = 0;
        } else {
            refRefs[r].data = strs[r]->data();
            refRefs[r].size = (uint32_t)strs[r]->size();
        }
    }
    std::vector<uint8_t> refNulls{0x02};
    std::vector<OmniSubOpKeyColumn> ref(2);
    ref[0].col_type = OMNI_SUBOP_COL_VARLEN;
    ref[0].element_size = 0;
    ref[0].layout = OMNI_SUBOP_KEY_FLAT;
    ref[0].values = refRefs.data();
    ref[0].nulls = refNulls.data();
    ref[0].has_nulls = 1;
    ref[1].col_type = OMNI_SUBOP_COL_FIXED;
    ref[1].element_size = 4;
    ref[1].layout = OMNI_SUBOP_KEY_FLAT;
    ref[1].values = ints.data();
    ref[1].nulls = nullptr;
    ref[1].has_nulls = 0;

    std::vector<uint64_t> adapterHashes(rows, 0), refHashes(rows, 0);
    hashWithKernel(scratch.columns.data(), 2, rows, adapterHashes);
    hashWithKernel(ref.data(), 2, rows, refHashes);
    for (int32_t r = 0; r < rows; ++r) {
        ADAPTER_CHECK(adapterHashes[r] == refHashes[r],
                      "varlen-null: row %d adapter hash %016llx != reference "
                      "%016llx",
                      (int)r, (unsigned long long)adapterHashes[r],
                      (unsigned long long)refHashes[r]);
    }
    ADAPTER_CHECK(adapterHashes[0] != adapterHashes[2],
                  "varlen-null: distinct keys hashed identically "
                  "(null-pattern collapse)");
}

/* The review's sparse probe shape: deselectRowsWithNulls keeps rows
 * {0, 2} over [42, NULL, 17]. Selected rows must hash by value exactly as
 * the dense reference; the unselected NULL row's output slot must keep
 * its pre-existing value (plugin contract). */
void runNullSparseScenario(memory::MemoryPool* pool) {
    const int32_t rows = 3;
    const std::vector<std::optional<int32_t>> ints{42, std::nullopt, 17};
    const uint64_t sentinel = 0xDEADBEEFCAFEULL;

    SelectivityVector sel(rows, false);
    sel.setValid(0, true);
    sel.setValid(2, true);
    sel.updateBounds();

    std::vector<std::unique_ptr<VectorHasher>> hashers;
    std::vector<VectorPtr> inputs;
    hashers.push_back(VectorHasher::create(INTEGER(), (column_index_t)0));
    inputs.push_back(makeNullableIntVector(pool, ints));
    hashers.back()->decode(*inputs.back(), sel);

    ColumnFormScratch scratch;
    OmniSubOpCombine combine = OMNI_SUBOP_COMBINE_PACK_FIXED;
    ADAPTER_CHECK(FillKeyColumns(hashers, sel, scratch, combine),
                  "null-sparse: FillKeyColumns returned false");

    std::vector<uint8_t> maskBuf;
    const uint8_t* mask =
        omni_subop::velox_adapter::MaterializeRowMask(sel, maskBuf);
    ADAPTER_CHECK(mask != nullptr, "null-sparse: mask materialized to null");

    std::vector<uint64_t> sparseHashes(rows, sentinel);
    hashWithKernel(scratch.columns.data(), 1, rows, sparseHashes, mask);

    /* Dense reference: same values, 1 = null bits, all rows selected. */
    std::vector<int32_t> rawValues{42, 0, 17};
    std::vector<uint8_t> refNulls{0x02};
    OmniSubOpKeyColumn ref{};
    ref.col_type = OMNI_SUBOP_COL_FIXED;
    ref.element_size = 4;
    ref.layout = OMNI_SUBOP_KEY_FLAT;
    ref.values = rawValues.data();
    ref.nulls = refNulls.data();
    ref.has_nulls = 1;
    std::vector<uint64_t> refHashes(rows, 0);
    hashWithKernel(&ref, 1, rows, refHashes);

    for (int32_t r = 0; r < rows; ++r) {
        if (r == 0 || r == 2) {
            ADAPTER_CHECK(sparseHashes[r] == refHashes[r],
                          "null-sparse: selected row %d hash %016llx != dense "
                          "reference %016llx",
                          (int)r, (unsigned long long)sparseHashes[r],
                          (unsigned long long)refHashes[r]);
        } else {
            ADAPTER_CHECK(sparseHashes[r] == sentinel,
                          "null-sparse: unselected row %d output slot was "
                          "overwritten",
                          (int)r);
        }
    }
}

} // namespace

int main() {
    /* This velox version requires an explicitly-set memory manager in
     * standalone binaries (the engine sets it during its own init). */
    memory::MemoryManager::testingSetInstance(memory::MemoryManagerOptions{});
    memory::MemoryManager* mm = memory::MemoryManager::getInstance();
    auto pool = mm->addLeafPool("velox_adapter_test");

    /* Scenario A: q74's key shape — 3 VARCHAR + 1 INTEGER. */
    const std::vector<int32_t> yearsA{2001, 2002};
    runScenario(pool.get(),
                {{"AAAAAAAAAAAAAAAA", "BBBBBBBBBBBBBBBB"},
                 {"Alice", "Bob"},
                 {"Smith", "Jones"}},
                &yearsA,
                "q74-shape");

    /* Scenario B: minimal two-varlen case — the smallest aliasing
     * reproducer. */
    runScenario(pool.get(),
                {{"AAAAAAAAAAAAAAAA", "BBBBBBBBBBBBBBBB"},
                 {"Smith", "Jones"}},
                nullptr,
                "two-varlen");

    /* Scenario C: same string content in both varlen columns — the
     * aliased-bug signature (col1 == col2) must still hash by position. */
    const std::vector<int32_t> yearsC{2001, 2002};
    runScenario(pool.get(),
                {{"AAAAAAAAAAAAAAAA", "BBBBBBBBBBBBBBBB"},
                 {"AAAAAAAAAAAAAAAA", "BBBBBBBBBBBBBBBB"}},
                &yearsC,
                "equal-content");

    /* Scenario D: sparse selection — the row mask must reach the kernel;
     * unselected output slots keep their pre-existing values. */
    runSparseScenario(pool.get());

    /* Scenario E: null-bit polarity — velox validity bits (1 = valid) must
     * be translated into the ABI's 1 = null bits (2026-12 review: the raw
     * passthrough hashed valid rows with the null pattern). */
    runNullPolarityScenario(pool.get());

    /* Scenario F: PER_COLUMN null treatment for a NULL varlen key. */
    runVarlenNullScenario(pool.get());

    /* Scenario G: the review's sparse probe shape — deselectRowsWithNulls
     * keeps rows {0, 2} over [42, NULL, 17]; selected rows hash identically
     * to the dense reference, the unselected NULL slot stays untouched. */
    runNullSparseScenario(pool.get());

    if (g_failures == 0) {
        printf("velox_adapter_test: ALL PASSED (7 scenarios)\n");
        return 0;
    }
    printf("velox_adapter_test: %d FAILURES\n", g_failures);
    return 1;
}
