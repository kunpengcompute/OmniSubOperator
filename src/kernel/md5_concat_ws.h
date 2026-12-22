/*
 * Fused MD5(CONCAT_WS(separator, data_args...)).
 */

#ifndef OMNI_SUBOP_KERNEL_MD5_CONCAT_WS_H
#define OMNI_SUBOP_KERNEL_MD5_CONCAT_WS_H

#include "common/export.h"
#include "md5_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OmniSubOpMd5ConcatWsArgs {
    int32_t num_rows;
    OmniSubOpMd5RowMap row_map;

    int32_t separator_is_constant;
    OmniSubOpMd5InputAccessor separator;

    uint32_t num_data_args;
    const OmniSubOpMd5InputAccessor* data_args;

    OmniSubOpMd5OutputSink output;
} OmniSubOpMd5ConcatWsArgs;

OMNI_SUBOP_API int32_t omni_subop_md5_concat_ws_batch(
    const OmniSubOpMd5ConcatWsArgs* args) OMNI_SUBOP_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#endif // OMNI_SUBOP_KERNEL_MD5_CONCAT_WS_H
