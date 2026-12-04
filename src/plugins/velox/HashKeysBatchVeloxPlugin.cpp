/*
 * OmniSubOperator - keyHasher micro-operator
 * velox plugin: registerUdf entry point + column-form & row-form hooks.
 *
 * This plugin is loaded by Gluten's UdfLoader (dlopen) and installs
 * two hooks into HashTable: column-form (prepare* kHash branch) and
 * row-form (hashRows/erase kHash branch).
 *
 * The plugin does NOT link against velox — velox symbols are resolved
 * from the host process at runtime.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <atomic>
#include <cstdio>
#include <dlfcn.h>
#include <vector>

/* OmniSubOperator kernel + velox adapter */
#include "kernel/common/keyhasher/hash_keys_batch.h"
#include "kernel/common/keyhasher/hash_keys_rows_batch.h"
#include "adapters/velox/HashKeysBatch.h"

/* velox headers — resolved from host process (plugin does not link velox) */
#include "velox/exec/VectorHasher.h"
#include "velox/exec/RowContainer.h"
#include "velox/exec/HashTable.h"
#include "velox/vector/DecodedVector.h"
#include "velox/common/memory/HashStringAllocator.h"

namespace facebook { namespace velox { namespace exec {

/* Hook types (matching HashTable.cpp seam definitions) */
using HashKeysHook = bool (*)(
    const std::vector<std::unique_ptr<VectorHasher>>& hashers,
    const SelectivityVector& rows,
    uint64_t algo_tag,
    uint64_t* hashes);

using RowKeysHook = bool (*)(
    char* const* rows,
    int64_t numRows,
    const RowContainer* container,
    int32_t numKeys,
    uint64_t algo_tag,
    uint64_t* hashes);

}}} /* namespace */

/* Plugin namespace */
namespace omni_subop {
namespace velox_plugin {

/* ---------------------------------------------------------------------------
 * Column-form hook implementation
 * Called from prepareForGroupProbe/prepareForJoinProbe kHash branch.
 * Returns true = hashes computed (XXHash), false = not covered (native).
 * --------------------------------------------------------------------------- */
static bool HashKeysHookImpl(
        const std::vector<std::unique_ptr<facebook::velox::exec::VectorHasher>>& hashers,
        const facebook::velox::SelectivityVector& rows,
        uint64_t algo_tag,
        uint64_t* hashes) {

    using namespace facebook::velox;
    using facebook::velox::exec::VectorHasher;
    using namespace omni_subop::velox_adapter;

    /* Coverage decision: pure schema function */
    std::vector<TypeKind> keyKinds;
    keyKinds.reserve(hashers.size());
    for (auto& hasher : hashers) {
        keyKinds.push_back(hasher->typeKind());
    }
    if (!IsCovered(keyKinds)) {
        return false;  /* Not covered → native folly (whole table) */
    }

    /* Translate hashers → KeyColumn[] */
    ColumnFormScratch scratch;
    OmniSubOpCombine combine;
    if (!FillKeyColumns(hashers, rows, scratch, combine)) {
        return false;
    }

    /* Assemble args and call kernel. Sparse selection: pass the row mask
     * so the kernel hashes only selected rows and leaves the unselected
     * output slots untouched (dense path stays nullptr). */
    std::vector<uint8_t> rowMask;
    OmniSubOpHashKeysArgs args = {};
    args.num_rows = rows.end();
    args.active_rows = MaterializeRowMask(rows, rowMask);
    args.keys = scratch.columns.data();
    args.num_keys = (int32_t)hashers.size();
    args.algo = OMNI_SUBOP_HASH_XXH3;  /* Translate algo_tag → enum */
    args.combine = combine;
    args.hashes = hashes;

    OmniSubOpHashKeysResult result = {};
    int32_t ret = omni_subop_hash_keys_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) {
        /* Defensive: coverage said covered but kernel failed.
         * Per design doc §7.2, this is FATAL — but we return false
         * so the engine can handle it (the engine's error handling
         * decides whether to terminate or rehash). */
        fprintf(stderr,
                "[OmniSubOperator] keyHasher kernel error %d "
                "(algo=%d, combine=%d, keys=%d)\n",
                ret, (int)args.algo, (int)combine, args.num_keys);
        return false;
    }

