#include "kernel/md5_batch.h"
#include "kernel/md5_concat_ws.h"

#include <cstdint>
#include <type_traits>

static_assert(std::is_standard_layout_v<OmniSubOpMd5Input>);
static_assert(std::is_standard_layout_v<OmniSubOpMd5RowMap>);
static_assert(std::is_standard_layout_v<OmniSubOpMd5InputAccessor>);
static_assert(std::is_standard_layout_v<OmniSubOpMd5OutputRow>);
static_assert(std::is_standard_layout_v<OmniSubOpMd5OutputSink>);
static_assert(std::is_standard_layout_v<OmniSubOpMd5BatchArgs>);
static_assert(std::is_standard_layout_v<OmniSubOpMd5ConcatWsArgs>);

int main()
{
    OmniSubOpMd5BatchArgs batch{};
    OmniSubOpMd5ConcatWsArgs fused{};
    if (omni_subop_md5_batch(&batch) != OMNI_SUBOP_OK) {
        return 1;
    }
    if (omni_subop_md5_concat_ws_batch(&fused) != OMNI_SUBOP_OK) {
        return 2;
    }
    return 0;
}
