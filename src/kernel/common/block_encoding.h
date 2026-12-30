/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: arrow-row blocked variable-length encoding (decode side)
 *
 * Constants and the block-chain walk shared by the kernel and the Auron
 * adapter. Keeping them in one place stops the locate logic of the adapter and
 * the decoder in ExtractStringsBatchCore.h from drifting apart.
 */

#ifndef OMNI_SUBOP_BLOCK_ENCODING_H
#define OMNI_SUBOP_BLOCK_ENCODING_H

#include <stdint.h>

namespace omni {
namespace subop {
namespace core {

/* arrow-row variable-length block layout, as produced by arrow-rs: up to
 * kMiniBlockCount mini blocks of kMiniBlockSize bytes, then blocks of
 * kBlockSize bytes. Every block is followed by one token byte:
 * kBlockContinuation means "another block follows", any other value is the
 * number of valid bytes in that block. Descending sort options store the
 * whole payload bit-inverted. */
constexpr int32_t kMiniBlockCount = 4;
constexpr uint32_t kMiniBlockSize = 8;
constexpr uint32_t kBlockSize = 32;
constexpr uint8_t kBlockContinuation = 0xFF;

/* Number of valid bytes carried by one block, given its token byte. The sort
 * order is a template parameter: it is the same for every row of a batch, so
 * the per-block code carries no branch for it. */
template <bool kDescending>
inline uint32_t BlockValidBytes(uint8_t token)
{
    if constexpr (kDescending) {
        return static_cast<uint32_t>(static_cast<uint8_t>(~token));
    } else {
        return static_cast<uint32_t>(token);
    }
}

/* Encoded length of the block chain starting at `payload` (tokens included),
 * with the decoded length written to `*decoded`; -1 when the chain is
 * malformed or would read past `limit` bytes. */
template <bool kDescending>
inline int64_t BlockedChainLength(
        const uint8_t *payload,
        uint32_t limit,
        uint32_t *decoded)
{
    constexpr uint8_t kContinuation = kDescending
            ? static_cast<uint8_t>(~kBlockContinuation)
            : kBlockContinuation;
    constexpr uint32_t kMiniBlockBytes = kMiniBlockSize + 1;
    constexpr uint32_t kBlockBytes = kBlockSize + 1;
    uint32_t pos = 0;
    uint32_t len = 0;
    if (limit < kMiniBlockBytes) {
        return -1;
    }
    const uint32_t mini_last_pos = limit - kMiniBlockBytes;
    for (int32_t block = 0; block < kMiniBlockCount; ++block) {
        if (pos > mini_last_pos) {
            return -1;
        }
        const uint8_t token = payload[pos + kMiniBlockSize];
        if (token != kContinuation) {
            const uint32_t valid = BlockValidBytes<kDescending>(token);
            if (valid > kMiniBlockSize) {
                return -1;
            }
            *decoded = len + valid;
            return static_cast<int64_t>(pos) + kMiniBlockBytes;
        }
        len += kMiniBlockSize;
        pos += kMiniBlockBytes;
    }
    if (limit < kBlockBytes) {
        return -1;
    }
    const uint32_t block_last_pos = limit - kBlockBytes;
    for (;;) {
        if (pos > block_last_pos) {
            return -1;
        }
        const uint8_t token = payload[pos + kBlockSize];
        if (token != kContinuation) {
            const uint32_t valid = BlockValidBytes<kDescending>(token);
            if (valid > kBlockSize) {
                return -1;
            }
            *decoded = len + valid;
            return static_cast<int64_t>(pos) + kBlockBytes;
        }
        len += kBlockSize;
        pos += kBlockBytes;
    }
}
} // namespace core
} // namespace subop
} // namespace omni

#endif /* OMNI_SUBOP_BLOCK_ENCODING_H */