    return true;
}

/* ---------------------------------------------------------------------------
 * Row-form hook implementation
 * Called from hashRows/erase kHash branch.
 * Returns true = hashes computed (XXHash), false = not covered (native).
 * --------------------------------------------------------------------------- */
static bool RowKeysHookImpl(
        char* const* rows,
        int64_t numRows,
        const facebook::velox::exec::RowContainer* container,
        int32_t numKeys,
        uint64_t algo_tag,
        uint64_t* hashes) {

    using namespace facebook::velox;
    using namespace omni_subop::velox_adapter;

    /* Coverage decision: same pure schema function as column-form */
    std::vector<TypeKind> keyKinds;
    keyKinds.reserve(numKeys);
    for (int32_t i = 0; i < numKeys; ++i) {
        keyKinds.push_back(container->columnTypes()[i]->kind());
    }
    if (!IsCovered(keyKinds)) {
        return false;
    }

    /* Translate RowContainer → RowColInfo[] */
    RowFormScratch scratch;
    if (!FillRowColInfos(container, numKeys, scratch)) {
        return false;
    }

    /* Pre-hash varlen/complex columns into the per-batch matrix
     * (adapter-side normalization/pre-hash, design doc §6.4.3; the kernel
     * has zero callbacks). Same math as the column form's PER_COLUMN
     * path — covered-table rehash/erase stays same-source with insert. */
    PreHashRowKeys(rows, (int32_t)numRows, numKeys, container, scratch);

    /* Assemble args and call kernel. Raw pointer + count across the seam
     * boundary (opDev-style, cf. xxhashRowKeysBatch): keeps folly::Range
     * out of the hook type — GCC12 + system folly hard-errors when the
     * Range<char**> conversion-operator set gets instantiated. */
    OmniSubOpHashRowsArgs args = {};
    args.rows = const_cast<const char**>(rows);
    args.num_rows = (int32_t)numRows;
    args.num_keys = numKeys;
    args.cols = scratch.columns.data();
    args.prehashed = scratch.prehash_matrix.empty()
        ? nullptr : scratch.prehash_matrix.data();
    args.algo = OMNI_SUBOP_HASH_XXH3;
    args.hashes = hashes;

    OmniSubOpHashKeysResult result = {};
    int32_t ret = omni_subop_hash_keys_rows_batch(&args, &result);
    if (ret != OMNI_SUBOP_OK) {
        fprintf(stderr,
                "[OmniSubOperator] keyHasher row kernel error %d\n", ret);
        return false;
    }

    return true;
}

} /* namespace velox_plugin */
} /* namespace omni_subop */

/* ---------------------------------------------------------------------------
 * Plugin entry points (C linkage for dlsym)
 * --------------------------------------------------------------------------- */
extern "C" {

/* Required by Gluten UdfLoader — called after dlopen */
void registerUdf() {
    /* Install both hooks into HashTable's seam. The seam (Block 2, velox
     * subop_2026_1230_dev) exposes extern "C" setters with stable names:
     *   omniSubOpSetHashKeysHook / omniSubOpSetRowKeysHook
     * The host velox library is JNI-loaded with RTLD_LOCAL, so its symbols
     * are outside the RTLD_DEFAULT scope — dlopen by SONAME returns the
     * already-loaded handle and dlsym on it resolves (refcount bump only).
     * This registerUdf itself runs from inside that very library's
     * UdfLoader, so libvelox.so is guaranteed to be loaded already. */
    using facebook::velox::exec::HashKeysHook;
    using facebook::velox::exec::RowKeysHook;

    void* velox = dlopen("libvelox.so", RTLD_LAZY);
    if (velox == nullptr) {
        fprintf(stderr,
                "[OmniSubOperator] keyHasher plugin: host libvelox.so not "
                "loaded yet — plugin inactive\n");
        return;
    }

    auto setColumnHook = reinterpret_cast<void (*)(HashKeysHook)>(
        dlsym(velox, "omniSubOpSetHashKeysHook"));
    auto setRowHook = reinterpret_cast<void (*)(RowKeysHook)>(
        dlsym(velox, "omniSubOpSetRowKeysHook"));

    if (setColumnHook == nullptr || setRowHook == nullptr) {
        fprintf(stderr,
                "[OmniSubOperator] keyHasher plugin: seam setters not found "
                "in libvelox.so (velox without keyHasher seam?) — plugin "
                "inactive\n");
        return;
    }

    setColumnHook(&omni_subop::velox_plugin::HashKeysHookImpl);
    setRowHook(&omni_subop::velox_plugin::RowKeysHookImpl);
    fprintf(stdout,
            "[OmniSubOperator] keyHasher plugin loaded: column/row hooks "
            "installed\n");
}

/* Optional: explicit register/unregister for direct dlopen hosts */
int omniSubOpVeloxPluginRegister() {
    registerUdf();
    return 0;
}

int omniSubOpVeloxPluginUnregister() {
    /* TODO: uninstall hooks via setHashKeysHook(nullptr) */
    fprintf(stdout, "[OmniSubOperator] keyHasher plugin unregistered\n");
    return 0;
}

int omniSubOpVeloxPluginIsRegistered() {
    return 0;  /* TODO: track registration state */
}

} /* extern "C" */
