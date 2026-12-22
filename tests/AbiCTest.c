#include "kernel/md5_batch.h"
#include "kernel/md5_concat_ws.h"

#include <stdint.h>

static int32_t finishNoop(void* context)
{
    (void)context;
    return 0;
}

int main(void)
{
    OmniSubOpMd5BatchArgs batch = {0};
    OmniSubOpMd5ConcatWsArgs fused = {0};
    batch.output.finish = finishNoop;
    fused.output.finish = finishNoop;

    if (omni_subop_md5_batch(&batch) != OMNI_SUBOP_OK) {
        return 1;
    }
    if (omni_subop_md5_concat_ws_batch(&fused) != OMNI_SUBOP_OK) {
        return 2;
    }
    return 0;
}
