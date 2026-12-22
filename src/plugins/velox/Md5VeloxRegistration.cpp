/*
 * OmniSubOperator Velox plugin: installs the ordinary MD5 and fused
 * MD5(CONCAT_WS()) hook slots. Velox symbols are resolved from the host.
 */

#include "adapters/velox/Md5.h"
#include "adapters/velox/Md5ConcatWs.h"

#include "velox/functions/sparksql/Md5Hook.h"

#include <glog/logging.h>

#if defined(__linux__)
#include <dlfcn.h>
#include <link.h>
#endif

#include <atomic>
#include <cstdint>
#include <cstring>
#ifdef OMNI_SUBOP_TRACE
#include <cstdio>
#endif

namespace {

#ifdef OMNI_SUBOP_TRACE
void traceOnce(int slot, const char* message) {
    static std::atomic<bool> emitted[2];
    if (!emitted[slot].exchange(true, std::memory_order_acq_rel)) {
        std::fprintf(stderr, "OMNI_SUBOP_TRACE %s\n", message);
        std::fflush(stderr);
    }
}
#endif

/*
 * ISA-L can fail deterministically for one input shape, which would turn the
 * per-batch warning into a flood. Keep the first one and then report every
 * 1024th with the running total; the kernel keeps retrying ISA-L either way.
 */
constexpr uint64_t kIsalFallbackReportInterval = 1024;

uint64_t noteIsalFallback() {
    static std::atomic<uint64_t> count{0};
    return count.fetch_add(1, std::memory_order_relaxed) + 1;
}

const char* isalStageName(int32_t stage) {
    switch (stage) {
        case 1:
            return "init";
        case 2:
            return "submit";
        case 3:
            return "completion";
        default:
            return "unknown";
    }
}

void reportIfIsalFallback(int32_t rc) {
    if (rc != OMNI_SUBOP_OK_ISAL_FALLBACK) {
        return;
    }
    const uint64_t seen = noteIsalFallback();
    if (seen != 1 && seen % kIsalFallbackReportInterval != 0) {
        return;
    }
    const auto diag = omni_subop_md5_last_fallback();
    LOG(WARNING)
        << "OmniSubOperator md5: ISA-L multi-buffer failed at "
        << isalStageName(diag.stage) << "; " << diag.rows
        << " rows were recomputed with the scalar core and the output is "
           "correct (fallback #" << seen << ")";
}

void logMd5CapabilityOnce() {
    static std::atomic<bool> emitted{false};
    if (emitted.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
#if defined(OMNI_SUBOP_INLINE_CORE)
    // The inline-core plugin does not link libomni_subop.so, so the C ABI
    // capability query is not available. Use the compile-time ISA-L flag.
#  if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
    const bool isalEnabled = true;
#  else
    const bool isalEnabled = false;
#  endif
#else
    const bool isalEnabled = omni_subop_md5_isal_enabled() != 0;
#endif
    LOG(INFO) << "OmniSubOperator MD5 plugin: "
              << (isalEnabled
                      ? "ISA-L multi-buffer enabled"
                      : "scalar-only (no ISA-L)");
}

#ifdef OMNI_SUBOP_TRACE
#endif

#if defined(__linux__)
int promoteVeloxLibrary(
    struct dl_phdr_info* info,
    size_t,
    void*) {
    const char* name = info->dlpi_name;
    if (name != nullptr && name[0] != '\0' &&
        std::strstr(name, "velox") != nullptr) {
        dlopen(name, RTLD_LAZY | RTLD_GLOBAL | RTLD_NOLOAD);
    }
    return 0;
}

void promoteVeloxToGlobalScope() {
    dl_iterate_phdr(&promoteVeloxLibrary, nullptr);
}
#else
void promoteVeloxToGlobalScope() {}
#endif

bool subOpMd5Hook(
    const facebook::velox::SelectivityVector& rows,
    std::vector<facebook::velox::VectorPtr>& args,
    const facebook::velox::TypePtr& outputType,
    facebook::velox::exec::EvalCtx& context,
    facebook::velox::VectorPtr& result) {
#ifdef OMNI_SUBOP_TRACE
    traceOnce(0, "ordinary_md5_hook");
#endif
    try {
        const int32_t rc = omni::subop::velox::Md5(
            rows, args, outputType, context, result);
        reportIfIsalFallback(rc);
        return rc >= OMNI_SUBOP_OK;
    } catch (...) {
        return false;
    }
}

bool subOpMd5ConcatWsHook(
    const facebook::velox::SelectivityVector& rows,
    std::vector<facebook::velox::VectorPtr>& args,
    const facebook::velox::TypePtr& outputType,
    facebook::velox::exec::EvalCtx& context,
    facebook::velox::VectorPtr& result) {
#ifdef OMNI_SUBOP_TRACE
    traceOnce(1, "fused_md5_concat_ws_hook");
#endif
    try {
        const int32_t rc = omni::subop::velox::Md5ConcatWs(
            rows, args, outputType, context, result);
        reportIfIsalFallback(rc);
        return rc >= OMNI_SUBOP_OK;
    } catch (...) {
        return false;
    }
}

} // namespace

namespace facebook::velox::functions::sparksql {

void registerOmniSubOpMd5() {
#ifdef OMNI_SUBOP_TRACE
    std::fprintf(stderr, "OMNI_SUBOP_TRACE register_plugin\n");
    std::fflush(stderr);
#endif
    promoteVeloxToGlobalScope();
    logMd5CapabilityOnce();
    setMd5Hook(&subOpMd5Hook);
    setMd5ConcatWsHook(&subOpMd5ConcatWsHook);
}

void unregisterOmniSubOpMd5() {
    promoteVeloxToGlobalScope();
    setMd5Hook(nullptr);
    setMd5ConcatWsHook(nullptr);
}

bool isOmniSubOpMd5Registered() {
    promoteVeloxToGlobalScope();
    return md5Hook() == &subOpMd5Hook &&
        md5ConcatWsHook() == &subOpMd5ConcatWsHook;
}

} // namespace facebook::velox::functions::sparksql

extern "C" void registerUdf() {
    facebook::velox::functions::sparksql::registerOmniSubOpMd5();
}

extern "C" int getNumUdf() {
    return 0;
}

extern "C" void getUdfEntries(void*) {}

extern "C" int omniSubOpVeloxPluginRegister() {
    facebook::velox::functions::sparksql::registerOmniSubOpMd5();
    return facebook::velox::functions::sparksql::isOmniSubOpMd5Registered()
        ? 0
        : -1;
}

extern "C" int omniSubOpVeloxPluginUnregister() {
    facebook::velox::functions::sparksql::unregisterOmniSubOpMd5();
    return facebook::velox::functions::sparksql::isOmniSubOpMd5Registered()
        ? -1
        : 0;
}

extern "C" int omniSubOpVeloxPluginIsRegistered() {
    return facebook::velox::functions::sparksql::isOmniSubOpMd5Registered()
        ? 1
        : 0;
}
