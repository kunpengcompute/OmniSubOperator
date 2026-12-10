/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: batch string extraction inline core
 *
 * Engine-agnostic core of the batch string extraction micro-operator.
 *
 * This header exposes the implementation as inline code so engines/plugins
 * can inline it into their own translation unit (see OMNI_SUBOP_INLINE_CORE
 * in the adapters). The dynamic library entry point
 * (kernel/extract_strings_batch.cpp) is a thin wrapper over the same
 * function.
 *
 * Data flow: the scan pass resolves rows and null semantics, gathers a run of
 * non-null rows (up to kAccessorRunSize) and asks the accessor to classify
 * them **directly into the per-row slot array ** (accessor.getRun scatters by
 * index). The slot array is the pass-2 metadata itself - there is no separate
 * intermediate reference buffer and no per-row metadata copy. Null rows are
 * marked in place with an internal kind, so every slot is written exactly
 * once.
 *
 * Multiple inclusion in one TU is guarded; inclusion in several TUs is safe
 * (all entities are inline / templates or local to an unnamed detail
 * namespace).
 */

#ifndef OMNI_SUBOP_EXTRACT_STRINGS_BATCH_CORE_H
#define OMNI_SUBOP_EXTRACT_STRINGS_BATCH_CORE_H

#include <cstring>
#include <memory>

#include <stdlib.h>

