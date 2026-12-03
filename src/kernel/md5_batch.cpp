#include "md5_batch.h"

#include "Md5Core.h"

#include <new>

extern "C" OMNI_SUBOP_API int32_t omni_subop_md5_batch(
    const OmniSubOpMd5BatchArgs* args) OMNI_SUBOP_NOEXCEPT {
    try {
        return omni::subop::md5::detail::runMd5Batch(args);
    } catch (const std::bad_alloc&) {
        return OMNI_SUBOP_ERR_INTERNAL;
    } catch (...) {
        return OMNI_SUBOP_ERR_INTERNAL;
    }
}

extern "C" OMNI_SUBOP_API int omni_subop_md5_isal_enabled(
    void) OMNI_SUBOP_NOEXCEPT {
#if defined(OMNI_HAVE_ISAL_CRYPTO_MD5)
    return 1;
#else
    return 0;
#endif
}

extern "C" OMNI_SUBOP_API OmniSubOpMd5FallbackDiag
    omni_subop_md5_last_fallback(void) OMNI_SUBOP_NOEXCEPT {
    const auto& diag = omni::subop::md5::detail::g_isalFallbackDiag;
    return OmniSubOpMd5FallbackDiag{diag.rows, diag.stage};
}
