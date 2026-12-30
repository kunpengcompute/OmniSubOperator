/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: C++ half of the Auron (arrow-row) adapter
 *
 * See omni_subop_auron.h for the contract. This translation unit drives
 * `omni_subop_extract_strings_batch` once per string column with callbacks
 * written in C++ (see ExtractStringsBatchCore.h for the callback contract).
 *
 * Locating a column inside a row is what makes several string columns
 * expensive: column c starts where column c - 1 ends, and a string column's
 * length is only known after walking its block chain. Two cases are told
 * apart:
 *
 * - every column in front of the string column is fixed-width: its position
 *   is a constant and the callbacks read it directly;
 * - another string column comes first: before any kernel call, every row is
 *   walked once and the position and sizes of each such column are recorded
 *   in a table; the callbacks then only look them up.
 */

#include "adapters/auron/omni_subop_auron.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>
#if defined(_MSC_VER)
#include <malloc.h>
#endif

#include "kernel/common/block_encoding.h"
#include "kernel/common/error_code.h"
#include "kernel/extract_columns_batch.h"
#include "kernel/extract_strings_batch.h"
#include "kernel/ExtractStringsBatchCore.h"

namespace {

using omni::subop::core::BlockedChainLength;

constexpr uint8_t kNullSentinel = 0;
constexpr uint8_t kEmptySentinel = 1;
constexpr uint8_t kNonEmptySentinel = 2;
/* Upper bound for the bytes scanned while locating the columns of one row;
 * a chain that runs longer is not a valid encoding. */
constexpr uint32_t kMaxRowScan = 1u << 20;

/* Whether the payloads of the batch are bit-inverted (descending sort
 * options) is fixed per call, so it is a template parameter: the per-row code
 * then carries no branch for it. */
template <bool kDescending>
constexpr uint8_t invert(uint8_t value)
{
    return kDescending ? static_cast<uint8_t>(~value) : value;
}

/* Byte swap used by the big-endian fixed-width decoder; MSVC spells it
 * differently from GCC/Clang. */
inline uint64_t bswap64(uint64_t value)
{
#if defined(_MSC_VER)
    return _byteswap_uint64(value);
#else
    return __builtin_bswap64(value);
#endif
}

/* 64-byte aligned memory, as arrow expects its buffers to be. Returns NULL
 * when the size is zero or the allocation failed. */
void *alloc_aligned(uint64_t size)
{
    if (size == 0) {
        return nullptr;
    }
    const uint64_t rounded = (size + 63) / 64 * 64;
#if defined(_MSC_VER)
    return _aligned_malloc(static_cast<size_t>(rounded), 64);
#else
    return std::aligned_alloc(64, static_cast<size_t>(rounded));
#endif
}

void free_aligned(void *ptr)
{
#if defined(_MSC_VER)
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

/* Number of payload bytes readable after the value sentinel at `position` of
 * a row of `row_length` bytes, capped by the scan budget. The caller has
 * already checked that the sentinel itself fits. */
inline uint32_t chain_limit(int32_t row_length, uint32_t position)
{
    if (row_length == INT32_MAX) {
        return kMaxRowScan;
    }
    const int64_t remaining =
            static_cast<int64_t>(row_length) - static_cast<int64_t>(position) - 1;
    if (remaining <= 0) {
        return 0;
    }
    return static_cast<uint32_t>(std::min<int64_t>(remaining, kMaxRowScan));
}

/* ----------------------------------- sink ---------------------------------- */

/* Output of one string column while the kernel runs. */
struct ColumnSink {
    int32_t num_rows = 0;
    bool wide = false;
    char *values = nullptr;
    uint64_t values_len = 0;
    void *offsets = nullptr;
    uint8_t *nulls = nullptr;
    uint32_t null_count = 0;
    /* Next row whose offsets entry is not final yet. */
    int32_t cursor = 0;
    uint64_t written = 0;
    /* Set instead of failing in the middle of a run; checked after the call. */
    bool failed = false;
};

/* The caller has already validated the run range and sink_reserve rejected a
 * narrow-offset overflow, so this inner write needs no per-row checks. */
inline void set_offset_unchecked(ColumnSink &sink, int32_t index, uint64_t value)
{
    if (sink.wide) {
        static_cast<int64_t *>(sink.offsets)[index] = static_cast<int64_t>(value);
    } else {
        static_cast<int32_t *>(sink.offsets)[index] = static_cast<int32_t>(value);
    }
}

char *sink_reserve(void *ctx, uint64_t total_bytes)
{
    auto *sink = static_cast<ColumnSink *>(ctx);
    if (!sink->wide && total_bytes > static_cast<uint64_t>(INT32_MAX)) {
        sink->failed = true;
        return nullptr;
    }
    sink->values = static_cast<char *>(alloc_aligned(total_bytes));
    if (sink->values != nullptr) {
        sink->values_len = total_bytes;
    }
    return sink->values;
}

void sink_set_null_run(void *ctx, int32_t first_index, int32_t num_rows)
{
    auto *sink = static_cast<ColumnSink *>(ctx);
    if (first_index < 0 || num_rows < 0 ||
        static_cast<int64_t>(first_index) + num_rows > sink->num_rows) {
        sink->failed = true;
        return;
    }
    if (sink->nulls == nullptr) {
        /* Valid everywhere until a row is marked null. */
        const uint64_t bytes = (static_cast<uint64_t>(sink->num_rows) + 7) / 8;
        sink->nulls = static_cast<uint8_t *>(alloc_aligned(bytes));
        if (sink->nulls == nullptr) {
            sink->failed = true;
            return;
        }
        std::memset(sink->nulls, 0xff, static_cast<size_t>((bytes + 63) / 64 * 64));
    }
    for (int32_t k = 0; k < num_rows; ++k) {
        const int32_t index = first_index + k;
        sink->nulls[index / 8] &= static_cast<uint8_t>(~(1u << (index % 8)));
    }
    sink->null_count += static_cast<uint32_t>(num_rows);
}

/* Rows in [cursor, first_index) were not emitted: they are null and end where
 * this run starts. */
inline void open_run(ColumnSink &sink, int32_t first_index)
{
    if (first_index < sink.cursor || first_index > sink.num_rows) {
        sink.failed = true;
        return;
    }
    for (; sink.cursor <= first_index; ++sink.cursor) {
        set_offset_unchecked(sink, sink.cursor, sink.written);
    }
}

void sink_emit_out_of_line_run(
        void *ctx,
        int32_t first_index,
        const char * /*first_dst*/,
        const uint32_t *sizes,
        int32_t num_rows)
{
    auto *sink = static_cast<ColumnSink *>(ctx);
    /* Same defensive check the Rust sink performs: an emit that goes
     * backwards or past the batch must fail the call instead of silently
     * corrupting the offsets chain. */
    if (first_index < sink->cursor || first_index < 0 || num_rows < 0 ||
        static_cast<int64_t>(first_index) + num_rows > sink->num_rows) {
        sink->failed = true;
        return;
    }
    open_run(*sink, first_index);
    if (sink->failed) {
        return;
    }
    /* num_rows is int32 and each size is uint32, so the total is < 2^63 and
     * cannot overflow sink->written; the narrow-offset range was checked once
     * in sink_reserve before this run. */
    for (int32_t k = 0; k < num_rows; ++k) {
        sink->written += sizes[k];
        set_offset_unchecked(*sink, first_index + k + 1, sink->written);
    }
    if (sink->failed) {
        return;
    }
    sink->cursor = first_index + num_rows;
}

void sink_emit_out_of_line(
        void *ctx,
        int32_t index,
        const char * /*dst*/,
        uint32_t size)
{
    sink_emit_out_of_line_run(ctx, index, nullptr, &size, 1);
}

void sink_noop_fill(void * /*ctx*/, int32_t /*begin*/, int32_t /*end*/) {}

/* --------------------------------- accessor -------------------------------- */

/* Fills `ref` for a non-null value whose sentinel is at `row[0]`; returns
 * false when the value is not a valid encoding or does not fit in the
 * `available` bytes readable from `row`. */
template <bool kDescending>
inline bool locate_value(const char *row, uint32_t available, OmniSubOpStringRef *ref)
{
    if (available < 1) {
        return false;
    }
    const uint8_t sentinel = static_cast<uint8_t>(*row);
    const uint8_t *payload = reinterpret_cast<const uint8_t *>(row) + 1;
    ref->reserved = 0;
    if (sentinel == invert<kDescending>(kEmptySentinel)) {
        ref->data = row;
        ref->size = 0;
        ref->storageSize = 0;
        ref->kind = OMNI_SUBOP_STRING_CONTIGUOUS;
        return true;
    }
    if (sentinel != invert<kDescending>(kNonEmptySentinel)) {
        return false;
    }
    const uint32_t payload_available = static_cast<uint32_t>(
            std::min<uint32_t>(available - 1, kMaxRowScan));
    uint32_t decoded = 0;
    const int64_t storage =
            BlockedChainLength<kDescending>(payload, payload_available, &decoded);
    if (storage < 0) {
        return false;
    }
    ref->data = reinterpret_cast<const char *>(payload);
    ref->size = decoded;
    ref->storageSize = static_cast<uint32_t>(storage);
    ref->kind = OMNI_SUBOP_STRING_BLOCKED;
    return true;
}

/* Context of the callbacks for a string column that starts at a fixed byte
 * position of every row. Non-template, so both sort-order instantiations of
 * the callbacks may cast the same object without UB. */
struct FixedPositionCtx {
    uint32_t position = 0;
    const int32_t *row_lengths = nullptr;
};

/* Callbacks for a string column that starts at a fixed byte position of every
 * row. `offset` is ignored: the position comes from the context. */
template <bool kDescending>
struct FixedPosition {
    static int32_t is_null_run(
            void *ctx,
            const char *const *rows,
            const int32_t *indices,
            int32_t num_rows,
            int32_t /*offset*/,
            uint8_t *nulls_out)
    {
        const auto *fixed = static_cast<FixedPositionCtx *>(ctx);
        const uint32_t position = fixed->position;
        /* All-string keys may deliberately pass no row lengths (the trusted
         * entry or a caller with pre-validated rows); keep that path free of
         * per-row bounds checks. */
        if (fixed->row_lengths == nullptr) {
            for (int32_t k = 0; k < num_rows; ++k) {
                nulls_out[k] = static_cast<uint8_t>(
                        static_cast<uint8_t>(rows[k][position]) == kNullSentinel);
            }
            return 0;
        }
        for (int32_t k = 0; k < num_rows; ++k) {
            const int32_t row_length = fixed->row_lengths[indices[k]];
            if (row_length < 0 ||
                static_cast<int64_t>(position) + 1 > row_length) {
                return -1;
            }
            nulls_out[k] = static_cast<uint8_t>(
                    static_cast<uint8_t>(rows[k][position]) == kNullSentinel);
        }
        return 0;
    }

    static OmniSubOpStringKind get_run(
            void *ctx,
            const char *const *rows,
            const int32_t *indices,
            int32_t num_rows,
            int32_t /*offset*/,
            OmniSubOpStringRef *out)
    {
        const auto *fixed = static_cast<FixedPositionCtx *>(ctx);
        const uint32_t position = fixed->position;
        if (fixed->row_lengths == nullptr) {
            for (int32_t k = 0; k < num_rows; ++k) {
                const char *value = rows[k] + position;
                if (static_cast<uint8_t>(*value) == kNullSentinel) {
                    return OMNI_SUBOP_STRING_INVALID;
                }
                if (!locate_value<kDescending>(
                            value, kMaxRowScan + 1, &out[indices[k]])) {
                    return OMNI_SUBOP_STRING_INVALID;
                }
            }
            return OMNI_SUBOP_STRING_INLINE;
        }
        for (int32_t k = 0; k < num_rows; ++k) {
            const int32_t row_length = fixed->row_lengths[indices[k]];
            if (row_length < 0 ||
                static_cast<int64_t>(position) + 1 > row_length) {
                return OMNI_SUBOP_STRING_INVALID;
            }
            const char *value = rows[k] + position;
            if (static_cast<uint8_t>(*value) == kNullSentinel) {
                return OMNI_SUBOP_STRING_INVALID; /* the null check let a null row through */
            }
            const uint32_t available = static_cast<uint32_t>(
                    row_length - static_cast<int32_t>(position));
            if (!locate_value<kDescending>(value, available, &out[indices[k]])) {
                return OMNI_SUBOP_STRING_INVALID;
            }
        }
        return OMNI_SUBOP_STRING_INLINE; /* the "no error" kind of getRun */
    }

    /* The kernel requires `get` to be set as well and never calls it while
     * `getRun` is; it mirrors the run callback. */
    static OmniSubOpStringKind get(
            void *ctx,
            const char *row,
            int32_t /*offset*/,
            OmniSubOpStringRef *out)
    {
        const char *value = row + static_cast<FixedPositionCtx *>(ctx)->position;
        if (static_cast<uint8_t>(*value) == kNullSentinel) {
            return OMNI_SUBOP_STRING_INVALID;
        }
        return locate_value<kDescending>(value, kMaxRowScan + 1, out)
                ? out->kind : OMNI_SUBOP_STRING_INVALID;
    }
};

/* Position and sizes of one string column of one row, recorded by the
 * location table. */
struct Located {
    uint32_t position;
    uint32_t decoded;
    uint32_t storage;
};

/* Callbacks for a string column that follows another string column: position
 * and sizes are read from the location table, by row number. */
struct TablePosition {
    const Located *located = nullptr;
};

inline int32_t table_is_null_run(
        void *ctx,
        const char *const *rows,
        const int32_t *indices,
        int32_t num_rows,
        int32_t /*offset*/,
        uint8_t *nulls_out)
{
    const auto *position = static_cast<TablePosition *>(ctx);
    for (int32_t k = 0; k < num_rows; ++k) {
        const Located &located = position->located[indices[k]];
        nulls_out[k] = static_cast<uint8_t>(
                static_cast<uint8_t>(rows[k][located.position]) == kNullSentinel);
    }
    return 0;
}

inline OmniSubOpStringKind table_get_run(
        void *ctx,
        const char *const *rows,
        const int32_t *indices,
        int32_t num_rows,
        int32_t /*offset*/,
        OmniSubOpStringRef *out)
{
    const auto *position = static_cast<TablePosition *>(ctx);
    for (int32_t k = 0; k < num_rows; ++k) {
        const int32_t index = indices[k];
        const Located &located = position->located[index];
        const char *value = rows[k] + located.position;
        if (static_cast<uint8_t>(*value) == kNullSentinel) {
            return OMNI_SUBOP_STRING_INVALID; /* the null check let a null row through */
        }
        OmniSubOpStringRef &ref = out[index];
        ref.reserved = 0;
        ref.data = value;
        ref.size = 0;
        ref.storageSize = 0;
        ref.kind = OMNI_SUBOP_STRING_CONTIGUOUS; /* an empty value */
        if (located.storage != 0) {
            ref.data = value + 1;
            ref.size = located.decoded;
            ref.storageSize = located.storage;
            ref.kind = OMNI_SUBOP_STRING_BLOCKED;
        }
    }
    return OMNI_SUBOP_STRING_INLINE;
}

/* The kernel requires `get` to be set even when it only calls `getRun`. This
 * one cannot work on its own: the location table is indexed by row number,
 * which the per-row callback is not given. It reports an error instead of
 * guessing, so a kernel that ever called it would make the caller fall back
 * rather than read a wrong location. */
inline OmniSubOpStringKind table_get(
        void * /*ctx*/,
        const char * /*row*/,
        int32_t /*offset*/,
        OmniSubOpStringRef * /*out*/)
{
    return OMNI_SUBOP_STRING_INVALID;
}

/* Walks every row once and records the string columns that follow another
 * string column. `table[string_column][row]` is only written for those. */
template <bool kDescending>
int32_t build_location_table(
        const char *const *rows,
        const int32_t *row_lengths,
        int32_t num_rows,
        const int32_t *column_specs,
        int32_t num_columns,
        const std::vector<int32_t> &string_index_of,
        const std::vector<char> &needs_table,
        std::vector<Located> &table)
{
    for (int32_t i = 0; i < num_rows; ++i) {
        const uint8_t *row = reinterpret_cast<const uint8_t *>(rows[i]);
        if (row == nullptr) {
            continue; /* never handed to the callbacks */
        }
        const int32_t row_length =
                row_lengths != nullptr ? row_lengths[i] : INT32_MAX;
        if (row_length < 0) {
            return OMNI_SUBOP_ERR_ACCESSOR;
        }
        uint32_t position = 0;
        for (int32_t c = 0; c < num_columns; ++c) {
            const int32_t spec = column_specs[c];
            if (spec > 0) {
                position += 1 + static_cast<uint32_t>(spec);
                continue;
            }
            const size_t s = static_cast<size_t>(string_index_of[c]);
            if (static_cast<int64_t>(position) + 1 > row_length) {
                return OMNI_SUBOP_ERR_ACCESSOR;
            }
            const uint8_t sentinel = static_cast<uint8_t>(row[position]);
            if (sentinel == kNullSentinel || sentinel == invert<kDescending>(kEmptySentinel)) {
                if (needs_table[s]) {
                    table[s * static_cast<size_t>(num_rows) + static_cast<size_t>(i)] = {position, 0, 0};
                }
                position += 1;
                continue;
            }
            if (sentinel != invert<kDescending>(kNonEmptySentinel)) {
                return OMNI_SUBOP_ERR_ACCESSOR;
            }
            uint32_t decoded = 0;
            const int64_t storage = BlockedChainLength<kDescending>(
                    row + position + 1, chain_limit(row_length, position), &decoded);
            if (storage < 0) {
                return OMNI_SUBOP_ERR_ACCESSOR;
            }
            if (needs_table[s]) {
                table[s * static_cast<size_t>(num_rows) + static_cast<size_t>(i)] =
                        {position, decoded, static_cast<uint32_t>(storage)};
            }
            position += 1 + static_cast<uint32_t>(storage);
        }
    }
    return OMNI_SUBOP_OK;
}

void release(std::vector<ColumnSink> &sinks)
{
    for (ColumnSink &sink : sinks) {
        free_aligned(sink.values);
        free_aligned(sink.offsets);
        free_aligned(sink.nulls);
        sink.values = nullptr;
        sink.offsets = nullptr;
        sink.nulls = nullptr;
    }
}

} // namespace

namespace {

OmniSubOpStringSink sink_callbacks(ColumnSink &sink)
{
    OmniSubOpStringSink callbacks{};
    callbacks.ctx = &sink;
    callbacks.fillNotNull = &sink_noop_fill;
    callbacks.setNull = nullptr;
    callbacks.setNullRun = &sink_set_null_run;
    callbacks.reserve = &sink_reserve;
    callbacks.emitOutOfLine = &sink_emit_out_of_line;
    callbacks.emitOutOfLineRun = &sink_emit_out_of_line_run;
    return callbacks;
}

/* Output of one fixed-width column while the rows are walked. */
struct FixedColumn {
    int32_t kind = 0;
    int32_t width = 0;
    int32_t num_rows = 0;
    /* `num_rows * width` bytes, or one bit per row for booleans. */
    uint8_t *values = nullptr;
    /* Arrow validity bitmap (bit set = valid), allocated on the first null. */
    uint8_t *nulls = nullptr;
    uint32_t null_count = 0;

