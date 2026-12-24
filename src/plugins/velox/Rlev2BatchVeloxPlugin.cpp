/*
 * OmniSubOperator - nextBatch-skipPending micro-operator
 * velox plugin: registerUdf entry point + RLEv2 decode/skip hooks.
 *
 * This plugin is loaded by Gluten's UdfLoader (dlopen) and installs two
 * hooks into velox's RleDecoderV2: batch decode (next_batch) and
 * encoding-aware skip (skip_values). Once installed, the engine's
 * readWithVisitor batch paths and skipPending route through the kernel;
 * with the plugin absent all new engine paths are gated off and
 * behavior is byte-identical to the subop baseline.
 *
 * The plugin does NOT link velox: the seam setters live in libvelox.so
 * and are resolved at load time (the host library is already loaded by
 * the JVM when registerUdf runs; dlopen by SONAME returns that same
 * instance). The kernel core is compiled into the plugin
 * (self-contained .so, keyHasher plugin scheme).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <atomic>
#include <cstdio>
#include <dlfcn.h>

/* OmniSubOperator kernel + velox adapter */
#include "adapters/velox/Rlev2Batch.h"
#include "kernel/common/rlev2/rlev2_batch.h"

namespace {

using omni_subop::velox_adapter::Rlev2DecodeState;
using omni_subop::velox_adapter::Rlev2NextBatchHook;
using omni_subop::velox_adapter::Rlev2NextBatchHookImpl;
using omni_subop::velox_adapter::Rlev2SkipHook;
using omni_subop::velox_adapter::Rlev2SkipHookImpl;

} // namespace

/* ---------------------------------------------------------------------------
 * Plugin entry points (C linkage for dlsym)
 * --------------------------------------------------------------------------- */
extern "C" {

/* Required by Gluten UdfLoader — called after dlopen. Installs the
 * RLEv2 next_batch / skip_values hooks into the host libvelox.so.
 * registerUdf runs from inside libvelox.so's own UdfLoader, so the
 * host is guaranteed to be loaded already; RTLD_NOLOAD only takes a
 * reference on it (no second copy is ever mapped). */
void registerUdf() {
    void* velox = dlopen("libvelox.so", RTLD_LAZY | RTLD_NOLOAD);
    if (velox == nullptr) {
        fprintf(
            stderr,
            "[OmniSubOperator] rlev2 plugin: host libvelox.so not loaded "
            "yet — plugin inactive\n");
        return;
    }

    auto setNextBatchHook =
        reinterpret_cast<void (*)(Rlev2NextBatchHook)>(
            dlsym(velox, "omniSubOpSetRlev2NextBatchHook"));
    auto setSkipHook = reinterpret_cast<void (*)(Rlev2SkipHook)>(
        dlsym(velox, "omniSubOpSetRlev2SkipHook"));

    if (setNextBatchHook == nullptr || setSkipHook == nullptr) {
        fprintf(
            stderr,
            "[OmniSubOperator] rlev2 plugin: seam setters not found in "
            "libvelox.so (velox without the rlev2 seam?) — plugin "
            "inactive\n");
        return;
    }

    setNextBatchHook(&Rlev2NextBatchHookImpl);
    setSkipHook(&Rlev2SkipHookImpl);
    fprintf(
        stdout,
        "[OmniSubOperator] rlev2 plugin loaded: next_batch/skip hooks "
        "installed\n");
}

/* Optional: explicit register/unregister for direct dlopen hosts. */
int omniSubOpRlev2PluginRegister() {
    registerUdf();
    return 0;
}

int omniSubOpRlev2PluginUnregister() {
    void* velox = dlopen("libvelox.so", RTLD_LAZY | RTLD_NOLOAD);
    if (velox == nullptr) {
        return 0;
    }
    auto setNextBatchHook =
        reinterpret_cast<void (*)(Rlev2NextBatchHook)>(
            dlsym(velox, "omniSubOpSetRlev2NextBatchHook"));
    auto setSkipHook = reinterpret_cast<void (*)(Rlev2SkipHook)>(
        dlsym(velox, "omniSubOpSetRlev2SkipHook"));
    if (setNextBatchHook != nullptr) {
        setNextBatchHook(nullptr);
    }
    if (setSkipHook != nullptr) {
        setSkipHook(nullptr);
    }
    fprintf(stdout, "[OmniSubOperator] rlev2 plugin unregistered\n");
    return 0;
}

int omniSubOpRlev2PluginIsRegistered() {
    void* velox = dlopen("libvelox.so", RTLD_LAZY | RTLD_NOLOAD);
    if (velox == nullptr) {
        return 0;
    }
    /* The hooks are engine-side atomics; presence of the setters implies
     * the seam exists. Registration state itself is engine-side. */
    return dlsym(velox, "omniSubOpSetRlev2NextBatchHook") != nullptr;
}

} /* extern "C" */
