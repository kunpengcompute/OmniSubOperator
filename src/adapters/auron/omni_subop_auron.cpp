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

#include <cstdlib>
#include <cstring>
#include <vector>

#include "kernel/common/error_code.h"
#include "kernel/extract_columns_batch.h"
#include "kernel/extract_strings_batch.h"

namespace {

constexpr uint32_t kMiniBlockSize = 8;
constexpr int32_t kMiniBlockCount = 4;
constexpr uint32_t kBlockSize = 32;
constexpr uint8_t kNullSentinel = 0;
constexpr uint8_t kEmptySentinel = 1;
constexpr uint8_t kNonEmptySentinel = 2;
constexpr uint8_t kBlockContinuation = 0xff;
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

/* Encoded length of the block chain starting at `payload` (tokens included),
 * with the decoded length written to `*decoded`; -1 when the chain is
 * malformed. The value sentinel has already been consumed by the caller. */
template <bool kDescending>
inline int64_t chain_length(const uint8_t *payload, uint32_t *decoded)
{
    constexpr uint8_t kContinuation = invert<kDescending>(kBlockContinuation);
    uint32_t pos = 0;
    uint32_t len = 0;
    for (int32_t block = 0; block < kMiniBlockCount; ++block) {
        if (pos + kMiniBlockSize + 1 > kMaxRowScan) {
            return -1;
        }
        const uint8_t token = payload[pos + kMiniBlockSize];
        if (token != kContinuation) {
            const uint32_t valid = invert<kDescending>(token);
            if (valid > kMiniBlockSize) {
                return -1;
            }
            *decoded = len + valid;
            return pos + kMiniBlockSize + 1;
        }
        len += kMiniBlockSize;
        pos += kMiniBlockSize + 1;
    }
    for (;;) {
        if (pos + kBlockSize + 1 > kMaxRowScan) {
            return -1;
        }
        const uint8_t token = payload[pos + kBlockSize];
        if (token != kContinuation) {
            const uint32_t valid = invert<kDescending>(token);
            if (valid > kBlockSize) {
                return -1;
            }
            *decoded = len + valid;
            return pos + kBlockSize + 1;
        }
        len += kBlockSize;
        pos += kBlockSize + 1;
    }
}

/* 64-byte aligned memory, as arrow expects its buffers to be; released by
 * std::free(), which is what omni_subop_auron_free() calls. Returns NULL when
 * the size is zero or the allocation failed. */
void *alloc_aligned(uint64_t size)
{
    if (size == 0) {
        return nullptr;
    }
    const uint64_t rounded = (size + 63) / 64 * 64;
    return std::aligned_alloc(64, static_cast<size_t>(rounded));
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

inline void set_offset(ColumnSink &sink, int32_t index, uint64_t value)
{
    if (sink.wide) {
        static_cast<int64_t *>(sink.offsets)[index] = static_cast<int64_t>(value);
    } else {
        if (value > static_cast<uint64_t>(INT32_MAX)) {
            sink.failed = true;
            return;
        }
        static_cast<int32_t *>(sink.offsets)[index] = static_cast<int32_t>(value);
    }
}

char *sink_reserve(void *ctx, uint64_t total_bytes)
{
    auto *sink = static_cast<ColumnSink *>(ctx);
    sink->values = static_cast<char *>(alloc_aligned(total_bytes));
    if (sink->values != nullptr) {
        sink->values_len = total_bytes;
    }
    return sink->values;
}

void sink_set_null_run(void *ctx, int32_t first_index, int32_t num_rows)
{
    auto *sink = static_cast<ColumnSink *>(ctx);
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
    for (; sink.cursor <= first_index; ++sink.cursor) {
        set_offset(sink, sink.cursor, sink.written);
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
    open_run(*sink, first_index);
    for (int32_t k = 0; k < num_rows; ++k) {
        sink->written += sizes[k];
        set_offset(*sink, first_index + k + 1, sink->written);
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
 * false when the value is not a valid encoding. */
template <bool kDescending>
inline bool locate_value(const char *row, OmniSubOpStringRef *ref)
{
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
    uint32_t decoded = 0;
    const int64_t storage = chain_length<kDescending>(payload, &decoded);
    if (storage < 0) {
        return false;
    }
    ref->data = reinterpret_cast<const char *>(payload);
    ref->size = decoded;
    ref->storageSize = static_cast<uint32_t>(storage);
    ref->kind = OMNI_SUBOP_STRING_BLOCKED;
    return true;
}

/* Callbacks for a string column that starts at a fixed byte position of every
 * row. `offset` is ignored: the position comes from the context. */
template <bool kDescending>
struct FixedPosition {
    uint32_t position = 0;

    static int32_t is_null_run(
            void *ctx,
            const char *const *rows,
            const int32_t * /*indices*/,
            int32_t num_rows,
            int32_t /*offset*/,
            uint8_t *nulls_out)
    {
        const uint32_t position = static_cast<FixedPosition *>(ctx)->position;
        for (int32_t k = 0; k < num_rows; ++k) {
            nulls_out[k] =
                    static_cast<uint8_t>(static_cast<uint8_t>(rows[k][position]) == kNullSentinel);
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
        const uint32_t position = static_cast<FixedPosition *>(ctx)->position;
        for (int32_t k = 0; k < num_rows; ++k) {
            const char *value = rows[k] + position;
            if (static_cast<uint8_t>(*value) == kNullSentinel) {
                return OMNI_SUBOP_STRING_INVALID; /* the null check let a null row through */
            }
            if (!locate_value<kDescending>(value, &out[indices[k]])) {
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
        const char *value = row + static_cast<FixedPosition *>(ctx)->position;
        if (static_cast<uint8_t>(*value) == kNullSentinel) {
            return OMNI_SUBOP_STRING_INVALID;
        }
        return locate_value<kDescending>(value, out) ? out->kind : OMNI_SUBOP_STRING_INVALID;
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
        uint32_t position = 0;
        for (int32_t c = 0; c < num_columns; ++c) {
            const int32_t spec = column_specs[c];
            if (spec > 0) {
                position += 1 + static_cast<uint32_t>(spec);
                continue;
            }
            const size_t s = static_cast<size_t>(string_index_of[c]);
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
            const int64_t storage = chain_length<kDescending>(row + position + 1, &decoded);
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
        std::free(sink.values);
        std::free(sink.offsets);
        std::free(sink.nulls);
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

/* Whether every string column is decoded in one kernel call.
 *
 * With several string columns that is clearly faster: the rows are resolved
 * once and each row is walked once for all columns. With a single short
 * string column the per-column call measured a few percent faster (its
 * callbacks do less per row), so it is used for that case.
 *
 * OMNI_SUBOP_AURON_KERNEL=multi or =single forces one path; unset selects by
 * the number of string columns. */
bool one_pass_kernel(size_t string_columns)
{
    static const int forced = [] {
        const char *mode = std::getenv("OMNI_SUBOP_AURON_KERNEL");
        return mode == nullptr ? 0 : (std::strcmp(mode, "multi") == 0 ? 1 : -1);
    }();
    if (forced != 0) {
        return forced > 0;
    }
    return string_columns > 1;
}

/* The row layout, as `locate_run` needs it. */
struct LocateContext {
    /* Bytes occupied by the fixed-width columns in front of string column j,
     * counted from the end of string column j - 1 (or from the start of the
     * row for j = 0). */
    std::vector<uint32_t> fixed_skip;
};

/* Walks each row once, from its first column to its last, and reports every
 * string column of the row: fixed-width columns are stepped over, and a
 * string column's length tells where the next column starts. Nulls are
 * reported here as well, so no separate null check is needed. */
template <bool kDescending>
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
    for (int32_t k = 0; k < num_rows; ++k) {
        const uint8_t *row = reinterpret_cast<const uint8_t *>(rows[k]);
        OmniSubOpStringRef *cells =
                out + static_cast<size_t>(indices[k]) * static_cast<size_t>(num_columns);
        uint32_t position = 0;
        for (int32_t j = 0; j < num_columns; ++j) {
            position += fixed_skip[j];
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
                const int64_t storage = chain_length<kDescending>(row + position + 1, &decoded);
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
int32_t extract_one_pass(
        const char *const *rows,
        int32_t num_rows,
        const int32_t *column_specs,
        int32_t num_columns,
        bool is_descending,
        std::vector<ColumnSink> &sinks)
{
    LocateContext context;
    context.fixed_skip.resize(sinks.size(), 0);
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
    args.ctx = &context;
    args.locateRun = is_descending ? &locate_run<true> : &locate_run<false>;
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
                              rows, num_rows, column_specs, num_columns,
                              string_index_of, needs_table, table)
                    : build_location_table<false>(
                              rows, num_rows, column_specs, num_columns,
                              string_index_of, needs_table, table);
            if (status != OMNI_SUBOP_OK) {
                return status;
            }
        }
    }

    for (size_t s = 0; s < string_columns; ++s) {
        ColumnSink &sink = sinks[s];
        FixedPosition<false> fixed;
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
            accessor.ctx = &fixed;
            /* The context is only read through `position`, so one object
             * serves both instantiations. */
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

extern "C" int32_t omni_subop_auron_extract_strings(
        const char *const *rows,
        int32_t num_rows,
        const int32_t *column_specs,
        int32_t num_columns,
        int32_t descending,
        OmniSubOpAuronColumn *out)
{
    if (rows == nullptr || column_specs == nullptr || num_rows < 0 || num_columns < 0) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    const bool is_descending = descending != 0;

    /* String columns in column order; fixed-width ones are only stepped over. */
    std::vector<int32_t> string_index_of(static_cast<size_t>(num_columns), -1);
    std::vector<int32_t> specs;
    for (int32_t c = 0; c < num_columns; ++c) {
        if (column_specs[c] != OMNI_SUBOP_AURON_STRING32 &&
            column_specs[c] != OMNI_SUBOP_AURON_STRING64 &&
            column_specs[c] <= 0) {
            return OMNI_SUBOP_ERR_INVALID_ARG;
        }
        if (column_specs[c] <= 0) {
            string_index_of[static_cast<size_t>(c)] = static_cast<int32_t>(specs.size());
            specs.push_back(column_specs[c]);
        }
    }
    const size_t string_columns = specs.size();
    for (size_t s = 0; s < string_columns; ++s) {
        out[s] = OmniSubOpAuronColumn{};
        out[s].num_rows = num_rows;
    }
    if (num_rows == 0 || string_columns == 0) {
        return OMNI_SUBOP_OK;
    }

    /* Output buffers first, so nothing below can fail after the kernel ran
     * except the kernel itself. */
    std::vector<ColumnSink> sinks(string_columns);
    for (size_t s = 0; s < string_columns; ++s) {
        ColumnSink &sink = sinks[s];
        sink.num_rows = num_rows;
        sink.wide = specs[s] == OMNI_SUBOP_AURON_STRING64;
        const uint64_t width = sink.wide ? 8 : 4;
        sink.offsets = alloc_aligned((static_cast<uint64_t>(num_rows) + 1) * width);
        if (sink.offsets == nullptr) {
            release(sinks);
            return OMNI_SUBOP_ERR_SINK_UNSUPPORTED;
        }
    }

    const int32_t status = one_pass_kernel(string_columns)
            ? extract_one_pass(
                      rows, num_rows, column_specs, num_columns,
                      is_descending, sinks)
            : extract_per_column_kernel(
                      rows, num_rows, column_specs, num_columns,
                      string_index_of, is_descending, sinks);
    if (status != OMNI_SUBOP_OK) {
        release(sinks);
        return status;
    }
    for (size_t s = 0; s < string_columns; ++s) {
        const ColumnSink &sink = sinks[s];
        OmniSubOpAuronColumn &column = out[s];
        column.values = sink.values;
        column.values_len = sink.values_len;
        column.offsets = sink.offsets;
        column.nulls = sink.nulls;
        column.null_count = sink.null_count;
    }
    return OMNI_SUBOP_OK;
}

extern "C" void omni_subop_auron_free(void *ptr)
{
    std::free(ptr);
}