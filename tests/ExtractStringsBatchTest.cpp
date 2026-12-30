/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: string extraction micro-operator tests
 *
 * GoogleTest cases for the OmniSubOperator strings-batch core: argument
 * validation, null handling, run (batch) accessor/sink callbacks, offsets
 * sink ordering, fixed-width copies and the error paths.
 *
 * Linked against GTest::gtest_main (see tests/CMakeLists.txt); no main() and
 * no custom check macros, so a failing case is reported per TEST.
 */

#include "kernel/extract_strings_batch.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int32_t kFieldOffset = 8;
constexpr int32_t kNullByte = 0;
constexpr uint8_t kNullMask = 0x01;
constexpr uint32_t kInlineStorage = 16;
constexpr uint8_t kNullFlag = 0x01;

/* Mock row:
 *   [0]       null flags
 *   [1..7]    padding
 *   [8..11]   string size
 *   [12..15]  string kind (OmniSubOpStringKind)
 *   [16..31]  inline payload (for INLINE)
 *   [32..39]  data pointer (for CONTIGUOUS / MULTI_PIECE token / BLOCKED payload)
 *   [40..43]  storageSize (BLOCKED: encoded block-chain length)
 *
 * kind == OMNI_SUBOP_STRING_INVALID means "null as reported by the accessor":
 * the row flag byte stays clear, so the accessor-null path can be told apart
 * from the legacy nullByte/nullMask path.
 */
struct alignas(16) MockRow {
    uint8_t nullFlags;
    uint8_t padding[7];
    uint32_t size;
    OmniSubOpStringKind kind;
    uint8_t inlinePayload[16];
    const char *data;
    uint32_t storageSize;
};

struct MockMultiToken {
    const char *lo;
    uint32_t loSize;
    const char *hi;
    uint32_t hiSize;
};

int32_t gGetCalls = 0;
int32_t gGetRunCalls = 0;
int32_t gGetRunRows = 0;
int32_t gIsNullCalls = 0;
int32_t gIsNullRunCalls = 0;
int32_t gIsNullRunRows = 0;

OmniSubOpStringKind MockGet(
        void */*ctx */,
        const char *row,
        int32_t offset,
        OmniSubOpStringRef *out)
{
    ++gGetCalls;
    const auto *mock = reinterpret_cast<const MockRow *>(row + offset - kFieldOffset);
    out->size = mock->size;
    out->kind = mock->kind;
    out->storageSize = 0;
    out->reserved = 0;
    switch (mock->kind) {
        case OMNI_SUBOP_STRING_INLINE:
            /* Like velox: the inline payload starts at the row field itself. */
            out->data = reinterpret_cast<const char *>(mock) + kFieldOffset;
            out->storageSize = kInlineStorage;
            return OMNI_SUBOP_STRING_INLINE;
        case OMNI_SUBOP_STRING_CONTIGUOUS:
            out->data = mock->data;
            return OMNI_SUBOP_STRING_CONTIGUOUS;
        case OMNI_SUBOP_STRING_MULTI_PIECE:
            out->data = mock->data;
            return OMNI_SUBOP_STRING_MULTI_PIECE;
        case OMNI_SUBOP_STRING_BLOCKED:
            out->data = mock->data;
            out->storageSize = mock->storageSize;
            return OMNI_SUBOP_STRING_BLOCKED;
        default:
            return OMNI_SUBOP_STRING_INVALID;
    }
}

OmniSubOpStringKind MockGetRun(
        void *ctx,
        const char *const *rows,
        const int32_t *indices,
        int32_t numRows,
        int32_t offset,
        OmniSubOpStringRef *out)
{
    ++gGetRunCalls;
    gGetRunRows += numRows;
    for (int32_t i = 0; i < numRows; ++i) {
        const OmniSubOpStringKind kind = MockGet(ctx, rows[i], offset, &out[indices[i]]);
        if (kind < 0) {
            return kind;
        }
    }
    return OMNI_SUBOP_STRING_INLINE;
}

int32_t MockReadMulti(
        void */*ctx */,
        const OmniSubOpStringRef *ref,
        char *dst)
{
    const auto *token = reinterpret_cast<const MockMultiToken *>(ref->data);
    std::memcpy(dst, token->lo, token->loSize);
    std::memcpy(dst + token->loSize, token->hi, token->hiSize);
    return (token->loSize + token->hiSize) == ref->size ? 0 : -1;
}

/* Accessor-side null detection: a row with kind == INVALID is null, while the
 * row flag byte stays clear, so the isNull/isNullRun path is observable. */
int32_t MockIsNull(void */*ctx */, const char *row, int32_t offset)
{
    ++gIsNullCalls;
    const auto *mock = reinterpret_cast<const MockRow *>(row + offset - kFieldOffset);
    return mock->kind == OMNI_SUBOP_STRING_INVALID ? 1 : 0;
}

int32_t MockIsNullRun(
        void */*ctx */,
        const char *const *rows,
        const int32_t */*indices */,
        int32_t numRows,
        int32_t offset,
        uint8_t *nullsOut)
{
    ++gIsNullRunCalls;
    gIsNullRunRows += numRows;
    for (int32_t k = 0; k < numRows; ++k) {
        const auto *mock =
                reinterpret_cast<const MockRow *>(rows[k] + offset - kFieldOffset);
        nullsOut[k] = mock->kind == OMNI_SUBOP_STRING_INVALID ? 1 : 0;
    }
    return 0;
}

/*
 * Encodes `value` exactly like arrow-rs arrow-row variable-length encoding,
 * minus the leading value sentinel (the engine adapter consumes that):
 * blocks of 8 bytes for values up to 32 bytes, otherwise four full mini blocks
 * followed by 32-byte blocks. Every block is `blockSize` data bytes (padded
 * with zeros) plus one token: 0xFF means "more blocks follow", any other value
 * is the number of valid bytes in that block. Descending sort options store the
 * payload bit-inverted.
 */
std::vector<char> EncodeBlockedPayload(const std::string &value, bool descending)
{
    const size_t len = value.size();
    std::vector<char> out;
    const auto appendBlock =
        [&out](const char *data, size_t avail, size_t blockSize, uint8_t token) {
            out.insert(out.end(), data, data + avail);
            out.insert(out.end(), blockSize - avail, '\0');
            out.push_back(static_cast<char>(token));
        };

    if (len <= 32) {
        for (size_t off = 0; off < len; off += 8) {
            const size_t avail = std::min<size_t>(8, len - off);
            const bool last = (off + avail >= len);
            appendBlock(
                    value.data() + off,
                    avail,
                    8,
                    last ? static_cast<uint8_t>(avail) : 0xFF);
        }
    } else {
        for (size_t block = 0; block < 4; ++block) {
            appendBlock(value.data() + block * 8, 8, 8, 0xFF);
        }
        for (size_t off = 32; off < len; off += 32) {
            const size_t avail = std::min<size_t>(32, len - off);
            const bool last = (off + avail >= len);
            appendBlock(
                    value.data() + off,
                    avail,
                    32,
                    last ? static_cast<uint8_t>(avail) : 0xFF);
        }
    }

    if (descending) {
        for (char &c : out) {
            c = static_cast<char>(static_cast<uint8_t>(~static_cast<uint8_t>(c)));
        }
    }
    return out;
}

/* arrow-rs `arrow_row::variable::padded_length`: encoded size of one
 * variable-length value **including** its leading sentinel byte. Asserting the
 * encoder against this independent formula keeps the test from sharing a
 * misunderstanding with the kernel decoder. */
size_t ArrowPaddedLength(size_t len)
{
    if (len == 0) {
        return 1;
    }
    if (len <= 32) {
        return 1 + ((len + 7) / 8) * (8 + 1);
    }
    return 4 + ((len + 31) / 32) * (32 + 1);
}

