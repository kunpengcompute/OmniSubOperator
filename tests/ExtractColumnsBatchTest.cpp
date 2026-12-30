/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: tests of the multi-column string extraction micro-operator
 *
 * The engine adapter is a mock: every cell of the table is prepared as a
 * CONTIGUOUS or a BLOCKED ref (or marked null) and `locateRun` only copies
 * the cells of a row into the slot array.
 */

#include "kernel/extract_columns_batch.h"

#include <gtest/gtest.h>

#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace {

/* arrow-row block encoding of `value` (ascending): 8-byte mini blocks (at
 * most four), then 32-byte blocks, each followed by a token byte. */
std::string encodeBlocked(const std::string &value)
{
    std::string out;
    size_t offset = 0;
    for (int block = 0; block < 4 && offset < value.size(); ++block) {
        const size_t avail = std::min<size_t>(8, value.size() - offset);
        out.append(value, offset, avail);
        out.append(8 - avail, '\0');
        out.push_back(offset + avail == value.size() ? static_cast<char>(avail) : '\xff');
        offset += avail;
    }
    while (offset < value.size()) {
        const size_t avail = std::min<size_t>(32, value.size() - offset);
        out.append(value, offset, avail);
        out.append(32 - avail, '\0');
        out.push_back(offset + avail == value.size() ? static_cast<char>(avail) : '\xff');
        offset += avail;
    }
    return out;
}

enum CellKind { kNull, kEmpty, kContiguous, kBlocked };

struct Cell {
    CellKind kind = kNull;
    const char *data = nullptr; /* payload of the value */
    uint32_t size = 0;          /* decoded length */
    uint32_t storage = 0;       /* encoded length (BLOCKED only) */
};

struct Row {
    std::vector<Cell> cells;
};

/* The table owns the encoded bytes, so the cells can point into them. */
class MockTable {
public:
    explicit MockTable(int32_t columns) : columns_(columns) {}

    Row *addRow()
    {
        rows_.push_back(Row{});
        rows_.back().cells.resize(static_cast<size_t>(columns_));
        return &rows_.back();
    }

    void set(Row *row, int32_t column, CellKind kind, const std::string &value)
    {
        Cell &cell = row->cells[static_cast<size_t>(column)];
        cell.kind = kind;
        cell.size = static_cast<uint32_t>(value.size());
        cell.storage = 0;
        cell.data = nullptr;
        if (kind == kContiguous) {
            contiguous_.push_back(value);
            cell.data = contiguous_.back().data();
        } else if (kind == kBlocked) {
            blocked_.push_back(encodeBlocked(value));
            cell.data = blocked_.back().data();
            cell.storage = static_cast<uint32_t>(blocked_.back().size());
        }
    }

    std::vector<const char *> rowPointers() const
    {
        std::vector<const char *> pointers;
        for (const Row &row : rows_) {
            pointers.push_back(reinterpret_cast<const char *>(&row));
        }
        return pointers;
    }

    static const Row &row(const char *pointer)
    {
        return *reinterpret_cast<const Row *>(pointer);
    }

private:
    int32_t columns_;
    std::deque<Row> rows_;
    std::deque<std::string> contiguous_;
    std::deque<std::string> blocked_;
};

int32_t mockLocateRun(
        void * /*ctx */,
        const char *const *rows,
        const int32_t *indices,
        int32_t numRows,
        int32_t numColumns,
        OmniSubOpStringRef *out)
{
    for (int32_t k = 0; k < numRows; ++k) {
        const Row &row = MockTable::row(rows[k]);
        OmniSubOpStringRef *cells = out + static_cast<size_t>(indices[k]) * numColumns;
        for (int32_t column = 0; column < numColumns; ++column) {
            const Cell &cell = row.cells[static_cast<size_t>(column)];
            OmniSubOpStringRef ref{cell.data, cell.size, cell.storage, OMNI_SUBOP_STRING_INVALID, 0};
            if (cell.kind == kContiguous || cell.kind == kEmpty) {
                ref.kind = OMNI_SUBOP_STRING_CONTIGUOUS;
            } else if (cell.kind == kBlocked) {
                ref.kind = OMNI_SUBOP_STRING_BLOCKED;
            }
            cells[column] = ref;
        }
    }
    return 0;
}