    /* Marks result row `index` null; false when the bitmap cannot be allocated. */
    bool mark_null(int32_t index)
    {
        if (nulls == nullptr) {
            const uint64_t bytes = (static_cast<uint64_t>(num_rows) + 7) / 8;
            nulls = static_cast<uint8_t *>(alloc_aligned(bytes));
            if (nulls == nullptr) {
                return false;
            }
            std::memset(nulls, 0xff, static_cast<size_t>((bytes + 63) / 64 * 64));
        }
        nulls[index / 8] &= static_cast<uint8_t>(~(1u << (index % 8)));
        ++null_count;
        return true;
    }
};

/* Everything the walk of one row needs. */
struct KeyContext {
    const OmniSubOpAuronColumnSpec *columns;
    int32_t num_columns;
    /* Per column: its index among the string columns, or -1. */
    const int32_t *string_index_of;
    /* Per column: its index among the fixed-width columns, or -1. */
    const int32_t *fixed_index_of;
    const int32_t *row_lengths;
    FixedColumn *fixed;
    int32_t num_fixed;
};

/* Reads the `width` (1, 2, 4 or 8) big-endian bytes at `p` as a number. The
 * width is a compile-time constant in each case: a copy of run-time length
 * would become a call per value, which measured an order of magnitude
 * slower. */
inline uint64_t load_fixed(const uint8_t *p, int32_t width)
{
    switch (width) {
        case 1:
            return p[0];
        case 2: {
            uint16_t value;
            std::memcpy(&value, p, sizeof(value));
            return value;
        }
        case 4: {
            uint32_t value;
            std::memcpy(&value, p, sizeof(value));
            return value;
        }
        default: {
            uint64_t value;
            std::memcpy(&value, p, sizeof(value));
            return value;
        }
    }
}

/* Stores the low `width` bytes of `value` in the machine's byte order. */
inline void store_fixed_value(uint8_t *dst, uint64_t value, int32_t width)
{
    switch (width) {
        case 1:
            dst[0] = static_cast<uint8_t>(value);
            return;
        case 2: {
            const uint16_t stored = static_cast<uint16_t>(value);
            std::memcpy(dst, &stored, sizeof(stored));
            return;
        }
        case 4: {
            const uint32_t stored = static_cast<uint32_t>(value);
            std::memcpy(dst, &stored, sizeof(stored));
            return;
        }
        default:
            std::memcpy(dst, &value, sizeof(value));
            return;
    }
}

/* Decodes the fixed-width value stored at `p` (the byte after the flag) into
 * `column` for result row `row`. */
template <bool kDescending>
inline void store_fixed(FixedColumn &column, int32_t row, const uint8_t *p)
{
    const int32_t width = column.width;
    if (column.kind == OMNI_SUBOP_AURON_BOOL) {
        /* arrow writes 0 or 1 and inverts it for descending order. */
        const uint8_t value = kDescending ? static_cast<uint8_t>(~*p) : *p;
        if (value != 0) {
            column.values[row / 8] |= static_cast<uint8_t>(1u << (row % 8));
        }
        return;
    }
    /* The encoded bytes are big endian: reverse them into a number. */
    uint64_t value = bswap64(load_fixed(p, width)) >> (64 - width * 8);
    const uint64_t mask = width == 8 ? ~uint64_t{0} : (uint64_t{1} << (width * 8)) - 1;
    /* Descending order inverts the value bytes; signed integers have their
     * top bit toggled to sort correctly. */
    if (kDescending) {
        value ^= mask;
    }
    if (column.kind == OMNI_SUBOP_AURON_SIGNED) {
        value ^= uint64_t{1} << (width * 8 - 1);
    }
    uint8_t *dst = column.values + static_cast<size_t>(row) * static_cast<size_t>(width);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    const uint64_t stored = bswap64(value << (64 - width * 8));
    std::memcpy(dst, &stored, static_cast<size_t>(width));
#else
    store_fixed_value(dst, value, width);
#endif
}

/* Walks one row from its first column to its last. String columns are
 * reported in `cells`, one ref per string column starting at the row's
 * index, as the kernel's locateRun expects; fixed-width columns are decoded
 * on the spot. Returns false when the row is not a valid encoding or is too
 * short for its columns. */
template <bool kDescending, bool kChecked>
inline bool walk_row(
        const KeyContext &ctx,
        const uint8_t *row,
        int32_t row_length,
        int32_t row_index,
        OmniSubOpStringRef *cells)
{
    if constexpr (kChecked) {
        if (row_length < 0) {
            return false;
        }
    }
    uint32_t position = 0;
    for (int32_t c = 0; c < ctx.num_columns; ++c) {
        const OmniSubOpAuronColumnSpec &spec = ctx.columns[c];
        const int32_t fixed_index = ctx.fixed_index_of[c];
        if (fixed_index >= 0) {
            /* The row length bounds every fixed-width read. */
            if constexpr (kChecked) {
                if (static_cast<int64_t>(position) + 1 + spec.width > row_length) {
                    return false;
                }
            }
            FixedColumn &column = ctx.fixed[fixed_index];
            /* As in arrow's decoder: a flag of 1 is a value, anything else a null. */
            if (row[position] == 1) {
                store_fixed<kDescending>(column, row_index, row + position + 1);
            } else if (!column.mark_null(row_index)) {
                return false;
            }
            position += 1 + static_cast<uint32_t>(spec.width);
            continue;
        }

        OmniSubOpStringRef &ref = cells[static_cast<size_t>(ctx.string_index_of[c])];
        if constexpr (kChecked) {
            if (static_cast<int64_t>(position) + 1 > row_length) {
                return false;
            }
        }
        const uint8_t sentinel = row[position];
        ref = OmniSubOpStringRef{nullptr, 0, 0, OMNI_SUBOP_STRING_INVALID, 0};
        if (sentinel == kNullSentinel) {
            position += 1;
        } else if (sentinel == invert<kDescending>(kEmptySentinel)) {
            ref.data = reinterpret_cast<const char *>(row + position);
            ref.kind = OMNI_SUBOP_STRING_CONTIGUOUS; /* an empty value */
            position += 1;
        } else if (sentinel == invert<kDescending>(kNonEmptySentinel)) {
            uint32_t decoded = 0;
            const int64_t storage = BlockedChainLength<kDescending>(
                    row + position + 1, chain_limit(row_length, position), &decoded);
            if (storage < 0) {
                return false;
            }
            ref.data = reinterpret_cast<const char *>(row + position + 1);
            ref.size = decoded;
            ref.storageSize = static_cast<uint32_t>(storage);
            ref.kind = OMNI_SUBOP_STRING_BLOCKED;
            position += 1 + static_cast<uint32_t>(storage);
        } else {
            return false;
        }
    }
    return true;
}

/* locateRun of the multi-column kernel for keys with fixed-width columns:
 * the kernel hands over a run of rows and their result indexes. */
template <bool kDescending, bool kChecked>
int32_t key_locate_run(
        void *ctx,
        const char *const *rows,
        const int32_t *indices,
        int32_t num_rows,
        int32_t num_columns,
        OmniSubOpStringRef *out)
{
    const KeyContext *keys = static_cast<const KeyContext *>(ctx);
    for (int32_t k = 0; k < num_rows; ++k) {
        const int32_t index = indices[k];
        OmniSubOpStringRef *cells =
                out + static_cast<size_t>(index) * static_cast<size_t>(num_columns);
        const int32_t row_length = kChecked ? keys->row_lengths[index] : INT32_MAX;
        if (!walk_row<kDescending, kChecked>(
                    *keys,
                    reinterpret_cast<const uint8_t *>(rows[k]),
                    row_length,
                    index,
                    cells)) {
            return -1;
        }
    }
    return 0;
}

/* Keys without any string column need no kernel: the rows are walked once. */
template <bool kDescending, bool kChecked>
int32_t decode_fixed_only(const KeyContext &keys, const char *const *rows, int32_t num_rows)
{
    for (int32_t i = 0; i < num_rows; ++i) {
        /* A NULL row pointer is null in every column. */
        if (rows[i] == nullptr) {
            for (int32_t f = 0; f < keys.num_fixed; ++f) {
                if (!keys.fixed[f].mark_null(i)) {
                    return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
                }
            }
            continue;
        }
        const int32_t row_length = kChecked ? keys.row_lengths[i] : INT32_MAX;
        if (!walk_row<kDescending, kChecked>(
                    keys,
                    reinterpret_cast<const uint8_t *>(rows[i]),
                    row_length,
                    i,
                    nullptr)) {
            return OMNI_SUBOP_ERR_ACCESSOR;
        }
    }
    return OMNI_SUBOP_OK;
}

/* The fused path is a prototype switch for the single-string case, where the
 * arrow-row layout is fixed and one pass can decode directly into the output.
 * Set OMNI_SUBOP_FUSED_SINGLE=0 to compare it with the generic kernel. */
inline bool fused_single_enabled()
{
    static const bool enabled = []() {
        const char *value = std::getenv("OMNI_SUBOP_FUSED_SINGLE");
        return value == nullptr || value[0] == '\0' || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

/* Decodes one arrow-row blocked payload into `dst` while walking the block
 * chain only once. `limit` is the number of payload bytes readable from
 * `payload`; `max_decoded` is the remaining room in the output buffer. */
template <bool kDescending>
inline int64_t decode_blocked_once(
        char *dst,
        const uint8_t *payload,
        uint32_t limit,
        uint64_t max_decoded)
{
    constexpr uint8_t kContinuation = kDescending
            ? static_cast<uint8_t>(~omni::subop::core::kBlockContinuation)
            : omni::subop::core::kBlockContinuation;
    constexpr uint32_t kMiniBytes = omni::subop::core::kMiniBlockSize + 1;
    constexpr uint32_t kBlockBytes = omni::subop::core::kBlockSize + 1;
    uint32_t pos = 0;
    uint32_t decoded = 0;
    if (limit < kMiniBytes) {
        return -1;
    }
    const uint32_t mini_last_pos = limit - kMiniBytes;
    for (int32_t block = 0; block < omni::subop::core::kMiniBlockCount; ++block) {
        if (pos > mini_last_pos) {
            return -1;
        }
        const uint8_t token = payload[pos + omni::subop::core::kMiniBlockSize];
        if (token != kContinuation) {
            const uint32_t valid =
                    omni::subop::core::BlockValidBytes<kDescending>(token);
            if (valid > omni::subop::core::kMiniBlockSize ||
                decoded > max_decoded || valid > max_decoded - decoded) {
                return -1;
            }
            omni::subop::core::CopyAndMaybeInvert<kDescending>(
                    dst + decoded, payload + pos, valid);
            return static_cast<int64_t>(decoded + valid);
        }
        if (decoded > max_decoded ||
            omni::subop::core::kMiniBlockSize > max_decoded - decoded) {
            return -1;
        }
        omni::subop::core::CopyAndMaybeInvert<kDescending>(
                dst + decoded, payload + pos, omni::subop::core::kMiniBlockSize);
        decoded += omni::subop::core::kMiniBlockSize;
        pos += kMiniBytes;
    }
    if (limit < kBlockBytes) {
        return -1;
    }
    const uint32_t block_last_pos = limit - kBlockBytes;
    for (;;) {
        if (pos > block_last_pos) {
            return -1;
        }
        const uint8_t token = payload[pos + omni::subop::core::kBlockSize];
        if (token != kContinuation) {
            const uint32_t valid =
                    omni::subop::core::BlockValidBytes<kDescending>(token);
            if (valid > omni::subop::core::kBlockSize ||
                decoded > max_decoded || valid > max_decoded - decoded) {
                return -1;
            }
            omni::subop::core::CopyAndMaybeInvert<kDescending>(
                    dst + decoded, payload + pos, valid);
            return static_cast<int64_t>(decoded + valid);
        }
        if (decoded > max_decoded ||
            omni::subop::core::kBlockSize > max_decoded - decoded) {
            return -1;
        }
        omni::subop::core::CopyAndMaybeInvert<kDescending>(
                dst + decoded, payload + pos, omni::subop::core::kBlockSize);
        decoded += omni::subop::core::kBlockSize;
        pos += kBlockBytes;
    }
}

/* One-pass decoder for exactly one string column and no fixed-width columns.
 * The generic kernel first writes one 24-byte OmniSubOpStringRef per row and
 * then walks the block chains again for the emit pass. Here the arrow-row
 * layout is known, so offsets and values are written directly in one walk. */
template <bool kDescending, bool kChecked>
int32_t decode_single_string_fused(
        const char *const *rows,
        const int32_t *row_lengths,
        int32_t num_rows,
        uint64_t values_capacity,
        ColumnSink &sink)
{
    if (sink.offsets == nullptr) {
        return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
    }
    if (!sink.wide && values_capacity > static_cast<uint64_t>(INT32_MAX)) {
        return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
    }
    set_offset_unchecked(sink, 0, 0);
    uint64_t written = 0;
    for (int32_t i = 0; i < num_rows; ++i) {
        const char *row = rows[i];
        if (row == nullptr) {
            sink_set_null_run(&sink, i, 1);
            if (sink.failed) {
                return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
            }
            set_offset_unchecked(sink, i + 1, written);
            continue;
        }
        int32_t row_length = 0;
        if constexpr (kChecked) {
            row_length = row_lengths[i];
            if (row_length < 1) {
                return OMNI_SUBOP_ERR_ACCESSOR;
            }
        }
        const uint8_t sentinel = static_cast<uint8_t>(row[0]);
        if (sentinel == kNullSentinel) {
            sink_set_null_run(&sink, i, 1);
            if (sink.failed) {
                return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
            }
            set_offset_unchecked(sink, i + 1, written);
            continue;
        }
        if (sentinel == invert<kDescending>(kEmptySentinel)) {
            set_offset_unchecked(sink, i + 1, written);
            continue;
        }
        if (sentinel != invert<kDescending>(kNonEmptySentinel)) {
            return OMNI_SUBOP_ERR_ACCESSOR;
        }
        const uint32_t limit = [&]() -> uint32_t {
            if constexpr (kChecked) {
                return chain_limit(row_length, 0);
            } else {
                return kMaxRowScan;
            }
        }();
        if (written >= values_capacity) {
            return OMNI_SUBOP_ERR_ACCESSOR;
        }
        const int64_t decoded = decode_blocked_once<kDescending>(
                sink.values + written,
                reinterpret_cast<const uint8_t *>(row) + 1,
                limit,
                values_capacity - written);
        if (decoded < 0) {
            return OMNI_SUBOP_ERR_ACCESSOR;
        }
        written += static_cast<uint64_t>(decoded);
        set_offset_unchecked(sink, i + 1, written);
    }
    if (written == 0) {
        free_aligned(sink.values);
        sink.values = nullptr;
    }
    sink.values_len = written;
    sink.written = written;
    sink.cursor = num_rows;
    return OMNI_SUBOP_OK;
}
/* The row layout, as `locate_run` needs it. */
struct LocateContext {
    /* Bytes occupied by the fixed-width columns in front of string column j,
     * counted from the end of string column j - 1 (or from the start of the
     * row for j = 0). */
    std::vector<uint32_t> fixed_skip;
    /* Optional row lengths: when non-NULL, every sentinel and block-chain read
     * is bounded by the bytes left in the row. */
    const int32_t *row_lengths = nullptr;
};

/* Walks each row once, from its first column to its last, and reports every
 * string column of the row: fixed-width columns are stepped over, and a
 * string column's length tells where the next column starts. Nulls are
 * reported here as well, so no separate null check is needed. */
template <bool kDescending, bool kChecked>
int32_t locate_run(
        void *ctx,
        const char *const *rows,
        const int32_t *indices,
        int32_t num_rows,
        int32_t num_columns,
        OmniSubOpStringRef *out)
{
    const auto *layout = static_cast<const LocateContext *>(ctx);
    const uint32_t *fixed_skip = layout->fixed_skip.data();
    const int32_t *row_lengths = layout->row_lengths;
    for (int32_t k = 0; k < num_rows; ++k) {
        const int32_t index = indices[k];
        const int32_t row_length = kChecked ? row_lengths[index] : INT32_MAX;
        if constexpr (kChecked) {
            if (row_length < 0) {
                return -1;
            }
        }
        const uint8_t *row = reinterpret_cast<const uint8_t *>(rows[k]);
        OmniSubOpStringRef *cells =
                out + static_cast<size_t>(index) * static_cast<size_t>(num_columns);
        uint32_t position = 0;
        for (int32_t j = 0; j < num_columns; ++j) {
            position += fixed_skip[j];
            if constexpr (kChecked) {
                if (static_cast<int64_t>(position) + 1 > row_length) {
                    return -1;
                }
            }
            const uint8_t sentinel = row[position];
            OmniSubOpStringRef ref{nullptr, 0, 0, OMNI_SUBOP_STRING_INVALID, 0};
            if (sentinel == kNullSentinel) {
                position += 1;
            } else if (sentinel == invert<kDescending>(kEmptySentinel)) {
                ref.data = reinterpret_cast<const char *>(row + position);
                ref.kind = OMNI_SUBOP_STRING_CONTIGUOUS; /* an empty value */
                position += 1;
            } else if (sentinel == invert<kDescending>(kNonEmptySentinel)) {
                uint32_t decoded = 0;
                const uint32_t chain =
                        kChecked ? chain_limit(row_length, position) : kMaxRowScan;
                const int64_t storage = BlockedChainLength<kDescending>(
                        row + position + 1, chain, &decoded);
                if (storage < 0) {
                    return -1;
                }
                ref.data = reinterpret_cast<const char *>(row + position + 1);
                ref.size = decoded;
                ref.storageSize = static_cast<uint32_t>(storage);
                ref.kind = OMNI_SUBOP_STRING_BLOCKED;
                position += 1 + static_cast<uint32_t>(storage);
            } else {
                return -1;
            }
            cells[j] = ref;
        }
    }
    return 0;
}

/* One kernel call for the whole batch: the kernel resolves the rows once and
 * `locate_run` reports every string column of a run at a time. */
template <bool kChecked>
int32_t extract_one_pass(
        const char *const *rows,
        const int32_t *row_lengths,
        int32_t num_rows,
        const int32_t *column_specs,
        int32_t num_columns,
        bool is_descending,
        std::vector<ColumnSink> &sinks,
        KeyContext *keys)
{
    LocateContext context;
    context.fixed_skip.resize(sinks.size(), 0);
    const bool use_lengths = kChecked && row_lengths != nullptr;
    context.row_lengths = use_lengths ? row_lengths : nullptr;
    {
        /* Fixed-width bytes between consecutive string columns. */
        size_t next = 0;
        uint32_t skip = 0;
        for (int32_t c = 0; c < num_columns; ++c) {
            if (column_specs[c] > 0) {
                skip += 1 + static_cast<uint32_t>(column_specs[c]);
            } else {
                context.fixed_skip[next++] = skip;
                skip = 0;
            }
        }
    }
    std::vector<OmniSubOpStringSink> callbacks(sinks.size());
    for (size_t s = 0; s < sinks.size(); ++s) {
        callbacks[s] = sink_callbacks(sinks[s]);
    }

    OmniSubOpExtractColumnsArgs args{};
    args.rows = rows;
    args.numRows = num_rows;
    args.numColumns = static_cast<int32_t>(sinks.size());
    if (keys != nullptr) {
        /* Fixed-width columns are decoded while the rows are walked. */
        args.ctx = keys;
        if (use_lengths) {
            args.locateRun = is_descending
                    ? &key_locate_run<true, true>
                    : &key_locate_run<false, true>;
        } else {
            args.locateRun = is_descending
                    ? &key_locate_run<true, false>
                    : &key_locate_run<false, false>;
        }
    } else {
        args.ctx = &context;
        if (use_lengths) {
            args.locateRun = is_descending
                    ? &locate_run<true, true>
                    : &locate_run<false, true>;
        } else {
            args.locateRun = is_descending
                    ? &locate_run<true, false>
                    : &locate_run<false, false>;
        }
    }
    args.sinks = callbacks.data();
    args.flags = is_descending ? OMNI_SUBOP_FLAG_BLOCKED_DESCENDING : 0;
    const int32_t status = omni_subop_extract_columns_batch(&args, nullptr);
    if (status != OMNI_SUBOP_OK) {
        return status;
    }
    for (ColumnSink &sink : sinks) {
        /* Trailing rows that were not emitted are null. */
        open_run(sink, num_rows);
        if (sink.failed) {
            return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }
    }
    return OMNI_SUBOP_OK;
}

/* One kernel call per string column; the callbacks locate their column
 * themselves, through the location table when another string column comes
 * before it. Kept as the alternative to the one-pass path. */
int32_t extract_per_column_kernel(
        const char *const *rows,
        const int32_t *row_lengths,
        int32_t num_rows,
        const int32_t *column_specs,
        int32_t num_columns,
        const std::vector<int32_t> &string_index_of,
        bool is_descending,
        std::vector<ColumnSink> &sinks)
{
    const size_t string_columns = sinks.size();

    /* A string column needs the location table when another string column
     * comes before it; otherwise its position is a constant. */
    std::vector<char> needs_table(string_columns, 0);
    bool saw_string = false;
    for (int32_t c = 0; c < num_columns; ++c) {
        if (column_specs[c] <= 0) {
            needs_table[static_cast<size_t>(string_index_of[static_cast<size_t>(c)])] =
                    static_cast<char>(saw_string);
            saw_string = true;
        }
    }
    std::vector<Located> table;
    if (saw_string && needs_table.size() > 1) {
        bool any = false;
        for (char flag : needs_table) {
            any = any || flag != 0;
        }
        if (any) {
            table.resize(string_columns * static_cast<size_t>(num_rows));
            const int32_t status = is_descending
                    ? build_location_table<true>(
                              rows, row_lengths, num_rows, column_specs, num_columns,
                              string_index_of, needs_table, table)
                    : build_location_table<false>(
                              rows, row_lengths, num_rows, column_specs, num_columns,
                              string_index_of, needs_table, table);
            if (status != OMNI_SUBOP_OK) {
                return status;
            }
        }
    }

    for (size_t s = 0; s < string_columns; ++s) {
        ColumnSink &sink = sinks[s];
        FixedPositionCtx fixed;
        TablePosition tabulated;
        OmniSubOpStringAccessor accessor{};
        if (needs_table[s]) {
            /* The sort order does not matter here: the table was built for it. */
            tabulated.located = table.data() + s * static_cast<size_t>(num_rows);
            accessor.ctx = &tabulated;
            accessor.get = &table_get;
            accessor.isNullRun = &table_is_null_run;
            accessor.getRun = &table_get_run;
        } else {
            /* Sum of the encoded lengths of the fixed-width columns in front. */
            uint32_t position = 0;
            for (int32_t c = 0; c < num_columns; ++c) {
                if (string_index_of[static_cast<size_t>(c)] == static_cast<int32_t>(s)) {
                    break;
                }
                position += 1 + static_cast<uint32_t>(column_specs[c]);
            }
            fixed.position = position;
            fixed.row_lengths = row_lengths;
            accessor.ctx = &fixed;
            if (is_descending) {
                accessor.get = &FixedPosition<true>::get;
                accessor.isNullRun = &FixedPosition<true>::is_null_run;
                accessor.getRun = &FixedPosition<true>::get_run;
            } else {
                accessor.get = &FixedPosition<false>::get;
                accessor.isNullRun = &FixedPosition<false>::is_null_run;
                accessor.getRun = &FixedPosition<false>::get_run;
            }
        }

        OmniSubOpExtractStringsArgs args{};
        args.rows = rows;
        args.numRows = num_rows;
        args.hasNulls = 0; /* nulls are reported by the accessor */
        args.accessor = accessor;
        args.sink = sink_callbacks(sink);
        args.flags = is_descending ? OMNI_SUBOP_FLAG_BLOCKED_DESCENDING : 0;
        OmniSubOpExtractStringsResult counters{};
        const int32_t status = omni_subop_extract_strings_batch(&args, &counters);
        if (status == OMNI_SUBOP_OK) {
            /* Trailing rows that were not emitted are null. */
            open_run(sink, num_rows);
        }
        if (status != OMNI_SUBOP_OK || sink.failed) {
            return status != OMNI_SUBOP_OK ? status : OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }
    }
    return OMNI_SUBOP_OK;
}

} // namespace

template <bool kChecked>
int32_t extract_keys_impl(
        const char *const *rows,
        const int32_t *row_lengths,
        int32_t num_rows,
        const OmniSubOpAuronColumnSpec *columns,
        int32_t num_columns,
        int32_t descending,
        uint64_t input_bytes_hint,
        OmniSubOpAuronColumn *out)
{
    if (rows == nullptr || num_rows < 0 || num_columns < 0 ||
        (columns == nullptr && num_columns > 0) ||
        (out == nullptr && num_columns > 0)) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    const bool is_descending = descending != 0;

    /* The containers live outside the try block so the handler can release
     * the buffers of any column allocated before an exception. */
    std::vector<int32_t> string_index_of;
    std::vector<int32_t> fixed_index_of;
    std::vector<ColumnSink> sinks;
    std::vector<FixedColumn> fixed;
    const auto release_all = [&]() {
        release(sinks);
        for (FixedColumn &column : fixed) {
            free_aligned(column.values);
            free_aligned(column.nulls);
            column.values = nullptr;
            column.nulls = nullptr;
        }
    };

    try {
        /* Validate the columns and index them by kind. */
        string_index_of.assign(static_cast<size_t>(num_columns), -1);
        fixed_index_of.assign(static_cast<size_t>(num_columns), -1);
        for (int32_t c = 0; c < num_columns; ++c) {
            const OmniSubOpAuronColumnSpec &spec = columns[c];
            if (spec.kind == OMNI_SUBOP_AURON_STRING32 ||
                spec.kind == OMNI_SUBOP_AURON_STRING64) {
                string_index_of[static_cast<size_t>(c)] =
                        static_cast<int32_t>(sinks.size());
                ColumnSink sink;
                sink.num_rows = num_rows;
                sink.wide = spec.kind == OMNI_SUBOP_AURON_STRING64;
                sinks.push_back(sink);
            } else if (spec.kind == OMNI_SUBOP_AURON_SIGNED ||
                       spec.kind == OMNI_SUBOP_AURON_UNSIGNED) {
                if (spec.width != 1 && spec.width != 2 && spec.width != 4 &&
                    spec.width != 8) {
                    return OMNI_SUBOP_ERR_INVALID_ARG;
                }
                fixed_index_of[static_cast<size_t>(c)] =
                        static_cast<int32_t>(fixed.size());
                FixedColumn column;
                column.kind = spec.kind;
                column.width = spec.width;
                column.num_rows = num_rows;
                fixed.push_back(column);
            } else if (spec.kind == OMNI_SUBOP_AURON_BOOL && spec.width == 1) {
                fixed_index_of[static_cast<size_t>(c)] =
                        static_cast<int32_t>(fixed.size());
                FixedColumn column;
                column.kind = spec.kind;
                column.width = spec.width;
                column.num_rows = num_rows;
                fixed.push_back(column);
            } else {
                return OMNI_SUBOP_ERR_INVALID_ARG;
            }
        }

        /* The checked entry requires lengths for fixed-width columns; the
         * trusted entry omits them by contract. */
        if constexpr (kChecked) {
            if (!fixed.empty() && row_lengths == nullptr) {
                return OMNI_SUBOP_ERR_INVALID_ARG;
            }
        }
        const int32_t *effective_lengths = kChecked ? row_lengths : nullptr;

        for (int32_t c = 0; c < num_columns; ++c) {
            out[c] = OmniSubOpAuronColumn{};
            out[c].num_rows = num_rows;
        }
        if (num_rows == 0 || num_columns == 0) {
            return OMNI_SUBOP_OK;
        }

        /* Output buffers first, so nothing below can fail after a row was read
         * except the reading itself. */
        for (ColumnSink &sink : sinks) {
            const uint64_t width = sink.wide ? 8 : 4;
            sink.offsets =
                    alloc_aligned((static_cast<uint64_t>(num_rows) + 1) * width);
            if (sink.offsets == nullptr) {
                release_all();
                return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
            }
        }
        for (FixedColumn &column : fixed) {
            if (column.kind == OMNI_SUBOP_AURON_BOOL) {
                /* One bit per row, rounded up like every buffer here; false is 0. */
                const uint64_t bytes =
                        ((static_cast<uint64_t>(num_rows) + 7) / 8 + 63) / 64 * 64;
                column.values = static_cast<uint8_t *>(alloc_aligned(bytes));
                if (column.values != nullptr) {
                    std::memset(column.values, 0, static_cast<size_t>(bytes));
                }
            } else {
                column.values = static_cast<uint8_t *>(alloc_aligned(
                        static_cast<uint64_t>(num_rows) *
                        static_cast<uint64_t>(column.width)));
            }
            if (column.values == nullptr) {
                release_all();
                return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
            }
        }

        /* A NULL row pointer is null in every column. The kernel never hands
         * such rows to the callback, so their fixed-width columns are marked
         * here; keys without a string column mark them in their own walk
         * instead. */
        for (int32_t i = 0; !sinks.empty() && i < num_rows; ++i) {
            if (rows[i] != nullptr) {
                continue;
            }
            for (FixedColumn &column : fixed) {
                if (!column.mark_null(i)) {
                    release_all();
                    return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
                }
            }
        }

        KeyContext keys;
        keys.columns = columns;
        keys.num_columns = num_columns;
        keys.string_index_of = string_index_of.data();
        keys.fixed_index_of = fixed_index_of.data();
        keys.row_lengths = effective_lengths;
        keys.fixed = fixed.data();
        keys.num_fixed = static_cast<int32_t>(fixed.size());

        int32_t status = OMNI_SUBOP_OK;
        bool handled = false;

        /* Single string column: decode directly into offsets and values in one
         * walk when an upper bound for the batch's decoded bytes is known. */
        if (fused_single_enabled() && fixed.empty() && sinks.size() == 1) {
            uint64_t values_capacity = input_bytes_hint;
            if constexpr (kChecked) {
                if (row_lengths != nullptr) {
                    values_capacity = 0;
                    for (int32_t i = 0; i < num_rows; ++i) {
                        if (row_lengths[i] < 0) {
                            release_all();
                            return OMNI_SUBOP_ERR_ACCESSOR;
                        }
                        values_capacity += static_cast<uint64_t>(row_lengths[i]);
                    }
                } else {
                    values_capacity = 0;
                }
            }
            if (values_capacity > 0) {
                ColumnSink &sink = sinks[0];
                if (!sink.wide && values_capacity > static_cast<uint64_t>(INT32_MAX)) {
                    release_all();
                    return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
                }
                sink.values = static_cast<char *>(alloc_aligned(values_capacity));
                if (sink.values == nullptr) {
                    release_all();
                    return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
                }
                status = is_descending
                        ? decode_single_string_fused<true, kChecked>(
                                  rows, effective_lengths, num_rows, values_capacity, sink)
                        : decode_single_string_fused<false, kChecked>(
                                  rows, effective_lengths, num_rows, values_capacity, sink);
                if (status == OMNI_SUBOP_OK) {
                    open_run(sink, num_rows);
                    if (sink.failed) {
                        status = OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
                    }
                }
                handled = true;
            }
        }

        if (!handled) {
            if (sinks.empty()) {
                status = is_descending
                        ? decode_fixed_only<true, kChecked>(keys, rows, num_rows)
                        : decode_fixed_only<false, kChecked>(keys, rows, num_rows);
            } else if (fixed.empty() && sinks.size() == 1) {
                /* A single string column and nothing else: the per-column path. */
                const int32_t specs[1] = {columns[0].kind};
                status = extract_per_column_kernel(
                        rows, effective_lengths, num_rows, specs, 1, string_index_of,
                        is_descending, sinks);
            } else {
                /* `column_specs` of the per-column helpers: a positive entry is a
                 * fixed-width column of that many bytes, which the walk skips or
                 * decodes depending on `keys`. */
                std::vector<int32_t> specs;
                specs.reserve(static_cast<size_t>(num_columns));
                for (int32_t c = 0; c < num_columns; ++c) {
                    specs.push_back(columns[c].kind <= 0 ? columns[c].kind : columns[c].width);
                }
                status = extract_one_pass<kChecked>(
                        rows, effective_lengths, num_rows, specs.data(), num_columns,
                        is_descending, sinks, fixed.empty() ? nullptr : &keys);
            }
        }
        if (status != OMNI_SUBOP_OK) {
            release_all();
            return status;
        }

        for (int32_t c = 0; c < num_columns; ++c) {
            OmniSubOpAuronColumn &column = out[c];
            const int32_t string_index = string_index_of[static_cast<size_t>(c)];
            if (string_index >= 0) {
                const ColumnSink &sink = sinks[static_cast<size_t>(string_index)];
                column.values = sink.values;
                column.values_len = sink.values_len;
                column.offsets = sink.offsets;
                column.nulls = sink.nulls;
                column.null_count = sink.null_count;
            } else {
                FixedColumn &decoded =
                        fixed[static_cast<size_t>(fixed_index_of[static_cast<size_t>(c)])];
                if (decoded.kind == OMNI_SUBOP_AURON_BOOL) {
                    column.values = reinterpret_cast<char *>(decoded.values);
                    column.values_len =
                            ((static_cast<uint64_t>(num_rows) + 7) / 8 + 63) / 64 * 64;
                } else {
                    column.values = reinterpret_cast<char *>(decoded.values);
                    column.values_len = static_cast<uint64_t>(num_rows) *
                            static_cast<uint64_t>(decoded.width);
                }
                column.nulls = decoded.nulls;
                column.null_count = decoded.null_count;
            }
        }
        return OMNI_SUBOP_OK;
    } catch (...) {
        /* std::vector growth or any other allocation can throw bad_alloc;
         * letting a C++ exception cross the C ABI into Rust is UB. */
        release_all();
        return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
    }
}

extern "C" int32_t omni_subop_auron_extract_keys(
        const char *const *rows,
        const int32_t *row_lengths,
        int32_t num_rows,
        const OmniSubOpAuronColumnSpec *columns,
        int32_t num_columns,
        int32_t descending,
        OmniSubOpAuronColumn *out)
{
    return extract_keys_impl<true>(
            rows, row_lengths, num_rows, columns, num_columns, descending, 0, out);
}

extern "C" int32_t omni_subop_auron_extract_keys_trusted(
        const char *const *rows,
        int32_t num_rows,
        const OmniSubOpAuronColumnSpec *columns,
        int32_t num_columns,
        int32_t descending,
        uint64_t input_bytes_hint,
        OmniSubOpAuronColumn *out)
{
    return extract_keys_impl<false>(
            rows, nullptr, num_rows, columns, num_columns, descending,
            input_bytes_hint, out);
}

extern "C" void omni_subop_auron_free(void *ptr)
{
    free_aligned(ptr);
}