/* velox-like sink: 16-byte slots + nulls bitmap + one reserved buffer. */
struct VeloxLikeSink {
    std::vector<std::array<uint8_t, 16>> slots;
    std::vector<uint8_t> nulls;
    std::vector<int32_t> outOfLineOffsets;
    std::vector<uint32_t> outOfLineSizes;
    std::vector<char> buffer;
    size_t cursor = 0;
    int reserveCalls = 0;
    int fillCalls = 0;
    int setNullCalls = 0;
    int inlineCalls = 0;
    int outOfLineCalls = 0;
    int setNullRunCalls = 0;
    int setNullRunRows = 0;
    int inlineRunCalls = 0;
    int inlineRunRows = 0;
    int outOfLineRunCalls = 0;
    int outOfLineRunRows = 0;

    void Init(int32_t maxRows)
{
        slots.assign(static_cast<size_t>(maxRows), {});
        nulls.assign(static_cast<size_t>(maxRows), 0);
        outOfLineOffsets.assign(static_cast<size_t>(maxRows), -1);
        outOfLineSizes.assign(static_cast<size_t>(maxRows), 0);
        buffer.clear();
        cursor = 0;
    }
};

void VeloxFillNotNull(void *ctx, int32_t begin, int32_t end)
{
    auto *s = static_cast<VeloxLikeSink *>(ctx);
    ++s->fillCalls;
    for (int32_t i = begin; i < end; ++i) {
        s->nulls[static_cast<size_t>(i)] = 0;
    }
}

void VeloxSetNull(void *ctx, int32_t index)
{
    auto *s = static_cast<VeloxLikeSink *>(ctx);
    ++s->setNullCalls;
    s->nulls[static_cast<size_t>(index)] = 1;
}

char *VeloxReserve(void *ctx, uint64_t totalBytes)
{
    auto *s = static_cast<VeloxLikeSink *>(ctx);
    ++s->reserveCalls;
    s->buffer.assign(static_cast<size_t>(totalBytes), 0);
    s->cursor = 0;
    return s->buffer.data();
}

void VeloxEmitInline(
        void *ctx,
        int32_t index,
        const void *payload,
        uint32_t storageSize)
{
    auto *s = static_cast<VeloxLikeSink *>(ctx);
    ++s->inlineCalls;
    EXPECT_EQ(storageSize, kInlineStorage);
    std::memcpy(
            s->slots[static_cast<size_t>(index)].data(), payload, storageSize);
}

void VeloxSetNullRun(void *ctx, int32_t firstIndex, int32_t numRows)
{
    auto *s = static_cast<VeloxLikeSink *>(ctx);
    ++s->setNullRunCalls;
    s->setNullRunRows += numRows;
    for (int32_t k = 0; k < numRows; ++k) {
        s->nulls[static_cast<size_t>(firstIndex + k)] = 1;
    }
}

void VeloxEmitInlineRun(
        void *ctx,
        int32_t firstIndex,
        const char *const *rowFields,
        uint32_t storageSize,
        int32_t numRows)
{
    auto *s = static_cast<VeloxLikeSink *>(ctx);
    ++s->inlineRunCalls;
    s->inlineRunRows += numRows;
    EXPECT_EQ(storageSize, kInlineStorage);
    for (int32_t k = 0; k < numRows; ++k) {
        std::memcpy(
                s->slots[static_cast<size_t>(firstIndex + k)].data(),
                rowFields[k],
                storageSize);
    }
}

void VeloxEmitOutOfLineRun(
        void *ctx,
        int32_t firstIndex,
        const char *firstDst,
        const uint32_t *sizes,
        int32_t numRows)
{
    auto *s = static_cast<VeloxLikeSink *>(ctx);
    ++s->outOfLineRunCalls;
    s->outOfLineRunRows += numRows;
    const char *p = firstDst;
    for (int32_t k = 0; k < numRows; ++k) {
        const uint32_t size = sizes[k];
        const uint32_t toCopy = size < 16 ? size : 16;
        std::memcpy(
                s->slots[static_cast<size_t>(firstIndex + k)].data(), p, toCopy);
        s->outOfLineOffsets[static_cast<size_t>(firstIndex + k)] =
                static_cast<int32_t>(p - s->buffer.data());
        s->outOfLineSizes[static_cast<size_t>(firstIndex + k)] = size;
        s->cursor += size;
        p += size;
    }
}

void VeloxEmitOutOfLine(
        void *ctx,
        int32_t index,
        const char *dst,
        uint32_t size)
{
    auto *s = static_cast<VeloxLikeSink *>(ctx);
    ++s->outOfLineCalls;
    const uint32_t toCopy = size < 16 ? size : 16;
    std::memcpy(s->slots[static_cast<size_t>(index)].data(), dst, toCopy);
    s->outOfLineOffsets[static_cast<size_t>(index)] =
            static_cast<int32_t>(dst - s->buffer.data());
    s->outOfLineSizes[static_cast<size_t>(index)] = size;
    s->cursor += size;
}

/* Sink used by the reserve-bound check: the reserved buffer is followed by a
 * canary tail that must stay untouched. */
constexpr size_t kCanaryBytes = 64;
constexpr char kCanaryFill = static_cast<char>(0xA5);

struct CanarySink {
    std::vector<char> buffer;
    std::vector<int32_t> offsets;
    std::vector<uint32_t> sizes;

    void Init(int32_t maxRows)
{
        offsets.assign(static_cast<size_t>(maxRows), -1);
        sizes.assign(static_cast<size_t>(maxRows), 0);
        buffer.clear();
    }
};

char *CanaryReserve(void *ctx, uint64_t totalBytes)
{
    auto *s = static_cast<CanarySink *>(ctx);
    s->buffer.assign(
            static_cast<size_t>(totalBytes) + kCanaryBytes, kCanaryFill);
    return s->buffer.data();
}

void CanarySetNull(void */*ctx */, int32_t /*index */)
{
}

void CanaryEmitOutOfLine(
        void *ctx,
        int32_t index,
        const char *dst,
        uint32_t size)
{
    auto *s = static_cast<CanarySink *>(ctx);
    s->offsets[static_cast<size_t>(index)] =
            static_cast<int32_t>(dst - s->buffer.data());
    s->sizes[static_cast<size_t>(index)] = size;
}

/* OmniOperator-like sink: offsets chain + container buffer + nulls. */
struct OffsetsSink {
    std::vector<int32_t> offsets;
    std::vector<char> buffer;
    std::vector<uint8_t> nulls;
    int32_t resultOffset = 0;
    int32_t offsetBase = 0;
    int reserveCalls = 0;
    int setNullCalls = 0;

    void Init(int32_t maxRows, int32_t resultOffsetIn, int32_t offsetBaseIn)
{
        offsets.assign(static_cast<size_t>(maxRows) + 1, 0);
        nulls.assign(static_cast<size_t>(maxRows), 0);
        resultOffset = resultOffsetIn;
        offsetBase = offsetBaseIn;
    }
};

void OffsetsSetNull(void *ctx, int32_t index)
{
    auto *s = static_cast<OffsetsSink *>(ctx);
    ++s->setNullCalls;
    s->nulls[static_cast<size_t>(index)] = 1;
    s->offsets[static_cast<size_t>(index) + 1] =
            s->offsets[static_cast<size_t>(index)];
}

char *OffsetsReserve(void *ctx, uint64_t totalBytes)
{
    auto *s = static_cast<OffsetsSink *>(ctx);
    ++s->reserveCalls;
    s->buffer.assign(
            static_cast<size_t>(s->offsetBase) + static_cast<size_t>(totalBytes), 0);
    return s->buffer.data() + s->offsetBase;
}

void OffsetsEmitOutOfLine(
        void *ctx,
        int32_t index,
        const char */*dst */,
        uint32_t size)
{
    auto *s = static_cast<OffsetsSink *>(ctx);
    s->offsets[static_cast<size_t>(index) + 1] =
            s->offsets[static_cast<size_t>(index)] + static_cast<int32_t>(size);
}