/* Collects what the kernel emits for one column. */
struct ColumnSink {
    int32_t numRows = 0;
    std::vector<int32_t> offsets;
    std::vector<char> values;
    std::vector<uint8_t> nulls; /* 1 = null */
    int32_t cursor = 0;
    uint64_t written = 0;

    void init(int32_t rows)
    {
        numRows = rows;
        offsets.assign(static_cast<size_t>(rows) + 1, -1);
        values.clear();
        nulls.assign(static_cast<size_t>(rows), 0);
        cursor = 0;
        written = 0;
    }

    /* Value of a non-null row; "<null>" for null rows. */
    std::string value(int32_t row) const
    {
        if (nulls[static_cast<size_t>(row)]) {
            return "<null>";
        }
        const int32_t begin = offsets[static_cast<size_t>(row)];
        const int32_t end = offsets[static_cast<size_t>(row) + 1];
        return begin <= end ? std::string(values.data() + begin, static_cast<size_t>(end - begin)) : "<unset>";
    }
};

char *sinkReserve(void *ctx, uint64_t totalBytes)
{
    auto *sink = static_cast<ColumnSink *>(ctx);
    sink->values.assign(static_cast<size_t>(totalBytes), '\0');
    return sink->values.data();
}

void sinkEmitOutOfLineRun(
        void *ctx,
        int32_t firstIndex,
        const char * /*firstDst*/,
        const uint32_t *sizes,
        int32_t numRows)
{
    auto *sink = static_cast<ColumnSink *>(ctx);
    for (; sink->cursor <= firstIndex; ++sink->cursor) {
        sink->offsets[static_cast<size_t>(sink->cursor)] = static_cast<int32_t>(sink->written);
    }
    for (int32_t k = 0; k < numRows; ++k) {
        sink->written += sizes[k];
        sink->offsets[static_cast<size_t>(firstIndex + k + 1)] = static_cast<int32_t>(sink->written);
    }
    sink->cursor = firstIndex + numRows;
}

void sinkSetNullRun(void *ctx, int32_t firstIndex, int32_t numRows)
{
    auto *sink = static_cast<ColumnSink *>(ctx);
    for (int32_t k = 0; k < numRows; ++k) {
        sink->nulls[static_cast<size_t>(firstIndex + k)] = 1;
    }
}

OmniSubOpStringSink makeSink(ColumnSink &sink, bool withNulls = true)
{
    OmniSubOpStringSink callbacks{};
    callbacks.ctx = &sink;
    callbacks.fillNotNull = nullptr;
    callbacks.setNull = nullptr;
    callbacks.setNullRun = withNulls ? &sinkSetNullRun : nullptr;
    callbacks.reserve = &sinkReserve;
    callbacks.emitInline = nullptr;
    callbacks.emitOutOfLine = nullptr;
    callbacks.emitInlineRun = nullptr;
    callbacks.emitOutOfLineRun = &sinkEmitOutOfLineRun;
    return callbacks;
}

} // namespace

/* Two columns over null, empty, short and long values: every cell must come
 * out as it went in, and the per-column counters must describe the column. */
