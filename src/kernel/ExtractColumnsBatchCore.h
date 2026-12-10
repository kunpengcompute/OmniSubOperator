/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: multi-column batch string extraction core
 *
 * Engine-agnostic core of omni_subop_extract_columns_batch. The row format
 * is the adapter's business: the core only sees what `locateRun` reports for
 * each (row, column).
 *
 * Data flow: the scan pass resolves the rows in runs of kAccessorRunSize,
 * hands each run to `locateRun` once (the adapter walks every row a single
 * time and fills all columns), and sums the out-of-line bytes per column.
 * The slot array, `numRows * numColumns` refs, is the pass-2 metadata. The
 * emit pass then runs once per column over the rows and decodes that
 * column's refs into its reserved buffer.
 */

#ifndef OMNI_SUBOP_EXTRACT_COLUMNS_BATCH_CORE_H
#define OMNI_SUBOP_EXTRACT_COLUMNS_BATCH_CORE_H

#include <cstring>
#include <memory>

#include "extract_strings_batch.h"
#include "ExtractStringsBatchCore.h"

/* OMNI_SUBOP_PREFETCH is undefined again at the end of
 * ExtractStringsBatchCore.h, so this core carries its own. */
#if defined(__GNUC__) || defined(__clang__)
#define OMNI_SUBOP_COLUMNS_PREFETCH(ptr) __builtin_prefetch((ptr), 0, 1)
#else
#define OMNI_SUBOP_COLUMNS_PREFETCH(ptr) ((void)0)
#endif