OmniSubOpExtractStringsArgs MakeArgs(
        const char *const *rows,
        const int32_t *rowNumbers,
        int32_t numRows,
        int32_t resultOffset,
        bool hasNulls,
        void *sinkCtx)
{
    OmniSubOpExtractStringsArgs args{};
    args.rows = rows;
    args.rowNumbers = rowNumbers;
    args.numRows = numRows;
    args.offset = kFieldOffset;
    args.nullByte = kNullByte;
    args.nullMask = kNullMask;
    args.hasNulls = hasNulls ? 1 : 0;
    args.resultOffset = resultOffset;
    args.accessor.ctx = nullptr;
    args.accessor.get = &MockGet;
    args.accessor.readMultiPiece = &MockReadMulti;
    args.sink.ctx = sinkCtx;
    args.sink.fillNotNull = nullptr;
    args.sink.setNull = nullptr;
    args.sink.reserve = nullptr;
    args.sink.emitInline = nullptr;
    args.sink.emitOutOfLine = nullptr;
    return args;
}

/* Builds mock rows and keeps their backing memory stable. */
class MockTable {
public:
    explicit MockTable(size_t capacity)
{
        storage_.reserve(capacity);
        rowPtrs_.reserve(capacity);
    }

    int32_t AddInline(const std::string &value, bool isNull = false)
{
        MockRow &row = NewRow(OMNI_SUBOP_STRING_INLINE, isNull);
        row.size = static_cast<uint32_t>(value.size());
        for (size_t i = 0; i < kInlineStorage; ++i) {
            row.inlinePayload[i] = static_cast<uint8_t>(i + value.size());
        }
        if (!value.empty()) {
            std::memcpy(row.inlinePayload, value.data(), value.size());
        }
        return IndexOf(row);
    }

    int32_t AddContiguous(const std::string &value, bool isNull = false)
{
        MockRow &row = NewRow(OMNI_SUBOP_STRING_CONTIGUOUS, isNull);
        row.size = static_cast<uint32_t>(value.size());
        strings_.push_back(value);
        row.data = strings_.back().data();
        return IndexOf(row);
    }

    int32_t AddMulti(
            const std::string &lo,
            const std::string &hi,
            bool isNull = false)
{
        MockRow &row = NewRow(OMNI_SUBOP_STRING_MULTI_PIECE, isNull);
        row.size = static_cast<uint32_t>(lo.size() + hi.size());
        pieces_.push_back({lo, hi});
        const auto &piece = pieces_.back();
        tokens_.push_back(MockMultiToken{
            piece.first.data(),
            static_cast<uint32_t>(piece.first.size()),
            piece.second.data(),
            static_cast<uint32_t>(piece.second.size())});
        row.data = reinterpret_cast<const char *>(&tokens_.back());
        return IndexOf(row);
    }

    int32_t AddNullPtr()
{
        rowPtrs_.push_back(nullptr);
        return static_cast<int32_t>(rowPtrs_.size()) - 1;
    }

    /* BLOCKED row with an explicit payload / decoded size / encoded size, so
     * malformed block chains can be exercised. */
    int32_t AddBlockedPayload(
            std::vector<char> payload,
            uint32_t decodedSize,
            uint32_t storageSize)
{
        MockRow &row = NewRow(OMNI_SUBOP_STRING_BLOCKED, false);
        row.size = decodedSize;
        blockedPayloads_.push_back(std::move(payload));
        row.data = blockedPayloads_.back().data();
        row.storageSize = storageSize;
        return IndexOf(row);
    }

    int32_t AddBlocked(const std::string &value, bool descending)
{
        const std::vector<char> payload = EncodeBlockedPayload(value, descending);
        return AddBlockedPayload(
                payload,
                static_cast<uint32_t>(value.size()),
                static_cast<uint32_t>(payload.size()));
    }

    /* Null only as far as the accessor is concerned (row flag byte clear). */
    int32_t AddNullViaAccessor()
{
        return IndexOf(NewRow(OMNI_SUBOP_STRING_INVALID, false));
    }

    const char *const *Rows() const
{
        return rowPtrs_.data();
    }

    int32_t Size() const
{
        return static_cast<int32_t>(rowPtrs_.size());
    }

    const MockRow &RowAt(int32_t index) const
{
        return storage_[static_cast<size_t>(index)];
    }

private:
    MockRow &NewRow(OmniSubOpStringKind kind, bool isNull)
{
        storage_.push_back(MockRow{});
        MockRow &row = storage_.back();
        std::memset(&row, 0, sizeof(row));
        row.nullFlags = isNull ? kNullFlag : 0;
        row.kind = kind;
        rowPtrs_.push_back(reinterpret_cast<char *>(&row));
        return row;
    }

    int32_t IndexOf(const MockRow &row) const
{
        return static_cast<int32_t>(&row - storage_.data());
    }

    std::vector<MockRow> storage_;
    std::vector<char *> rowPtrs_;
    /* Deques keep element addresses stable across push_back, which the row
     * data pointers rely on. */
    std::deque<std::string> strings_;
    std::deque<std::pair<std::string, std::string>> pieces_;
    std::deque<MockMultiToken> tokens_;
    std::deque<std::vector<char>> blockedPayloads_;
};

/* ------------------------------------------------------------------ */

TEST(ExtractStringsBatch, BasicMix)
{
    MockTable table(8);
    table.AddInline("hello");
    table.AddContiguous("world!");
    table.AddMulti("foo", "bar");
    table.AddContiguous("");

    VeloxLikeSink sink;
    sink.Init(4);
    auto args = MakeArgs(table.Rows(), nullptr, 4, 0, false, &sink);
    args.sink.fillNotNull = &VeloxFillNotNull;
    args.sink.setNull = &VeloxSetNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitInline = &VeloxEmitInline;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;

    OmniSubOpExtractStringsResult result{};
    EXPECT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);

    EXPECT_EQ(result.numRows, 4);
    EXPECT_EQ(result.inlineRows, 1);
    EXPECT_EQ(result.contiguousRows, 2);
    EXPECT_EQ(result.multiPieceRows, 1);
    EXPECT_EQ(result.nullRows, 0);
    EXPECT_EQ(result.totalBytes, 12);

    EXPECT_EQ(sink.fillCalls, 1);
    EXPECT_EQ(sink.inlineCalls, 1);
    EXPECT_EQ(sink.outOfLineCalls, 3);
    EXPECT_EQ(sink.reserveCalls, 1);
    EXPECT_EQ(sink.setNullCalls, 0);
    EXPECT_EQ(sink.cursor, 12);

    /* Inline slot must equal the 16-byte row field payload. */
    const auto &row0 = table.RowAt(0);
    EXPECT_EQ(
        std::memcmp(
            sink.slots[0].data(),
            reinterpret_cast<const char *>(&row0) + kFieldOffset,
            kInlineStorage),
        0);
    EXPECT_EQ(std::memcmp(sink.slots[1].data(), "world!", 6), 0);
    EXPECT_EQ(std::memcmp(sink.slots[2].data(), "foobar", 6), 0);
    EXPECT_EQ(sink.outOfLineSizes[3], 0);

    const std::string packed(sink.buffer.data(), sink.buffer.size());
    EXPECT_EQ(packed, std::string("world!foobar"));
}

TEST(ExtractStringsBatch, WithNulls)
{
    MockTable table(8);
    table.AddContiguous("a");
    table.AddContiguous("ignored", true /* null flag */);
    table.AddNullPtr();
    table.AddInline("xyz");

    VeloxLikeSink sink;
    sink.Init(4);
    auto args = MakeArgs(table.Rows(), nullptr, 4, 0, true, &sink);
    args.sink.fillNotNull = &VeloxFillNotNull;
    args.sink.setNull = &VeloxSetNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitInline = &VeloxEmitInline;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;

    OmniSubOpExtractStringsResult result{};
    EXPECT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.nullRows, 2);
    EXPECT_EQ(result.totalBytes, 1);
    EXPECT_EQ(sink.nulls[0], 0);
    EXPECT_EQ(sink.nulls[1], 1);
    EXPECT_EQ(sink.nulls[2], 1);
    EXPECT_EQ(sink.nulls[3], 0);
    EXPECT_EQ(sink.setNullCalls, 2);
    EXPECT_EQ(std::memcmp(sink.slots[0].data(), "a", 1), 0);
}