TEST(ExtractColumnsBatch, TwoColumnsRoundTrip)
{
    MockTable table(2);
    std::vector<std::vector<std::string>> expected;
    uint32_t expectedNulls[2] = {0, 0};
    uint64_t expectedBytes[2] = {0, 0};
    uint32_t expectedBlocked[2] = {0, 0};
    uint32_t expectedContiguous[2] = {0, 0};
    const std::string longValue(100, 'L');
    for (int i = 0; i < 300; ++i) {
        Row *row = table.addRow();
        std::vector<std::string> cells;
        std::string first;
        std::string second;
        CellKind firstKind = kNull;
        CellKind secondKind = kContiguous;
        switch (i % 7) {
            case 0:
                firstKind = kNull;
                second = "b" + std::to_string(i);
                secondKind = kContiguous;
                break;
            case 1:
                firstKind = kEmpty;
                second = longValue;
                secondKind = kBlocked;
                break;
            case 2:
                firstKind = kNull;
                secondKind = kNull;
                break;
            default:
                first = "x" + std::to_string(i % 40);
                firstKind = kBlocked;
                second = std::string(static_cast<size_t>(i % 50), 'c');
                secondKind = kContiguous;
                break;
        }
        table.set(row, 0, firstKind, first);
        table.set(row, 1, secondKind, second);
        for (int32_t column = 0; column < 2; ++column) {
            const CellKind kind = column == 0 ? firstKind : secondKind;
            const std::string &value = column == 0 ? first : second;
            if (kind == kNull) {
                ++expectedNulls[column];
            } else {
                expectedBytes[column] += value.size();
                kind == kBlocked ? ++expectedBlocked[column] : ++expectedContiguous[column];
            }
        }
        expected.push_back({firstKind == kNull ? "<null>" : first, secondKind == kNull ? "<null>" : second});
    }
    Row *last = table.addRow();
    table.set(last, 0, kNull, "");
    table.set(last, 1, kNull, "");
    expected.push_back({"<null>", "<null>"});
    ++expectedNulls[0];
    ++expectedNulls[1];

    const auto rows = table.rowPointers();
    const int32_t numRows = static_cast<int32_t>(rows.size());
    ColumnSink sink0;
    ColumnSink sink1;
    sink0.init(numRows);
    sink1.init(numRows);
    OmniSubOpStringSink sinks[2] = {makeSink(sink0), makeSink(sink1)};

    OmniSubOpExtractColumnsArgs args{};
    args.rows = rows.data();
    args.numRows = numRows;
    args.numColumns = 2;
    args.locateRun = &mockLocateRun;
    args.sinks = sinks;
    OmniSubOpExtractStringsResult results[2]{};
    ASSERT_EQ(omni_subop_extract_columns_batch(&args, results), OMNI_SUBOP_OK);

    ColumnSink *byColumn[2] = {&sink0, &sink1};
    for (int32_t row = 0; row < numRows; ++row) {
        for (int32_t column = 0; column < 2; ++column) {
            EXPECT_EQ(byColumn[column]->value(row), expected[static_cast<size_t>(row)][static_cast<size_t>(column)])
                    << "row " << row << ", column " << column;
        }
    }
    for (int32_t column = 0; column < 2; ++column) {
        EXPECT_EQ(results[column].numRows, numRows) << column;
        EXPECT_EQ(results[column].nullRows, expectedNulls[column]) << column;
        EXPECT_EQ(results[column].totalBytes, expectedBytes[column]) << column;
        EXPECT_EQ(results[column].blockedRows, expectedBlocked[column]) << column;
        EXPECT_EQ(results[column].contiguousRows, expectedContiguous[column]) << column;
    }
}

/* `rowNumbers` selects the rows; a negative entry is a null output row. */
TEST(ExtractColumnsBatch, RowNumbersGather)
{
    MockTable table(1);
    table.set(table.addRow(), 0, kBlocked, "first");
    table.set(table.addRow(), 0, kContiguous, "second");
    table.set(table.addRow(), 0, kNull, "");

    const auto rows = table.rowPointers();
    const int32_t rowNumbers[5] = {1, -1, 0, 2, 1};
    ColumnSink sink;
    sink.init(5);
    OmniSubOpStringSink sinks[1] = {makeSink(sink)};

    OmniSubOpExtractColumnsArgs args{};
    args.rows = rows.data();
    args.rowNumbers = rowNumbers;
    args.numRows = 5;
    args.numColumns = 1;
    args.locateRun = &mockLocateRun;
    args.sinks = sinks;
    OmniSubOpExtractStringsResult results[1]{};
    ASSERT_EQ(omni_subop_extract_columns_batch(&args, results), OMNI_SUBOP_OK);

    EXPECT_EQ(sink.value(0), "second");
    EXPECT_EQ(sink.value(1), "<null>");
    EXPECT_EQ(sink.value(2), "first");
    EXPECT_EQ(sink.value(3), "<null>"); /* the gathered row is null */
    EXPECT_EQ(sink.value(4), "second");
    EXPECT_EQ(results[0].nullRows, 2u);
    EXPECT_EQ(results[0].totalBytes, 17u); /* second (6) + first (5) + second (6) */
}

/* Bad arguments, accessor errors and sinks that cannot represent the rows
 * are reported with the codes of the single-column kernel. */