#include "extract_strings_batch.h"

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace omni {
namespace subop {
namespace core {


/* Internal marker for a null result slot. Distinct from the accessor kinds
 * (OMNI_SUBOP_STRING_INLINE/CONTIGUOUS/MULTI_PIECE = 0/1/2). */
constexpr OmniSubOpStringKind kSlotNull = OMNI_SUBOP_STRING_INVALID;

constexpr int32_t kStackSlotLimit = 128;
constexpr int32_t kPrefetchDistance = 16;

/* Non-null rows classified per accessor.getRun call. */
constexpr int32_t kAccessorRunSize = 64;

/* Consecutive same-kind rows per sink run callback. */
constexpr int32_t kSinkRunSize = 64;

/* arrow-row variable-length block layout, as produced by arrow-rs and decoded
 * by the Auron adapter: up to kMiniBlockCount mini blocks of kMiniBlockSize
 * bytes, then blocks of kBlockSize bytes. Every block is followed by one token
 * byte: kBlockContinuation means "another block follows", any other value is
 * the number of valid bytes in that block. Descending sort options store the
 * whole payload bit-inverted. */
constexpr int32_t kMiniBlockCount = 4;
constexpr uint32_t kMiniBlockSize = 8;
constexpr uint32_t kBlockSize = 32;
constexpr uint8_t kBlockContinuation = 0xFF;

#if defined(__GNUC__) || defined(__clang__)
#define OMNI_SUBOP_PREFETCH(ptr) __builtin_prefetch((ptr), 0, 1)
#else
#define OMNI_SUBOP_PREFETCH(ptr) ((void)0)
#endif

/*
 * Fixed-width copy without reading past the end of the source: bytes beyond
 * the first aligned-width move are covered with one overlapping move at the
 * tail (the classic small-memcpy pattern). For the hot 13..32 byte range this
 * is two 8/16-byte moves - the same instruction count as the original velox
 * over-reading fast path - and long strings are moved with 16-byte NEON
 * chunks. No branchy per-byte tail, no libc memcpy() call for short strings.
 */
inline void CopyFixed16(char *dst, const char *src)
{
#if defined(__ARM_NEON)
    vst1q_u8(
        reinterpret_cast<uint8_t *>(dst),
        vld1q_u8(reinterpret_cast<const uint8_t *>(src)));
#else
    std::memcpy(dst, src, 16);
#endif
}

inline void CopyFixed8(char *dst, const char *src)
{
    std::memcpy(dst, src, 8);
}

inline void CopyFixed4(char *dst, const char *src)
{
    std::memcpy(dst, src, 4);
}

inline void CopyFixed2(char *dst, const char *src)
{
    std::memcpy(dst, src, 2);
}

inline void CopyStringBytes(char *dst, const char *src, uint32_t size)
{
    if (size >= 16) {
        CopyFixed16(dst, src);
        if (size > 16) {
            CopyFixed16(dst + size - 16, src + size - 16);
            /* Middle (only for size > 32): fixed 16-byte chunks; the last
             * chunk may overlap the tail move, which is fine (same bytes). */
            for (uint32_t off = 16; off < size - 16; off += 16) {
                CopyFixed16(dst + off, src + off);
            }
        }
        return;
    }
    if (size >= 8) {
        CopyFixed8(dst, src);
        CopyFixed8(dst + size - 8, src + size - 8);
        return;
    }
    if (size >= 4) {
        CopyFixed4(dst, src);
        CopyFixed4(dst + size - 4, src + size - 4);
        return;
    }
    if (size >= 2) {
        CopyFixed2(dst, src);
        CopyFixed2(dst + size - 2, src + size - 2);
        return;
    }
    if (size == 1) {
        dst[0] = src[0];
    }
}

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

/* Copies `size` bytes, undoing the arrow-row descending bit inversion when
 * needed. The inverted path is a plain byte loop: it vectorizes, and keeping it
 * separate leaves the ascending path on the fixed-width copy fast path. */
template <bool kDescending>
inline void CopyAndMaybeInvert(
    char *dst,
    const uint8_t *src,
    uint32_t size)
{
    if constexpr (kDescending) {
        for (uint32_t i = 0; i < size; ++i) {
            dst[i] = static_cast<char>(static_cast<uint8_t>(~src[i]));
        }
    } else {
        CopyStringBytes(dst, reinterpret_cast<const char *>(src), size);
    }
}

/*
 * Decodes one arrow-row blocked variable-length payload into `dst`.
 *
 * `src` points at the first block byte; the value sentinel (NULL / empty /
 * non-empty) has already been consumed by the engine adapter, so the payload is
 * exactly `storageSize` bytes of block data and token bytes. At most
 * `maxDecodedBytes` bytes are written, which is the caller's per-row size and
 * therefore the guarantee that a malformed payload cannot overrun the reserved
 * output buffer.
 *
 * Returns the number of decoded bytes, or a negative value when the block chain
 * is truncated, runs past `storageSize`, carries an out-of-range token, or
 * would write more than `maxDecodedBytes` bytes.
 */
template <bool kDescending>
inline int32_t BlockedCopyImpl(
    char *dst,
    const char *src,
    uint32_t storageSize,
    uint32_t maxDecodedBytes)
{
    if (dst == nullptr || src == nullptr) {
        return -1;
    }
    const uint8_t *s = reinterpret_cast<const uint8_t *>(src);
    constexpr uint8_t kContinuation = kDescending
        ? static_cast<uint8_t>(~kBlockContinuation)
        : kBlockContinuation;

    uint32_t pos = 0;
    uint32_t written = 0;

    /* One mini block: kMiniBlockSize data bytes plus one token. */
    for (int32_t block = 0; block < kMiniBlockCount; ++block) {
        if (storageSize < kMiniBlockSize + 1 ||
            pos > storageSize - (kMiniBlockSize + 1)) {
            return -1;
        }
        const uint8_t token = s[pos + kMiniBlockSize];
        if (token != kContinuation) {
            const uint32_t valid = BlockValidBytes<kDescending>(token);
            if (valid > kMiniBlockSize || valid > maxDecodedBytes - written) {
                return -1;
            }
            CopyAndMaybeInvert<kDescending>(dst + written, s + pos, valid);
            return static_cast<int32_t>(written + valid);
        }
        if (kMiniBlockSize > maxDecodedBytes - written) {
            return -1;
        }
        CopyAndMaybeInvert<kDescending>(
            dst + written, s + pos, kMiniBlockSize);
        written += kMiniBlockSize;
        pos += kMiniBlockSize + 1;
    }

    /* Full blocks: kBlockSize data bytes plus one token. */
    for (;;) {
        if (storageSize < kBlockSize + 1 ||
            pos > storageSize - (kBlockSize + 1)) {
            return -1;
        }
        const uint8_t token = s[pos + kBlockSize];
        if (token != kContinuation) {
            const uint32_t valid = BlockValidBytes<kDescending>(token);
            if (valid > kBlockSize || valid > maxDecodedBytes - written) {
                return -1;
            }
            CopyAndMaybeInvert<kDescending>(dst + written, s + pos, valid);
            return static_cast<int32_t>(written + valid);
        }
        if (kBlockSize > maxDecodedBytes - written) {
            return -1;
        }
        CopyAndMaybeInvert<kDescending>(dst + written, s + pos, kBlockSize);
        written += kBlockSize;
        pos += kBlockSize + 1;
    }
}

/* See `BlockedCopyImpl`. `descending` says whether the payloads of this batch
 * are bit-inverted (OMNI_SUBOP_FLAG_BLOCKED_DESCENDING). */
inline int32_t BlockedCopy(
    char *dst,
    const char *src,
    uint32_t storageSize,
    uint32_t maxDecodedBytes,
    bool descending)
{
    return descending
        ? BlockedCopyImpl<true>(dst, src, storageSize, maxDecodedBytes)
        : BlockedCopyImpl<false>(dst, src, storageSize, maxDecodedBytes);
}

inline const char *ResolveRow(
    const OmniSubOpExtractStringsArgs &args,
    int32_t index)
{
    if (args.rowNumbers != nullptr) {
        const int32_t rowNumber = args.rowNumbers[index];
        return rowNumber >= 0 ? args.rows[rowNumber] : nullptr;
    }
    return args.rows[index];
}

/* Validates one classified slot and accumulates the run statistics. The slot
 * is consumed in place as the pass-2 metadata. */
inline int32_t ClassifySlot(
    const OmniSubOpStringAccessor &accessor,
    const OmniSubOpStringSink &sink,
    const OmniSubOpStringRef &ref,
    uint32_t &inlineRows,
    uint32_t &contiguousRows,
    uint32_t &multiPieceRows,
    uint32_t &blockedRows,
    uint64_t &totalBytes)
{
    const int32_t kind = ref.kind;
    if (kind == OMNI_SUBOP_STRING_INLINE) {
        if (sink.emitInline == nullptr && sink.emitInlineRun == nullptr) {
            return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }
        ++inlineRows;
        return OMNI_SUBOP_OK;
    }
    if (kind == OMNI_SUBOP_STRING_CONTIGUOUS ||
        kind == OMNI_SUBOP_STRING_MULTI_PIECE ||
        kind == OMNI_SUBOP_STRING_BLOCKED) {
        if (kind == OMNI_SUBOP_STRING_MULTI_PIECE) {
            if (accessor.readMultiPiece == nullptr) {
                return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
            }
            ++multiPieceRows;
        } else if (kind == OMNI_SUBOP_STRING_BLOCKED) {
            if (ref.data == nullptr) {
                return OMNI_SUBOP_ERR_ACCESSOR;
            }
            ++blockedRows;
        } else {
            ++contiguousRows;
        }
        if (ref.data != nullptr) {
            OMNI_SUBOP_PREFETCH(ref.data);
        }
        totalBytes += ref.size;
        return OMNI_SUBOP_OK;
    }
    return OMNI_SUBOP_ERR_ACCESSOR;
}


/* Emits the slots of one string column, in ascending row order, into `dst`
 * (the buffer the sink reserved) and through the callbacks of `sink`.
 *
 * This is the emit pass of both entries; the kinds and the callbacks are
 * those of ExtractStringsBatch. Null slots (kind OMNI_SUBOP_STRING_INVALID)
 * are marked with setNull / setNullRun, INLINE strings go through
 * emitInline / emitInlineRun, and every out-of-line kind is decoded into
 * `dst` and reported with emitOutOfLine / emitOutOfLineRun, one call per
 * run of up to kSinkRunSize rows. MULTI_PIECE strings need
 * `readMultiPiece`; the callers make sure it is set before such a slot
 * gets here.
 *
 * The slots of consecutive rows are `stride` entries apart (plus `column`
 * for the first one). With kUnitStride the stride is 1 and known at
 * compile time, which is the layout of the single-column entry.
 *
 * With kAllKinds clear the slots hold null, CONTIGUOUS or BLOCKED refs only
 * (what the scan pass of the multi-column entry accepts): the INLINE and
 * MULTI_PIECE cases are then left out of the generated code.
 *
 * Returns OMNI_SUBOP_OK or an error code; on error the output may be
 * partially written. */
template <bool kUnitStride, bool kAllKinds = true>
inline int32_t EmitStringColumn(
        const OmniSubOpStringRef *slots,
        int32_t numRows,
        int32_t resultOffset,
        int32_t stride,
        int32_t column,
        char *dst,
        bool blockedDescending,
        int32_t (*readMultiPiece)(void *, const OmniSubOpStringRef *, char *),
        void *accessorCtx,
        const OmniSubOpStringSink &sink)
{
    if constexpr (!kAllKinds) {
        (void)readMultiPiece;
        (void)accessorCtx;
    }
    const auto slotAt = [&](int32_t index) -> const OmniSubOpStringRef & {
        if constexpr (kUnitStride) {
            return slots[index];
        } else {
            return slots[static_cast<size_t>(index) * static_cast<size_t>(stride) +
                    static_cast<size_t>(column)];
        }
    };
    const char *runFields[kSinkRunSize];
    int32_t i = 0;
    while (i < numRows) {
        const int32_t kind = slotAt(i).kind;
        const int32_t resultIndex = resultOffset + i;

        if (kind == kSlotNull) {
            int32_t run = 0;
            while (i + run < numRows && run < kSinkRunSize &&
                   slotAt(i + run).kind == kSlotNull) {
                ++run;
            }
            if (sink.setNullRun != nullptr) {
                sink.setNullRun(sink.ctx, resultIndex, run);
            } else {
                for (int32_t k = 0; k < run; ++k) {
                    sink.setNull(sink.ctx, resultIndex + k);
                }
            }
            i += run;
            continue;
        }

        /* `kAllKinds &&` folds away at compile time; see the template. */
        if (kAllKinds && kind == OMNI_SUBOP_STRING_INLINE) {
            if (sink.emitInlineRun != nullptr) {
                const uint32_t storageSize = slotAt(i).storageSize;
                int32_t run = 0;
                while (i + run < numRows && run < kSinkRunSize &&
                       slotAt(i + run).kind == OMNI_SUBOP_STRING_INLINE &&
                       slotAt(i + run).storageSize == storageSize) {
                    runFields[run] = slotAt(i + run).data;
                    ++run;
                }
                sink.emitInlineRun(
                    sink.ctx, resultIndex, runFields, storageSize, run);
                i += run;
            } else {
                sink.emitInline(
                    sink.ctx, resultIndex, slotAt(i).data, slotAt(i).storageSize);
                ++i;
            }
            continue;
        }

        /* Out-of-line strings (contiguous, multi-piece or blocked). The bytes of
         * consecutive rows are appended sequentially to the reserved buffer, so
         * the whole run is emitted with a single call (firstDst plus the
         * per-row sizes) - blocked payloads are decoded straight into that
         * buffer, which is what removes the per-row accessor round trip. */
        if (kind == OMNI_SUBOP_STRING_CONTIGUOUS ||
            kind == OMNI_SUBOP_STRING_MULTI_PIECE ||
            kind == OMNI_SUBOP_STRING_BLOCKED) {
            uint32_t runSizes[kSinkRunSize];
            const char *const firstDst = dst;
            int32_t run = 0;
            while (i + run < numRows && run < kSinkRunSize) {
                const OmniSubOpStringRef &slot = slotAt(i + run);
                /* Anything else ends the run: with kAllKinds clear that
                 * includes MULTI_PIECE, and it always includes null slots. */
                if (slot.kind != OMNI_SUBOP_STRING_CONTIGUOUS &&
                    slot.kind != OMNI_SUBOP_STRING_BLOCKED &&
                    (!kAllKinds || slot.kind != OMNI_SUBOP_STRING_MULTI_PIECE)) {
                    break;
                }
                if (kAllKinds && slot.kind == OMNI_SUBOP_STRING_MULTI_PIECE) {
                    OmniSubOpStringRef ref{
                            slot.data,
                            slot.size,
                            0,
                            OMNI_SUBOP_STRING_MULTI_PIECE,
                            0};
                    const int32_t rc =
                        readMultiPiece(accessorCtx, &ref, dst);
                    if (rc != 0) {
                        return OMNI_SUBOP_ERR_READ_FAILED;
                    }
                } else if (slot.kind == OMNI_SUBOP_STRING_BLOCKED) {
                    const int32_t decoded = BlockedCopy(
                            dst,
                            slot.data,
                            slot.storageSize,
                            slot.size,
                            blockedDescending);
                    if (decoded < 0 ||
                        static_cast<uint32_t>(decoded) != slot.size) {
                        return OMNI_SUBOP_ERR_ACCESSOR;
                    }
                } else {
                    CopyStringBytes(dst, slot.data, slot.size);
                }
                runSizes[run] = slot.size;
                dst += slot.size;
                ++run;
            }
            if (sink.emitOutOfLineRun != nullptr) {
                sink.emitOutOfLineRun(
                        sink.ctx, resultIndex, firstDst, runSizes, run);
            } else {
                const char *p = firstDst;
                for (int32_t k = 0; k < run; ++k) {
                    sink.emitOutOfLine(
                            sink.ctx, resultIndex + k, p, runSizes[k]);
                    p += runSizes[k];
                }
            }
            i += run;
            continue;
        }

        /* Defensive: unknown kind (the accessor contract forbids it). */
        return OMNI_SUBOP_ERR_ACCESSOR;
    }
    return OMNI_SUBOP_OK;
}

/*
 * Two-pass batch string extraction; see kernel/extract_strings_batch.h for
 * the contract. Non-null rows are collected into runs of
 * kAccessorRunSize and classified by a single accessor.getRun() call
 * that scatters the results directly into the per-row slot array (falling
 * back to per-row get() when getRun is not provided).
 */
inline int32_t ExtractStringsBatch(
    const OmniSubOpExtractStringsArgs *args,
    OmniSubOpExtractStringsResult *result)
{
    if (args == nullptr || args->numRows < 0 || args->resultOffset < 0) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }

    const int32_t numRows = args->numRows;
    const int32_t resultOffset = args->resultOffset;

    if (result != nullptr) {
        std::memset(result, 0, sizeof(*result));
    }

    if (numRows == 0) {
        return OMNI_SUBOP_OK;
    }

    if (args->rows == nullptr || args->accessor.get == nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }

    const uint8_t nullMask = static_cast<uint8_t>(args->nullMask & 0xff);
    const bool hasNulls = args->hasNulls != 0;
    const OmniSubOpStringAccessor &accessor = args->accessor;
    const OmniSubOpStringSink &sink = args->sink;

    if (sink.fillNotNull != nullptr) {
        sink.fillNotNull(sink.ctx, resultOffset, resultOffset + numRows);
    }

    /* Per-row slots double as the pass-2 metadata. Every slot is written
     * exactly once (null marker or accessor result), so the heap array is
     * deliberately default-initialized (no zero-fill). */
    OmniSubOpStringRef stackSlots[kStackSlotLimit];
    std::unique_ptr<OmniSubOpStringRef[]> heapSlots;
    OmniSubOpStringRef *slots = stackSlots;
    if (numRows > kStackSlotLimit) {
        heapSlots.reset(new OmniSubOpStringRef[static_cast<size_t>(numRows)]);
        slots = heapSlots.get();
    }

    uint64_t totalBytes = 0;
    uint32_t nullRows = 0;
    uint32_t inlineRows = 0;
    uint32_t contiguousRows = 0;
    uint32_t multiPieceRows = 0;
    uint32_t blockedRows = 0;

    const bool blockedDescending =
        (args->flags & OMNI_SUBOP_FLAG_BLOCKED_DESCENDING) != 0;
    /* v5 accessor-side null detection takes precedence over the row flag byte;
     * engines that report nulls as a row flag keep working unchanged. */
    const bool accessorNulls =
        accessor.isNull != nullptr || accessor.isNullRun != nullptr;

    /* Pass 1: resolve rows, apply null semantics, classify strings.
     *
     * One chunk of kAccessorRunSize rows at a time: resolve the row pointers,
     * drop the nulls, then hand the survivors of the chunk to a single getRun
     * call (or to get() row by row) and classify the slots it wrote. The
     * survivors stay in the chunk arrays: nothing is copied into a second
     * buffer on the way to the accessor. */
    const char *chunkRows[kAccessorRunSize];
    int32_t chunkIndex[kAccessorRunSize];
    uint8_t chunkNulls[kAccessorRunSize];

    for (int32_t base = 0; base < numRows; base += kAccessorRunSize) {
        const int32_t chunkCount =
            (numRows - base < kAccessorRunSize) ? (numRows - base) : kAccessorRunSize;

        const int32_t prefetchBase = base + kPrefetchDistance;
        if (prefetchBase < numRows) {
            const int32_t prefetchEnd =
                (numRows - prefetchBase < chunkCount) ? numRows : prefetchBase + chunkCount;
            for (int32_t p = prefetchBase; p < prefetchEnd; ++p) {
                const char *const prefetchRow = ResolveRow(*args, p);
                if (prefetchRow != nullptr) {
                    OMNI_SUBOP_PREFETCH(prefetchRow);
                }
            }
        }

        int32_t live = 0;
        for (int32_t k = 0; k < chunkCount; ++k) {
            const int32_t i = base + k;
            const char *const row = ResolveRow(*args, i);
            if (row == nullptr) {
                slots[i] = {nullptr, 0, 0, kSlotNull, 0};
                ++nullRows;
                continue;
            }
            chunkRows[live] = row;
            chunkIndex[live] = i;
            ++live;
        }
        if (live == 0) {
            continue;
        }

        /* Marks result rows [from, live) that the predicate reports as null,
         * and compacts the rest towards the front. Rows before `from` are
         * known to be non-null and are left where they are. */
        const auto compactNulls = [&](int32_t from, const auto &isNull) -> int32_t {
            int32_t first = from;
            while (first < live && !isNull(first)) {
                ++first;
            }
            if (first == live) {
                return live;
            }
            int32_t kept = first;
            for (int32_t k = first; k < live; ++k) {
                if (isNull(k)) {
                    slots[chunkIndex[k]] = {nullptr, 0, 0, kSlotNull, 0};
                    ++nullRows;
                } else {
                    chunkRows[kept] = chunkRows[k];
                    chunkIndex[kept] = chunkIndex[k];
                    ++kept;
                }
            }
            return kept;
        };

        if (accessorNulls) {
            if (accessor.isNullRun != nullptr) {
                if (accessor.isNullRun(
                            accessor.ctx,
                            chunkRows,
                            chunkIndex,
                            live,
                            args->offset,
                            chunkNulls) != 0) {
                    return OMNI_SUBOP_ERR_ACCESSOR;
                }
            } else {
                for (int32_t k = 0; k < live; ++k) {
                    const int32_t isNull =
                        accessor.isNull(accessor.ctx, chunkRows[k], args->offset);
                    if (isNull < 0) {
                        return OMNI_SUBOP_ERR_ACCESSOR;
                    }
                    chunkNulls[k] = (isNull != 0) ? 1 : 0;
                }
            }
            live = compactNulls(0, [&](int32_t k) { return chunkNulls[k] != 0; });
        } else if (hasNulls) {
            live = compactNulls(0, [&](int32_t k) {
                return (chunkRows[k][args->nullByte] & nullMask) != 0;
            });
        }
        if (live == 0) {
            continue;
        }

        if (accessor.getRun != nullptr) {
            if (accessor.getRun(
                        accessor.ctx,
                        chunkRows,
                        chunkIndex,
                        live,
                        args->offset,
                        slots) != 0) {
                return OMNI_SUBOP_ERR_ACCESSOR;
            }
        } else {
            for (int32_t k = 0; k < live; ++k) {
                const int32_t idx = chunkIndex[k];
                const OmniSubOpStringKind kind =
                    accessor.get(accessor.ctx, chunkRows[k], args->offset, &slots[idx]);
                if (kind < 0) {
                    return OMNI_SUBOP_ERR_ACCESSOR;
                }
                slots[idx].kind = kind;
            }
        }
        for (int32_t k = 0; k < live; ++k) {
            const int32_t rc = ClassifySlot(
                accessor,
                sink,
                slots[chunkIndex[k]],
                inlineRows,
                contiguousRows,
                multiPieceRows,
                blockedRows,
                totalBytes);
            if (rc != OMNI_SUBOP_OK) {
                return rc;
            }
        }
    }

    if (nullRows > 0 && sink.setNull == nullptr &&
        sink.setNullRun == nullptr) {
        return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
    }
    if (totalBytes > 0 &&
        (sink.reserve == nullptr ||
         (sink.emitOutOfLine == nullptr &&
          sink.emitOutOfLineRun == nullptr))) {
        return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
    }

    /* Single reservation for every out-of-line byte. */
    char *dst = nullptr;
    if (totalBytes > 0) {
        dst = sink.reserve(sink.ctx, totalBytes);
        if (dst == nullptr) {
            return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }
    }

    /* Pass 2: emit result slots in ascending index order, through the emit
     * pass shared with the multi-column entry (EmitStringColumn). */
    const int32_t emitStatus = EmitStringColumn<true>(
            slots,
            numRows,
            resultOffset,
            1,
            0,
            dst,
            blockedDescending,
            accessor.readMultiPiece,
            accessor.ctx,
            sink);
    if (emitStatus != OMNI_SUBOP_OK) {
        return emitStatus;
    }

    if (result != nullptr) {
        result->numRows = numRows;
        result->nullRows = nullRows;
        result->totalBytes = totalBytes;
        result->inlineRows = inlineRows;
        result->contiguousRows = contiguousRows;
        result->multiPieceRows = multiPieceRows;
        result->blockedRows = blockedRows;
    }
    return OMNI_SUBOP_OK;
}

} // namespace core
} // namespace subop
} // namespace omni

#undef OMNI_SUBOP_PREFETCH

#endif // OMNI_SUBOP_EXTRACT_STRINGS_BATCH_CORE_H