TEST(ExtractStringsBatch, NullFlagIgnoredWithoutHasNulls)
{
    MockTable table(4);
    table.AddContiguous("kept", true /* null flag */);

    VeloxLikeSink sink;
    sink.Init(1);
    auto args = MakeArgs(table.Rows(), nullptr, 1, 0, false, &sink);
    args.sink.reserve = &VeloxReserve;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;

    OmniSubOpExtractStringsResult result{};
    EXPECT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.nullRows, 0);
    EXPECT_EQ(result.contiguousRows, 1);
    EXPECT_EQ(std::memcmp(sink.slots[0].data(), "kept", 4), 0);
}

TEST(ExtractStringsBatch, RowNumbers)
{
    MockTable table(4);
    table.AddContiguous("a");
    table.AddContiguous("b");
    table.AddContiguous("c");

    const int32_t rowNumbers[] = {2, -1, 0, 2};
    VeloxLikeSink sink;
    sink.Init(4);
    auto args = MakeArgs(table.Rows(), rowNumbers, 4, 0, false, &sink);
    args.sink.fillNotNull = &VeloxFillNotNull;
    args.sink.setNull = &VeloxSetNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;

    OmniSubOpExtractStringsResult result{};
    EXPECT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.nullRows, 1);
    EXPECT_EQ(sink.nulls[1], 1);
    EXPECT_EQ(std::memcmp(sink.slots[0].data(), "c", 1), 0);
    EXPECT_EQ(std::memcmp(sink.slots[2].data(), "a", 1), 0);
    EXPECT_EQ(std::memcmp(sink.slots[3].data(), "c", 1), 0);
    const std::string packed(sink.buffer.data(), sink.buffer.size());
    EXPECT_EQ(packed, std::string("cac"));
}

TEST(ExtractStringsBatch, ResultOffset)
{
    MockTable table(4);
    table.AddContiguous("xx");
    table.AddContiguous("yyy");

    VeloxLikeSink sink;
    sink.Init(4);
    sink.nulls[0] = 1;
    sink.nulls[1] = 1;
    sink.slots[0][0] = 0xAB;

    auto args = MakeArgs(table.Rows(), nullptr, 2, 2, false, &sink);
    args.sink.fillNotNull = &VeloxFillNotNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;

    OmniSubOpExtractStringsResult result{};
    EXPECT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.totalBytes, 5);
    /* Slots before resultOffset are untouched. */
    EXPECT_EQ(sink.nulls[0], 1);
    EXPECT_EQ(sink.nulls[1], 1);
    EXPECT_EQ(sink.slots[0][0], 0xAB);
    EXPECT_EQ(sink.nulls[2], 0);
    EXPECT_EQ(sink.nulls[3], 0);
    EXPECT_EQ(std::memcmp(sink.slots[2].data(), "xx", 2), 0);
    EXPECT_EQ(std::memcmp(sink.slots[3].data(), "yyy", 3), 0);
}

TEST(ExtractStringsBatch, ZeroRows)
{
    VeloxLikeSink sink;
    sink.Init(1);
    auto args = MakeArgs(nullptr, nullptr, 0, 0, false, &sink);
    args.rows = nullptr;
    OmniSubOpExtractStringsResult result{};
    EXPECT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.numRows, 0);
    EXPECT_EQ(sink.fillCalls, 0);
    EXPECT_EQ(sink.reserveCalls, 0);
}

TEST(ExtractStringsBatch, AllNull)
{
    MockTable table(4);
    table.AddContiguous("n1", true);
    table.AddNullPtr();

    OffsetsSink sink;
    sink.Init(2, 0, 0);
    auto args = MakeArgs(table.Rows(), nullptr, 2, 0, true, &sink);
    args.sink.setNull = &OffsetsSetNull;

    OmniSubOpExtractStringsResult result{};
    EXPECT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.totalBytes, 0);
    EXPECT_EQ(sink.reserveCalls, 0);
    EXPECT_EQ(sink.setNullCalls, 2);
    EXPECT_EQ(sink.offsets[0], 0);
    EXPECT_EQ(sink.offsets[1], 0);
    EXPECT_EQ(sink.offsets[2], 0);
}

TEST(ExtractStringsBatch, LargeBatchHeapMeta)
{
    constexpr int32_t kNumRows = 600;
    MockTable table(kNumRows);
    std::vector<int32_t> expected;
    for (int32_t i = 0; i < kNumRows; ++i) {
        if (i % 3 == 0) {
            table.AddInline(std::string(1, 'a' + (i % 26)));
        } else if (i % 3 == 1) {
            table.AddContiguous(std::string(static_cast<size_t>(i % 40) + 1, 'x'));
        } else {
            table.AddMulti("lo", std::string(static_cast<size_t>(i % 5), 'm'));
        }
    }

    VeloxLikeSink sink;
    sink.Init(kNumRows);
    auto args = MakeArgs(table.Rows(), nullptr, kNumRows, 0, false, &sink);
    args.sink.fillNotNull = &VeloxFillNotNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitInline = &VeloxEmitInline;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;

    OmniSubOpExtractStringsResult result{};
    EXPECT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.numRows, kNumRows);
    EXPECT_EQ(result.inlineRows, 200);
    EXPECT_EQ(sink.inlineCalls, 200);
    EXPECT_EQ(sink.outOfLineCalls, 400);
    EXPECT_EQ(sink.cursor, result.totalBytes);
}

TEST(ExtractStringsBatch, OffsetsSinkOrdering)
{
    MockTable table(8);
    table.AddContiguous("aa");           /* row 0 */
    table.AddContiguous("bbb", true);    /* row 1: null flag */
    table.AddContiguous("c");            /* row 2 */
    table.AddNullPtr();                  /* row 3: nullptr */
    table.AddMulti("ll", "oo");          /* row 4 */

    OffsetsSink sink;
    sink.Init(8, 3, 100);
    /* Simulate previously written container content: offsets[3] == 100. */
    sink.offsets[3] = 100;

    auto args = MakeArgs(table.Rows(), nullptr, 5, 3, true, &sink);
    args.sink.setNull = &OffsetsSetNull;
    args.sink.reserve = &OffsetsReserve;
    args.sink.emitOutOfLine = &OffsetsEmitOutOfLine;

    OmniSubOpExtractStringsResult result{};
    EXPECT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.totalBytes, 7);
    EXPECT_EQ(sink.reserveCalls, 1);
    EXPECT_EQ(sink.setNullCalls, 2);

    EXPECT_EQ(sink.offsets[3], 100);
    EXPECT_EQ(sink.offsets[4], 102);  /* "aa" */
    EXPECT_EQ(sink.offsets[5], 102);  /* null */
    EXPECT_EQ(sink.offsets[6], 103);  /* "c" */
    EXPECT_EQ(sink.offsets[7], 103);  /* nullptr */
    EXPECT_EQ(sink.offsets[8], 107);  /* "lloo" */

    const std::string s1(
            sink.buffer.data() + sink.offsets[3],
            sink.offsets[4] - sink.offsets[3]);
    const std::string s3(
            sink.buffer.data() + sink.offsets[5],
            sink.offsets[6] - sink.offsets[5]);
    const std::string s5(
            sink.buffer.data() + sink.offsets[7],
            sink.offsets[8] - sink.offsets[7]);
    EXPECT_EQ(s1, std::string("aa"));
    EXPECT_EQ(s3, std::string("c"));
    EXPECT_EQ(s5, std::string("lloo"));
}

/* Fixed-width copy correctness across size-class boundaries (2/4/8/16/32/64
 * and neighbors), with byte patterns that expose shifts/duplications. */