TEST(ExtractColumnsBatch, ErrorPaths)
{
    MockTable table(2);
    Row *row = table.addRow();
    table.set(row, 0, kBlocked, "abc");
    table.set(row, 1, kNull, "");
    const auto rows = table.rowPointers();

    ColumnSink sink0;
    ColumnSink sink1;
    sink0.init(1);
    sink1.init(1);
    OmniSubOpStringSink sinks[2] = {makeSink(sink0), makeSink(sink1)};

    OmniSubOpExtractColumnsArgs args{};
    args.rows = rows.data();
    args.numRows = 1;
    args.numColumns = 2;
    args.locateRun = &mockLocateRun;
    args.sinks = sinks;

    EXPECT_EQ(omni_subop_extract_columns_batch(nullptr, nullptr), OMNI_SUBOP_ERR_INVALID_ARG);
    args.numColumns = 0;
    EXPECT_EQ(omni_subop_extract_columns_batch(&args, nullptr), OMNI_SUBOP_ERR_INVALID_ARG);
    args.numColumns = 2;
    args.sinks = nullptr;
    EXPECT_EQ(omni_subop_extract_columns_batch(&args, nullptr), OMNI_SUBOP_ERR_INVALID_ARG);
    args.sinks = sinks;
    args.locateRun = nullptr;
    EXPECT_EQ(omni_subop_extract_columns_batch(&args, nullptr), OMNI_SUBOP_ERR_INVALID_ARG);
    args.locateRun = &mockLocateRun;

    args.locateRun = [](void *, const char *const *, const int32_t *, int32_t, int32_t, OmniSubOpStringRef *) {
        return -1;
    };
    EXPECT_EQ(omni_subop_extract_columns_batch(&args, nullptr), OMNI_SUBOP_ERR_ACCESSOR);
    args.locateRun = &mockLocateRun;

    /* Column 0 has bytes but its sink cannot reserve. */
    sinks[0].reserve = nullptr;
    EXPECT_EQ(omni_subop_extract_columns_batch(&args, nullptr), OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
    sinks[0].reserve = &sinkReserve;

    /* Column 1 is null but its sink cannot mark nulls. */
    sinks[1] = makeSink(sink1, false /*withNulls*/);
    EXPECT_EQ(omni_subop_extract_columns_batch(&args, nullptr), OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
    sinks[1] = makeSink(sink1);

    /* A ref the entry does not support. */
    args.locateRun = [](void *, const char *const *, const int32_t *indices, int32_t, int32_t, OmniSubOpStringRef *out) {
        out[static_cast<size_t>(indices[0])].kind = OMNI_SUBOP_STRING_INLINE;
        return 0;
    };
    EXPECT_EQ(omni_subop_extract_columns_batch(&args, nullptr), OMNI_SUBOP_ERR_ACCESSOR);
}

/* The slot array lives on the stack for small batches and on the heap for
 * large ones; both must produce the same output. */
TEST(ExtractColumnsBatch, StackAndHeapSlots)
{
    for (const int32_t numRows : {8, 600}) {
        MockTable table(1);
        for (int32_t i = 0; i < numRows; ++i) {
            table.set(table.addRow(), 0, kBlocked, "v" + std::to_string(i));
        }
        const auto rows = table.rowPointers();
        ColumnSink sink;
        sink.init(numRows);
        OmniSubOpStringSink sinks[1] = {makeSink(sink)};
        OmniSubOpExtractColumnsArgs args{};
        args.rows = rows.data();
        args.numRows = numRows;
        args.numColumns = 1;
        args.locateRun = &mockLocateRun;
        args.sinks = sinks;
        ASSERT_EQ(omni_subop_extract_columns_batch(&args, nullptr), OMNI_SUBOP_OK) << numRows;
        for (int32_t i = 0; i < numRows; ++i) {
            ASSERT_EQ(sink.value(i), "v" + std::to_string(i)) << numRows << ", row " << i;
        }
    }
}

/* The multi-column entry reuses the string types of the single-column entry,
 * so its ABI version is the library ABI version. */
TEST(ExtractColumnsBatch, AbiVersionMatchesLibrary)
{
    EXPECT_EQ(OMNI_SUBOP_COLUMNS_ABI_VERSION, OMNI_SUBOP_ABI_VERSION);
}
