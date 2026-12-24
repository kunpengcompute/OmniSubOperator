/*
 * Ordinary MD5 over a mapped batch of contiguous byte strings.
 */

#ifndef OMNI_SUBOP_KERNEL_MD5_BATCH_H
#define OMNI_SUBOP_KERNEL_MD5_BATCH_H

#include "common/export.h"
#include "md5_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OmniSubOpMd5BatchArgs {
    int32_t num_rows;
    uint32_t min_multibuffer_rows;
    OmniSubOpMd5RowMap row_map;
    OmniSubOpMd5InputAccessor input;
    OmniSubOpMd5OutputSink output;
} OmniSubOpMd5BatchArgs;

OMNI_SUBOP_API int32_t omni_subop_md5_batch(
    const OmniSubOpMd5BatchArgs* args) OMNI_SUBOP_NOEXCEPT;

/* Returns 1 when the MD5 kernel was built with ISA-L multi-buffer support and
 * 0 for a scalar-only build. Lets an engine log the capability it actually
 * linked against instead of guessing from its own build flags. */
OMNI_SUBOP_API int omni_subop_md5_isal_enabled(void) OMNI_SUBOP_NOEXCEPT;

/* Diagnostics for the most recent "ISA-L failed, recomputed with the scalar
 * core" event on the calling thread. rows counts the non-null rows that were
 * recomputed; stage is 1 init, 2 submit, 3 completion. */
typedef struct OmniSubOpMd5FallbackDiag {
    int32_t rows;
    int32_t stage;
} OmniSubOpMd5FallbackDiag;

OMNI_SUBOP_API OmniSubOpMd5FallbackDiag omni_subop_md5_last_fallback(
    void) OMNI_SUBOP_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#endif // OMNI_SUBOP_KERNEL_MD5_BATCH_H