TEST(ExtractStringsBatch, FixedWidthCopySizes)
{
    const int32_t kSizes[] = {
        1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 12, 13, 14, 15,
        16, 17, 20, 31, 32, 33, 47, 48, 49, 63, 64, 65, 100, 255};
    constexpr int32_t kNum =
        static_cast<int32_t>(sizeof(kSizes) / sizeof(kSizes[0]));
    MockTable table(kNum);
    std::vector<std::string> expected;
    expected.reserve(kNum);
    uint64_t expectedBytes = 0;
    for (int32_t i = 0; i < kNum; ++i) {
        std::string value(static_cast<size_t>(kSizes[i]), '\0');
        for (int32_t j = 0; j < kSizes[i]; ++j) {
            value[static_cast<size_t>(j)] =
                static_cast<char>('A' + ((kSizes[i] + j) % 26));
        }
        expectedBytes += static_cast<uint64_t>(kSizes[i]);
        expected.push_back(std::move(value));
        table.AddContiguous(expected.back());
    }

    VeloxLikeSink sink;
    sink.Init(kNum);
    auto args = MakeArgs(table.Rows(), nullptr, kNum, 0, false, &sink);
    args.sink.fillNotNull = &VeloxFillNotNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;

    OmniSubOpExtractStringsResult result{};
    EXPECT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.totalBytes, expectedBytes);
    for (int32_t i = 0; i < kNum; ++i) {
        EXPECT_EQ(
                sink.outOfLineSizes[static_cast<size_t>(i)],
                static_cast<uint32_t>(kSizes[i]));
        const char *copied =
            sink.buffer.data() + sink.outOfLineOffsets[static_cast<size_t>(i)];
        EXPECT_EQ(
                std::memcmp(
                        copied,
                        expected[static_cast<size_t>(i)].data(),
                        static_cast<size_t>(kSizes[i])),
                0);
    }
}

/* accessor.getRun() classifies runs of non-null rows in one call and
 * must produce exactly the same output as the per-row get() path, including
 * chunking across the internal run size (64). */
TEST(ExtractStringsBatch, BatchRunAccessor)
{
    constexpr int32_t kNumRows = 200;
    MockTable table(kNumRows);
    int32_t expectedNonNull = 0;
    for (int32_t i = 0; i < kNumRows; ++i) {
        if (i % 17 == 0) {
            table.AddContiguous(
                    std::string(static_cast<size_t>(i % 40) + 1, 'a'),
                    true /* null flag */);
        } else if (i % 23 == 0) {
            table.AddNullPtr();
        } else if (i % 3 == 0) {
            table.AddInline(std::string(1, 'a' + (i % 26)));
            ++expectedNonNull;
        } else if (i % 3 == 1) {
            table.AddContiguous(
                    std::string(static_cast<size_t>(i % 40) + 1, 'c'));
            ++expectedNonNull;
        } else {
            table.AddMulti("ll", std::string(static_cast<size_t>(i % 7), 'm'));
            ++expectedNonNull;
        }
    }

    /* Per-row get() reference path (getRun left NULL). */
    VeloxLikeSink sinkSingle;
    sinkSingle.Init(kNumRows);
    auto argsSingle =
            MakeArgs(table.Rows(), nullptr, kNumRows, 0, true, &sinkSingle);
    argsSingle.sink.fillNotNull = &VeloxFillNotNull;
    argsSingle.sink.setNull = &VeloxSetNull;
    argsSingle.sink.reserve = &VeloxReserve;
    argsSingle.sink.emitInline = &VeloxEmitInline;
    argsSingle.sink.emitOutOfLine = &VeloxEmitOutOfLine;
    gGetCalls = 0;
    gGetRunCalls = 0;
    gGetRunRows = 0;
    OmniSubOpExtractStringsResult resultSingle{};
    EXPECT_EQ(
            omni_subop_extract_strings_batch(&argsSingle, &resultSingle),
            OMNI_SUBOP_OK);
    EXPECT_EQ(gGetRunCalls, 0);
    EXPECT_EQ(gGetCalls, expectedNonNull);

    /* Batch run path. */
    VeloxLikeSink sinkRun;
    sinkRun.Init(kNumRows);
    auto argsRun = MakeArgs(table.Rows(), nullptr, kNumRows, 0, true, &sinkRun);
    argsRun.sink.fillNotNull = &VeloxFillNotNull;
    argsRun.sink.setNull = &VeloxSetNull;
    argsRun.sink.reserve = &VeloxReserve;
    argsRun.sink.emitInline = &VeloxEmitInline;
    argsRun.sink.emitOutOfLine = &VeloxEmitOutOfLine;
    argsRun.accessor.getRun = &MockGetRun;
    gGetCalls = 0;
    gGetRunCalls = 0;
    gGetRunRows = 0;
    OmniSubOpExtractStringsResult resultRun{};
    EXPECT_EQ(
            omni_subop_extract_strings_batch(&argsRun, &resultRun),
            OMNI_SUBOP_OK);
    EXPECT_TRUE(gGetRunCalls > 0);
    EXPECT_EQ(gGetRunRows, expectedNonNull);
    /* get() is only reached through MockGetRun's own loop; if the core had
       also called it per row, this counter would be twice the non-null count. */
    EXPECT_EQ(gGetCalls, expectedNonNull);

    EXPECT_EQ(resultRun.nullRows, resultSingle.nullRows);
    EXPECT_EQ(resultRun.totalBytes, resultSingle.totalBytes);
    EXPECT_EQ(resultRun.inlineRows, resultSingle.inlineRows);
    EXPECT_EQ(resultRun.contiguousRows, resultSingle.contiguousRows);
    EXPECT_EQ(resultRun.multiPieceRows, resultSingle.multiPieceRows);
    EXPECT_EQ(sinkRun.nulls, sinkSingle.nulls);
    EXPECT_EQ(sinkRun.slots, sinkSingle.slots);
    EXPECT_EQ(sinkRun.buffer, sinkSingle.buffer);

    /* getRun failure propagates as an accessor error. */
    argsRun.accessor.getRun = [](void *,
                                  const char *const *,
                                  const int32_t *,
                                  int32_t,
                                  int32_t,
                                  OmniSubOpStringRef *) { return OMNI_SUBOP_STRING_INVALID; };
    EXPECT_EQ(
            omni_subop_extract_strings_batch(&argsRun, &resultRun),
            OMNI_SUBOP_ERR_ACCESSOR);
}

/* sink run callbacks (setNullRun/emitInlineRun) must produce the
 * same output as the per-row callbacks while batching consecutive rows and
 * splitting runs at the internal run size (64). */