namespace omni {
namespace subop {
namespace core {

constexpr int32_t kColumnsStackSlotLimit = 512;

/* Row `index` of the batch: through the optional gather map, where a
 * negative entry selects a null output row. */
inline const char *ResolveColumnRow(const OmniSubOpExtractColumnsArgs &args, int32_t index)
{
    if (args.rowNumbers != nullptr) {
        const int32_t rowNumber = args.rowNumbers[index];
        return rowNumber >= 0 ? args.rows[rowNumber] : nullptr;
    }
    return args.rows[index];
}

/* See omni_subop_extract_columns_batch. */
inline int32_t ExtractColumnsBatch(
        const OmniSubOpExtractColumnsArgs *args,
        OmniSubOpExtractStringsResult *results)
{
    if (args == nullptr || args->numRows < 0 || args->numColumns <= 0 ||
        args->sinks == nullptr || args->locateRun == nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    const int32_t numRows = args->numRows;
    const int32_t numColumns = args->numColumns;

    if (results != nullptr) {
        for (int32_t column = 0; column < numColumns; ++column) {
            std::memset(&results[column], 0, sizeof(results[column]));
        }
    }
    if (numRows == 0) {
        return OMNI_SUBOP_OK;
    }
    if (args->rows == nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }

    const bool blockedDescending =
            (args->flags & OMNI_SUBOP_FLAG_BLOCKED_DESCENDING) != 0;
    const size_t slotsNeeded = static_cast<size_t>(numRows) * static_cast<size_t>(numColumns);

    /* (row, column) slots; (row r, column c) is at r * numColumns + c. Every
     * slot is written exactly once, so the heap array is not zero-filled. */
    OmniSubOpStringRef stackSlots[kColumnsStackSlotLimit];
    std::unique_ptr<OmniSubOpStringRef[]> heapSlots;
    OmniSubOpStringRef *slots = stackSlots;
    if (slotsNeeded > kColumnsStackSlotLimit) {
        heapSlots.reset(new OmniSubOpStringRef[slotsNeeded]);
        slots = heapSlots.get();
    }

    std::unique_ptr<uint64_t[]> totalBytes(new uint64_t[numColumns]);
    std::unique_ptr<uint32_t[]> nullRows(new uint32_t[numColumns]);
    std::unique_ptr<uint32_t[]> contiguousRows(new uint32_t[numColumns]);
    std::unique_ptr<uint32_t[]> blockedRows(new uint32_t[numColumns]);
    for (int32_t column = 0; column < numColumns; ++column) {
        totalBytes[column] = 0;
        nullRows[column] = 0;
        contiguousRows[column] = 0;
        blockedRows[column] = 0;
        const OmniSubOpStringSink &sink = args->sinks[column];
        if (sink.fillNotNull != nullptr) {
            sink.fillNotNull(sink.ctx, 0, numRows);
        }
    }

    /* Pass 1: resolve the rows, locate every column, sum the bytes. */
    const char *runRows[kAccessorRunSize];
    int32_t runIndex[kAccessorRunSize];
    const OmniSubOpStringRef nullRef{nullptr, 0, 0, OMNI_SUBOP_STRING_INVALID, 0};

    for (int32_t base = 0; base < numRows; base += kAccessorRunSize) {
        const int32_t chunkCount =
                (numRows - base < kAccessorRunSize) ? (numRows - base) : kAccessorRunSize;
        int32_t live = 0;
        for (int32_t k = 0; k < chunkCount; ++k) {
            const int32_t index = base + k;
            const char *row = ResolveColumnRow(*args, index);
            if (row == nullptr) {
                OmniSubOpStringRef *rowSlots = slots + static_cast<size_t>(index) * numColumns;
                for (int32_t column = 0; column < numColumns; ++column) {
                    rowSlots[column] = nullRef;
                    ++nullRows[column];
                }
                continue;
            }
            runRows[live] = row;
            runIndex[live] = index;
            ++live;
        }
        if (live == 0) {
            continue;
        }
        if (args->locateRun(
                    args->ctx, runRows, runIndex, live, numColumns, slots) != 0) {
            return OMNI_SUBOP_ERR_ACCESSOR;
        }
        for (int32_t k = 0; k < live; ++k) {
            const OmniSubOpStringRef *rowSlots =
                    slots + static_cast<size_t>(runIndex[k]) * numColumns;
            for (int32_t column = 0; column < numColumns; ++column) {
                const OmniSubOpStringRef &ref = rowSlots[column];
                if (ref.kind == OMNI_SUBOP_STRING_INVALID) {
                    ++nullRows[column];
                } else if (ref.kind == OMNI_SUBOP_STRING_CONTIGUOUS) {
                    if (ref.size != 0 && ref.data == nullptr) {
                        return OMNI_SUBOP_ERR_ACCESSOR;
                    }
                    ++contiguousRows[column];
                    totalBytes[column] += ref.size;
                } else if (ref.kind == OMNI_SUBOP_STRING_BLOCKED) {
                    if (ref.data == nullptr) {
                        return OMNI_SUBOP_ERR_ACCESSOR;
                    }
                    ++blockedRows[column];
                    totalBytes[column] += ref.size;
                } else {
                    /* INLINE and MULTI_PIECE are not produced by the adapters
                     * of this entry. */
                    return OMNI_SUBOP_ERR_ACCESSOR;
                }
                if (ref.data != nullptr) {
                    OMNI_SUBOP_COLUMNS_PREFETCH(ref.data);
                }
            }
        }
    }

    /* Pass 2: one emit pass per column. */
    uint32_t runSizes[kSinkRunSize];
    for (int32_t column = 0; column < numColumns; ++column) {
        const OmniSubOpStringSink &sink = args->sinks[column];
        if (totalBytes[column] > 0 &&
            (sink.reserve == nullptr ||
             (sink.emitOutOfLine == nullptr && sink.emitOutOfLineRun == nullptr))) {
            return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }
        if (nullRows[column] > 0 && sink.setNull == nullptr && sink.setNullRun == nullptr) {
            return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }

        char *dst = nullptr;
        if (totalBytes[column] > 0) {
            dst = sink.reserve(sink.ctx, totalBytes[column]);
            if (dst == nullptr) {
                return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
            }
        }

        /* Column `column` of row r is the ref at r * numColumns. */
        const size_t stride = static_cast<size_t>(numColumns);
        int32_t i = 0;
        while (i < numRows) {
            const OmniSubOpStringRef &first = slots[static_cast<size_t>(i) * stride + column];
            if (first.kind == OMNI_SUBOP_STRING_INVALID) {
                int32_t run = 0;
                while (i + run < numRows && run < kSinkRunSize &&
                       slots[static_cast<size_t>(i + run) * stride + column].kind ==
                               OMNI_SUBOP_STRING_INVALID) {
                    ++run;
                }
                if (sink.setNullRun != nullptr) {
                    sink.setNullRun(sink.ctx, i, run);
                } else {
                    for (int32_t k = 0; k < run; ++k) {
                        sink.setNull(sink.ctx, i + k);
                    }
                }
                i += run;
                continue;
            }

            const char *const firstDst = dst;
            int32_t run = 0;
            while (i + run < numRows && run < kSinkRunSize) {
                const OmniSubOpStringRef &ref = slots[static_cast<size_t>(i + run) * stride + column];
                if (ref.kind == OMNI_SUBOP_STRING_BLOCKED) {
                    const int32_t decoded = BlockedCopy(
                            dst, ref.data, ref.storageSize, ref.size, blockedDescending);
                    if (decoded < 0 || static_cast<uint32_t>(decoded) != ref.size) {
                        return OMNI_SUBOP_ERR_ACCESSOR;
                    }
                } else if (ref.kind == OMNI_SUBOP_STRING_CONTIGUOUS) {
                    CopyStringBytes(dst, ref.data, ref.size);
                } else {
                    break;
                }
                runSizes[run] = ref.size;
                dst += ref.size;
                ++run;
            }
            if (run == 0) {
                return OMNI_SUBOP_ERR_ACCESSOR;
            }
            if (sink.emitOutOfLineRun != nullptr) {
                sink.emitOutOfLineRun(sink.ctx, i, firstDst, runSizes, run);
            } else {
                const char *cursor = firstDst;
                for (int32_t k = 0; k < run; ++k) {
                    sink.emitOutOfLine(sink.ctx, i + k, cursor, runSizes[k]);
                    cursor += runSizes[k];
                }
            }
            i += run;
        }

        if (results != nullptr) {
            OmniSubOpExtractStringsResult &result = results[column];
            result.numRows = numRows;
            result.nullRows = nullRows[column];
            result.totalBytes = totalBytes[column];
            result.contiguousRows = contiguousRows[column];
            result.blockedRows = blockedRows[column];
        }
    }
    return OMNI_SUBOP_OK;
}

} // namespace core
} // namespace subop
} // namespace omni

#undef OMNI_SUBOP_COLUMNS_PREFETCH

#endif /* OMNI_SUBOP_EXTRACT_COLUMNS_BATCH_CORE_H */