TEST(ExtractStringsBatch, SinkRunCallbacks)
{
    constexpr int32_t kNumRows = 300;
    constexpr int32_t kInlineRows = 100;
    constexpr int32_t kNullFlagRows = 50;
    constexpr int32_t kContiguousRows = 100;
    constexpr int32_t kNullPtrRows =
        kNumRows - kInlineRows - kNullFlagRows - kContiguousRows;

    MockTable table(kNumRows);
    for (int32_t i = 0; i < kInlineRows; ++i) {
        table.AddInline(std::string(1, 'a' + (i % 26)));
    }
    for (int32_t i = 0; i < kNullFlagRows; ++i) {
        table.AddContiguous(
                std::string(static_cast<size_t>(i % 10) + 1, 'n'),
                true /* null flag */);
    }
    for (int32_t i = 0; i < kContiguousRows; ++i) {
        table.AddContiguous(std::string(static_cast<size_t>(i % 40) + 1, 'c'));
    }
    for (int32_t i = 0; i < kNullPtrRows; ++i) {
        table.AddNullPtr();
    }

    /* Reference: per-row callbacks only. */
    VeloxLikeSink sinkPerRow;
    sinkPerRow.Init(kNumRows);
    auto args = MakeArgs(table.Rows(), nullptr, kNumRows, 0, true, &sinkPerRow);
    args.sink.fillNotNull = &VeloxFillNotNull;
    args.sink.setNull = &VeloxSetNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitInline = &VeloxEmitInline;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;
    OmniSubOpExtractStringsResult resultPerRow{};
    EXPECT_EQ(
            omni_subop_extract_strings_batch(&args, &resultPerRow),
            OMNI_SUBOP_OK);
    EXPECT_EQ(sinkPerRow.setNullCalls, kNullFlagRows + kNullPtrRows);
    EXPECT_EQ(sinkPerRow.inlineCalls, kInlineRows);

    /* Run callbacks enabled. */
    VeloxLikeSink sinkRun;
    sinkRun.Init(kNumRows);
    auto argsRun = MakeArgs(table.Rows(), nullptr, kNumRows, 0, true, &sinkRun);
    argsRun.sink.fillNotNull = &VeloxFillNotNull;
    argsRun.sink.setNull = &VeloxSetNull;
    argsRun.sink.reserve = &VeloxReserve;
    argsRun.sink.emitInline = &VeloxEmitInline;
    argsRun.sink.emitOutOfLine = &VeloxEmitOutOfLine;
    argsRun.sink.setNullRun = &VeloxSetNullRun;
    argsRun.sink.emitInlineRun = &VeloxEmitInlineRun;
    argsRun.sink.emitOutOfLineRun = &VeloxEmitOutOfLineRun;
    OmniSubOpExtractStringsResult resultRun{};
    EXPECT_EQ(
            omni_subop_extract_strings_batch(&argsRun, &resultRun),
            OMNI_SUBOP_OK);

    EXPECT_EQ(resultRun.nullRows, resultPerRow.nullRows);
    EXPECT_EQ(resultRun.totalBytes, resultPerRow.totalBytes);
    EXPECT_EQ(resultRun.inlineRows, resultPerRow.inlineRows);
    EXPECT_EQ(sinkRun.nulls, sinkPerRow.nulls);
    EXPECT_EQ(sinkRun.slots, sinkPerRow.slots);
    EXPECT_EQ(sinkRun.buffer, sinkPerRow.buffer);

    /* Per-row callbacks must not be used for the batched kinds. */
    EXPECT_EQ(sinkRun.setNullCalls, 0);
    EXPECT_EQ(sinkRun.inlineCalls, 0);
    EXPECT_EQ(sinkRun.outOfLineCalls, 0);
    EXPECT_EQ(sinkRun.setNullRunRows, kNullFlagRows + kNullPtrRows);
    EXPECT_EQ(sinkRun.inlineRunRows, kInlineRows);
    EXPECT_EQ(sinkRun.outOfLineRunRows, kContiguousRows);
    /* 100 consecutive rows split into runs of at most 64. */
    EXPECT_TRUE(sinkRun.inlineRunCalls >= 2);
    EXPECT_TRUE(sinkRun.setNullRunCalls >= 2);
    EXPECT_TRUE(sinkRun.outOfLineRunCalls >= 2);
}

TEST(ExtractStringsBatch, ErrorPaths)
{
    MockTable table(4);
    table.AddContiguous("a");
    table.AddMulti("l", "o");
    table.AddContiguous("b", true);

    OmniSubOpExtractStringsResult result{};

    /* NULL args / NULL rows / negative numRows. */
    EXPECT_EQ(
            omni_subop_extract_strings_batch(nullptr, nullptr),
            OMNI_SUBOP_ERR_INVALID_ARG);
    {
        VeloxLikeSink sink;
        sink.Init(1);
        auto args = MakeArgs(table.Rows(), nullptr, 1, 0, false, &sink);
        args.rows = nullptr;
        EXPECT_EQ(
                omni_subop_extract_strings_batch(&args, nullptr),
                OMNI_SUBOP_ERR_INVALID_ARG);
    }
    {
        VeloxLikeSink sink;
        sink.Init(1);
        auto args = MakeArgs(table.Rows(), nullptr, -1, 0, false, &sink);
        EXPECT_EQ(
                omni_subop_extract_strings_batch(&args, nullptr),
                OMNI_SUBOP_ERR_INVALID_ARG);
    }

    /* Inline without emitInline. */
    {
        MockTable t(2);
        t.AddInline("abc");
        VeloxLikeSink sink;
        sink.Init(1);
        auto args = MakeArgs(t.Rows(), nullptr, 1, 0, false, &sink);
        EXPECT_EQ(
                omni_subop_extract_strings_batch(&args, &result),
                OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
    }

    /* Multi-piece without readMultiPiece. */
    {
        MockTable t(2);
        t.AddMulti("ab", "cd");
        VeloxLikeSink sink;
        sink.Init(1);
        auto args = MakeArgs(t.Rows(), nullptr, 1, 0, false, &sink);
        args.accessor.readMultiPiece = nullptr;
        args.sink.reserve = &VeloxReserve;
        args.sink.emitOutOfLine = &VeloxEmitOutOfLine;
        EXPECT_EQ(
                omni_subop_extract_strings_batch(&args, &result),
                OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
    }

    /* Null rows without setNull. */
    {
        MockTable t(2);
        t.AddNullPtr();
        VeloxLikeSink sink;
        sink.Init(1);
        auto args = MakeArgs(t.Rows(), nullptr, 1, 0, false, &sink);
        EXPECT_EQ(
                omni_subop_extract_strings_batch(&args, &result),
                OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
    }

    /* Out-of-line bytes without reserve. */
    {
        MockTable t(2);
        t.AddContiguous("abc");
        VeloxLikeSink sink;
        sink.Init(1);
        auto args = MakeArgs(t.Rows(), nullptr, 1, 0, false, &sink);
        args.sink.emitOutOfLine = &VeloxEmitOutOfLine;
        EXPECT_EQ(
                omni_subop_extract_strings_batch(&args, &result),
                OMNI_SUBOP_ERR_SINK_UNSUPPORTED);
    }

    /* readMultiPiece failure propagates. */
    {
        MockTable t(2);
        t.AddMulti("ab", "cd");
        VeloxLikeSink sink;
        sink.Init(1);
        auto args = MakeArgs(t.Rows(), nullptr, 1, 0, false, &sink);
        args.sink.reserve = &VeloxReserve;
        args.sink.emitOutOfLine = &VeloxEmitOutOfLine;
        args.accessor.readMultiPiece = [](void *, const OmniSubOpStringRef *, char *) {
            return -1;
        };
        EXPECT_EQ(
                omni_subop_extract_strings_batch(&args, &result),
                OMNI_SUBOP_ERR_READ_FAILED);
    }

    /* Unknown accessor kind. */
    {
        MockTable t(2);
        t.AddContiguous("abc");
        VeloxLikeSink sink;
        sink.Init(1);
        auto args = MakeArgs(t.Rows(), nullptr, 1, 0, false, &sink);
        args.accessor.get = [](void *, const char *, int32_t, OmniSubOpStringRef *) {
            return OMNI_SUBOP_STRING_INVALID;
        };
        EXPECT_EQ(
                omni_subop_extract_strings_batch(&args, &result),
                OMNI_SUBOP_ERR_ACCESSOR);
    }
}

/* ------------------------------------------------------------------ */
/* v5: ABI layout, arrow-row blocked payloads, accessor-side nulls.   */

TEST(ExtractStringsBatch, AbiV5Layout)
{
    EXPECT_EQ(OMNI_SUBOP_ABI_VERSION, 5u);
    EXPECT_EQ(OMNI_SUBOP_STRING_BLOCKED, 3);
    EXPECT_EQ(OMNI_SUBOP_STRING_INVALID, -1);
    /* New callbacks and fields are appended, so v4 offsets stay put. */
    EXPECT_GT(
            offsetof(OmniSubOpStringAccessor, isNull),
            offsetof(OmniSubOpStringAccessor, getRun));
    EXPECT_GT(
            offsetof(OmniSubOpStringAccessor, isNullRun),
            offsetof(OmniSubOpStringAccessor, isNull));
    EXPECT_GT(
            offsetof(OmniSubOpExtractStringsArgs, flags),
            offsetof(OmniSubOpExtractStringsArgs, sink));
    EXPECT_GT(
            offsetof(OmniSubOpExtractStringsResult, blockedRows),
            offsetof(OmniSubOpExtractStringsResult, multiPieceRows));
}

TEST(ExtractStringsBatch, BlockedGoldenBytes)
{
    /* "Alice" is the golden sample used by the Auron-side adapter tests: one
     * 8-byte mini block, token 5 at payload offset 8, i.e. the full row is
     * 10 bytes: sentinel 2, 'A'..'e', three padding bytes, token 5. */
    const std::string value = "Alice";
    const std::vector<char> payload = EncodeBlockedPayload(value, false);
    ASSERT_EQ(payload.size() + 1, ArrowPaddedLength(value.size()));
    ASSERT_EQ(payload.size(), 9u);
    EXPECT_EQ(std::memcmp(payload.data(), "Alice", 5), 0);
    EXPECT_EQ(static_cast<uint8_t>(payload[8]), 5);

    MockTable table(2);
    table.AddBlocked(value, false);
    VeloxLikeSink sink;
    sink.Init(1);
    auto args = MakeArgs(table.Rows(), nullptr, 1, 0, false, &sink);
    args.sink.setNull = &VeloxSetNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;
    OmniSubOpExtractStringsResult result{};
    ASSERT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    ASSERT_EQ(sink.buffer.size(), 5u);
    EXPECT_EQ(std::memcmp(sink.buffer.data(), "Alice", 5), 0);

    /* Descending stores the same block bit-inverted, token included. */
    const std::vector<char> inverted = EncodeBlockedPayload(value, true);
    ASSERT_EQ(inverted.size(), payload.size());
    EXPECT_EQ(static_cast<uint8_t>(inverted[8]), static_cast<uint8_t>(~5));
    EXPECT_EQ(static_cast<uint8_t>(inverted[0]), static_cast<uint8_t>(~'A'));
}

TEST(ExtractStringsBatch, BlockedRoundTrip)
{
    const std::vector<size_t> sizes = {
        1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 40, 63, 64, 65, 96, 255};
    for (int pass = 0; pass < 2; ++pass) {
        const bool descending = (pass == 1);
        MockTable table(sizes.size());
        std::vector<std::string> expected;
        uint64_t totalBytes = 0;
        for (size_t n : sizes) {
            std::string value;
            value.reserve(n);
            for (size_t i = 0; i < n; ++i) {
                value.push_back(static_cast<char>('a' + static_cast<int>(i % 26)));
            }
            totalBytes += value.size();
            expected.push_back(value);
            table.AddBlocked(value, descending);
            /* Encoder vs arrow-rs padded_length(): payload + sentinel. */
            EXPECT_EQ(
                    EncodeBlockedPayload(value, descending).size() + 1,
                    ArrowPaddedLength(value.size()))
                    << "size=" << n << " descending=" << descending;
        }
        const int32_t count = static_cast<int32_t>(expected.size());

        VeloxLikeSink sink;
        sink.Init(count);
        auto args = MakeArgs(table.Rows(), nullptr, count, 0, false, &sink);
        args.sink.setNull = &VeloxSetNull;
        args.sink.reserve = &VeloxReserve;
        args.sink.emitOutOfLine = &VeloxEmitOutOfLine;
        if (descending) {
            args.flags |= OMNI_SUBOP_FLAG_BLOCKED_DESCENDING;
        }

        OmniSubOpExtractStringsResult result{};
        ASSERT_EQ(
                omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
        EXPECT_EQ(result.blockedRows, static_cast<uint32_t>(count));
        EXPECT_EQ(result.contiguousRows, 0u);
        EXPECT_EQ(result.multiPieceRows, 0u);
        EXPECT_EQ(result.totalBytes, totalBytes);
        ASSERT_EQ(sink.buffer.size(), static_cast<size_t>(totalBytes));

        size_t offset = 0;
        for (int32_t k = 0; k < count; ++k) {
            const std::string &want = expected[static_cast<size_t>(k)];
            EXPECT_EQ(
                    sink.outOfLineSizes[static_cast<size_t>(k)],
                    static_cast<uint32_t>(want.size()));
            ASSERT_LE(offset + want.size(), sink.buffer.size());
            EXPECT_EQ(
                    std::memcmp(
                            sink.buffer.data() + offset, want.data(), want.size()),
                    0)
                    << "descending=" << descending << " size=" << want.size();
            offset += want.size();
        }
    }
}

TEST(ExtractStringsBatch, BlockedRespectsReserveBound)
{
    /* Sink whose reserved buffer carries a canary tail: any write past the
     * reserved size would show up as a modified guard byte. Sanitizers are not
     * available on the build box (no libasan, valgrind cannot start), so the
     * "kernel only writes [0, totalBytes)" contract is checked this way. */
    const std::vector<size_t> sizes = {1, 8, 9, 32, 33, 64, 65, 200};
    for (int pass = 0; pass < 2; ++pass) {
        const bool descending = (pass == 1);
        MockTable table(sizes.size());
        uint64_t expectedBytes = 0;
        for (size_t n : sizes) {
            const std::string value(n, static_cast<char>('a' + (n % 26)));
            expectedBytes += n;
            table.AddBlocked(value, descending);
        }
        const int32_t count = static_cast<int32_t>(sizes.size());

        CanarySink sink;
        sink.Init(count);
        auto args = MakeArgs(table.Rows(), nullptr, count, 0, false, &sink);
        args.sink.setNull = &CanarySetNull;
        args.sink.reserve = &CanaryReserve;
        args.sink.emitOutOfLine = &CanaryEmitOutOfLine;
        if (descending) {
            args.flags |= OMNI_SUBOP_FLAG_BLOCKED_DESCENDING;
        }

        OmniSubOpExtractStringsResult result{};
        ASSERT_EQ(
                omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
        EXPECT_EQ(result.totalBytes, expectedBytes);
        ASSERT_EQ(sink.buffer.size(), expectedBytes + kCanaryBytes);
        for (size_t k = 0; k < kCanaryBytes; ++k) {
            ASSERT_EQ(
                    sink.buffer[static_cast<size_t>(expectedBytes) + k],
                    kCanaryFill)
                    << "canary byte " << k << " descending=" << descending;
        }
    }
}

TEST(ExtractStringsBatch, BlockedMixedWithOtherKinds)
{
    const std::string longValue(70, 'z');
    MockTable table(6);
    table.AddBlocked("x", false);
    table.AddContiguous("plain");
    table.AddMulti("multi", "-piece");
    table.AddNullPtr();
    table.AddBlocked(longValue, false);
    table.AddContiguous("");

    const int32_t count = 6;
    VeloxLikeSink sink;
    sink.Init(count);
    auto args = MakeArgs(table.Rows(), nullptr, count, 0, false, &sink);
    args.sink.setNull = &VeloxSetNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitOutOfLineRun = &VeloxEmitOutOfLineRun;

    OmniSubOpExtractStringsResult result{};
    ASSERT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.numRows, count);
    EXPECT_EQ(result.nullRows, 1u);
    EXPECT_EQ(result.blockedRows, 2u);
    EXPECT_EQ(result.contiguousRows, 2u);
    EXPECT_EQ(result.multiPieceRows, 1u);
    /* "x", "plain", "multi-piece", longValue, "" */
    EXPECT_EQ(result.totalBytes, 1u + 5u + 11u + 70u);

    const std::vector<std::string> want = {
        "x", "plain", "multi-piece", longValue, ""};
    int32_t out = 0;
    for (int32_t row = 0; row < count; ++row) {
        if (row == 3) {
            EXPECT_EQ(sink.nulls[3], 1) << "null row must not be emitted";
            continue;
        }
        const std::string &value = want[static_cast<size_t>(out)];
        EXPECT_EQ(
                sink.outOfLineSizes[static_cast<size_t>(row)],
                static_cast<uint32_t>(value.size()));
        const int32_t offset = sink.outOfLineOffsets[static_cast<size_t>(row)];
        ASSERT_GE(offset, 0);
        ASSERT_LE(
                static_cast<size_t>(offset) + value.size(), sink.buffer.size());
        EXPECT_EQ(
                std::memcmp(
                        sink.buffer.data() + offset, value.data(), value.size()),
                0)
                << "row=" << row;
        ++out;
    }
}

TEST(ExtractStringsBatch, BlockedMalformed)
{
    const std::string value(16, 'q');
    const auto run = [](MockTable &table, VeloxLikeSink &sink) {
        auto args = MakeArgs(table.Rows(), nullptr, 1, 0, false, &sink);
        args.sink.setNull = &VeloxSetNull;
        args.sink.reserve = &VeloxReserve;
        args.sink.emitOutOfLine = &VeloxEmitOutOfLine;
        args.sink.emitOutOfLineRun = &VeloxEmitOutOfLineRun;
        OmniSubOpExtractStringsResult result{};
        return omni_subop_extract_strings_batch(&args, &result);
    };

    /* Truncated block chain: the final token is missing. */
    {
        MockTable table(2);
        std::vector<char> payload = EncodeBlockedPayload(value, false);
        payload.pop_back();
        const uint32_t encoded = static_cast<uint32_t>(payload.size());
        table.AddBlockedPayload(std::move(payload), 16, encoded);
        VeloxLikeSink sink;
        sink.Init(1);
        EXPECT_EQ(run(table, sink), OMNI_SUBOP_ERR_ACCESSOR);
    }

    /* Decoded length claims more bytes than the payload carries. */
    {
        MockTable table(2);
        const std::vector<char> payload = EncodeBlockedPayload(value, false);
        table.AddBlockedPayload(
                payload, 17, static_cast<uint32_t>(payload.size()));
        VeloxLikeSink sink;
        sink.Init(1);
        EXPECT_EQ(run(table, sink), OMNI_SUBOP_ERR_ACCESSOR);
    }

    /* Decoded length smaller than the payload: must not overrun the row. */
    {
        MockTable table(2);
        const std::vector<char> payload = EncodeBlockedPayload(value, false);
        table.AddBlockedPayload(
                payload, 8, static_cast<uint32_t>(payload.size()));
        VeloxLikeSink sink;
        sink.Init(1);
        EXPECT_EQ(run(table, sink), OMNI_SUBOP_ERR_ACCESSOR);
    }

    /* Block token larger than the block: rejected, not read out of bounds. */
    {
        MockTable table(2);
        std::vector<char> payload = EncodeBlockedPayload("abcdefgh", false);
        payload[8] = static_cast<char>(200);
        const uint32_t encoded = static_cast<uint32_t>(payload.size());
        table.AddBlockedPayload(std::move(payload), 8, encoded);
        VeloxLikeSink sink;
        sink.Init(1);
        EXPECT_EQ(run(table, sink), OMNI_SUBOP_ERR_ACCESSOR);
    }

    /* Empty blocked payload is not a valid kind (adapters report empty as
     * CONTIGUOUS with size 0). */
    {
        MockTable table(2);
        table.AddBlockedPayload({}, 0, 0);
        VeloxLikeSink sink;
        sink.Init(1);
        EXPECT_EQ(run(table, sink), OMNI_SUBOP_ERR_ACCESSOR);
    }

    /* Descending token convention: a plain (non-inverted) payload must be
     * rejected when the batch claims descending. */
    {
        MockTable table(2);
        const std::vector<char> payload = EncodeBlockedPayload(value, false);
        table.AddBlockedPayload(
                payload, 16, static_cast<uint32_t>(payload.size()));
        VeloxLikeSink sink;
        sink.Init(1);
        auto args = MakeArgs(table.Rows(), nullptr, 1, 0, false, &sink);
        args.sink.setNull = &VeloxSetNull;
        args.sink.reserve = &VeloxReserve;
        args.sink.emitOutOfLine = &VeloxEmitOutOfLine;
        args.flags = OMNI_SUBOP_FLAG_BLOCKED_DESCENDING;
        OmniSubOpExtractStringsResult result{};
        EXPECT_EQ(
                omni_subop_extract_strings_batch(&args, &result),
                OMNI_SUBOP_ERR_ACCESSOR);
    }
}

TEST(ExtractStringsBatch, NullViaIsNullCallback)
{
    gIsNullCalls = 0;
    gIsNullRunCalls = 0;

    MockTable table(5);
    table.AddContiguous("a");                 /* 0: live */
    table.AddNullViaAccessor();                /* 1: null via accessor */
    /* Row flag set, but the accessor reports a live string: with isNull
     * provided the flag byte must be ignored. */
    table.AddContiguous("flagged-but-live", true); /* 2 */
    table.AddNullViaAccessor();                /* 3 */
    table.AddNullPtr();                        /* 4 */

    VeloxLikeSink sink;
    sink.Init(5);
    /* hasNulls = false: the legacy flag path is disabled, so only the
     * callback can mark rows 1 and 3 as null. */
    auto args = MakeArgs(table.Rows(), nullptr, 5, 0, false, &sink);
    args.accessor.isNull = &MockIsNull;
    args.sink.setNull = &VeloxSetNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;

    OmniSubOpExtractStringsResult result{};
    ASSERT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.nullRows, 3u); /* rows 1, 3 and the NULL row pointer */
    EXPECT_EQ(result.contiguousRows, 2u);
    EXPECT_EQ(sink.nulls[0], 0);
    EXPECT_EQ(sink.nulls[1], 1);
    EXPECT_EQ(sink.nulls[2], 0);
    EXPECT_EQ(sink.nulls[3], 1);
    EXPECT_EQ(sink.nulls[4], 1);
    EXPECT_EQ(gIsNullRunCalls, 0);
    EXPECT_GT(gIsNullCalls, 0);

    /* A negative isNull return is an accessor error. */
    args.accessor.isNull = [](void *, const char *, int32_t) { return -1; };
    EXPECT_EQ(
            omni_subop_extract_strings_batch(&args, &result),
            OMNI_SUBOP_ERR_ACCESSOR);
}

TEST(ExtractStringsBatch, NullViaIsNullRunChunking)
{
    gIsNullRunCalls = 0;
    gIsNullRunRows = 0;

    const int32_t count = 150;
    MockTable table(static_cast<size_t>(count));
    std::vector<uint8_t> wantNull(static_cast<size_t>(count), 0);
    for (int32_t i = 0; i < count; ++i) {
        if (i % 5 == 0) {
            table.AddNullViaAccessor();
            wantNull[static_cast<size_t>(i)] = 1;
        } else {
            table.AddContiguous("s" + std::to_string(i));
        }
    }

    VeloxLikeSink sink;
    sink.Init(count);
    auto args = MakeArgs(table.Rows(), nullptr, count, 0, false, &sink);
    args.accessor.isNullRun = &MockIsNullRun;
    args.sink.setNull = &VeloxSetNull;
    args.sink.reserve = &VeloxReserve;
    args.sink.emitOutOfLineRun = &VeloxEmitOutOfLineRun;

    OmniSubOpExtractStringsResult result{};
    ASSERT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.nullRows, static_cast<uint32_t>(count / 5));
    EXPECT_EQ(result.contiguousRows, static_cast<uint32_t>(count - count / 5));
    /* 150 rows over 64-row chunks: three isNullRun calls. */
    EXPECT_EQ(gIsNullRunCalls, 3);
    EXPECT_EQ(gIsNullRunRows, count);
    for (int32_t i = 0; i < count; ++i) {
        EXPECT_EQ(sink.nulls[static_cast<size_t>(i)], wantNull[static_cast<size_t>(i)])
                << "row " << i;
    }
}

TEST(ExtractStringsBatch, DescendingFlagIgnoredForOtherKinds)
{
    MockTable table(3);
    table.AddContiguous("abc");
    table.AddMulti("de", "f");
    table.AddInline("ghi");

    VeloxLikeSink sink;
    sink.Init(3);
    auto args = MakeArgs(table.Rows(), nullptr, 3, 0, false, &sink);
    args.sink.reserve = &VeloxReserve;
    args.sink.emitOutOfLine = &VeloxEmitOutOfLine;
    args.sink.emitInline = &VeloxEmitInline;
    args.flags = OMNI_SUBOP_FLAG_BLOCKED_DESCENDING;

    OmniSubOpExtractStringsResult result{};
    ASSERT_EQ(omni_subop_extract_strings_batch(&args, &result), OMNI_SUBOP_OK);
    EXPECT_EQ(result.contiguousRows, 1u);
    EXPECT_EQ(result.multiPieceRows, 1u);
    EXPECT_EQ(result.inlineRows, 1u);
    EXPECT_EQ(result.totalBytes, 6u);
    EXPECT_EQ(std::memcmp(sink.buffer.data(), "abcdef", 6), 0);
}

} // namespace
