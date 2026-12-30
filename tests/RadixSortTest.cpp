/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: radix sort adapter tests (gtest)
 *
 * Covers:
 *   - kernel MSD optimizations (constant-byte skip, small-bucket LSD finish)
 *     and its agreement with LSD / std::stable_sort,
 *   - the OmniOperator adapter: big-endian multi-key encoding, NULL markers,
 *     DESC inversion, VARCHAR prefix truncation, 8-byte address packing and
 *     the equal-prefix residual sort.
 */

#include "adapters/omniruntime/sort/RadixSort.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

using omni::subop::sort::CanSortRadix;
using omni::subop::sort::EncodeRadixRow;
using omni::subop::sort::GetRadixAddress;
using omni::subop::sort::MakeRadixLayout;
using omni::subop::sort::RadixKeyDesc;
using omni::subop::sort::RadixKeyKind;
using omni::subop::sort::RadixLayout;
using omni::subop::sort::RadixRowCompare;
using omni::subop::sort::SetRadixAddress;
using omni::subop::sort::SortEqualPrefixGroups;
using omni::subop::sort::SortRadixRecords;

/* ================================================================== */
/* 比较器语义（与 CompareFlags 对齐，用于参考实现和残差比较）          */
/* ================================================================== */

int32_t CompareInt32(int32_t left, int32_t right)
{
    return left < right ? -1 : (left > right ? 1 : 0);
}

/* NaN = 最大、-0 == +0，与适配层的 total-order 编码一致。 */
int32_t CompareDouble(double left, double right)
{
    const bool leftNaN = left != left;
    const bool rightNaN = right != right;
    if (leftNaN || rightNaN) {
        if (leftNaN && rightNaN) {
            return 0;
        }
        return leftNaN ? 1 : -1;
    }
    if (left == right) {
        return 0;
    }
    return left < right ? -1 : 1;
}

int32_t CompareString(const std::string &left, const std::string &right)
{
    const int cmp = left.compare(right);
    return cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
}

/* 单键：null 位置由 nullsFirst 决定，方向只作用于非 null 值。 */
int32_t CompareKey(bool leftNull, bool rightNull, bool nullsFirst,
                   int32_t valueCompare, bool ascending)
{
    if (leftNull || rightNull) {
        if (leftNull && rightNull) {
            return 0;
        }
        const int32_t nullOrder = leftNull ? -1 : 1;
        return nullsFirst ? nullOrder : -nullOrder;
    }
    return ascending ? valueCompare : -valueCompare;
}

/* ================================================================== */
/* 固定宽度多键行                                                      */
/* ================================================================== */

struct FixedRow {
    int32_t a;
    int32_t b;
    double d;
    uint8_t nulls; /* bit0 = a, bit1 = b, bit2 = d */
};

constexpr int32_t kNullByte = static_cast<int32_t>(offsetof(FixedRow, nulls));

int32_t CompareFixedRow(const FixedRow &left, const FixedRow &right)
{
    int32_t cmp = CompareKey((left.nulls & 0x01) != 0, (right.nulls & 0x01) != 0,
                             true /* a: nulls first */,
                             CompareInt32(left.a, right.a), true);
    if (cmp != 0) {
        return cmp;
    }
    cmp = CompareKey((left.nulls & 0x02) != 0, (right.nulls & 0x02) != 0,
                     true /* b: nulls first */,
                     CompareInt32(left.b, right.b), false /* b: DESC */);
    if (cmp != 0) {
        return cmp;
    }
    return CompareKey((left.nulls & 0x04) != 0, (right.nulls & 0x04) != 0,
                      false /* d: nulls last */,
                      CompareDouble(left.d, right.d), true);
}

struct FixedCtx {
    const std::vector<FixedRow> *rows;
};

int32_t CompareFixedByAddress(void *ctx, uint64_t leftAddress,
                              uint64_t rightAddress)
{
    const auto *rows = static_cast<const FixedCtx *>(ctx)->rows;
    return CompareFixedRow((*rows)[leftAddress], (*rows)[rightAddress]);
}

/* ================================================================== */
/* 变长键行：valueOffset 处是 RadixVarCharRef{const char*, uint32_t}    */
/* ================================================================== */

struct VarRow {
    const char *data;
    uint32_t length;
    uint8_t nulls; /* bit0 = value */
    uint8_t pad[11];
};

constexpr int32_t kVarNullByte = static_cast<int32_t>(offsetof(VarRow, nulls));

struct VarCtx {
    const std::vector<VarRow> *rows;
    const std::vector<std::string> *values;
};

int32_t CompareVarByAddress(void *ctx, uint64_t leftAddress, uint64_t rightAddress)
{
    const auto *c = static_cast<const VarCtx *>(ctx);
    const VarRow &left = (*c->rows)[leftAddress];
    const VarRow &right = (*c->rows)[rightAddress];
    return CompareKey((left.nulls & 0x01) != 0, (right.nulls & 0x01) != 0, true,
                      CompareString((*c->values)[leftAddress],
                                    (*c->values)[rightAddress]),
                      true);
}

/* ================================================================== */
/* HUGEINT（int128）行                                                 */
/* ================================================================== */

struct HugeRow {
    int64_t high;
    uint64_t low;
    uint8_t nulls;
    uint8_t pad[7];
};

constexpr int32_t kHugeNullByte = static_cast<int32_t>(offsetof(HugeRow, nulls));

int32_t CompareHugeRow(const HugeRow &left, const HugeRow &right)
{
    if (left.high != right.high) {
        return left.high < right.high ? -1 : 1;
    }
    if (left.low != right.low) {
        return left.low < right.low ? -1 : 1;
    }
    return 0;
}

struct HugeCtx {
    const std::vector<HugeRow> *rows;
};

int32_t CompareHugeByAddress(void *ctx, uint64_t leftAddress,
                             uint64_t rightAddress)
{
    const auto *rows = static_cast<const HugeCtx *>(ctx)->rows;
    return CompareHugeRow((*rows)[leftAddress], (*rows)[rightAddress]);
}

/* ================================================================== */
/* 工具                                                                */
/* ================================================================== */

std::vector<FixedRow> MakeFixedRows(uint32_t count, uint32_t seed, bool withNulls)
{
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int32_t> valueDist(-100000, 100000);
    std::uniform_int_distribution<int32_t> smallDist(0, 3);
    std::uniform_real_distribution<double> doubleDist(-1.0e6, 1.0e6);
    std::uniform_int_distribution<int32_t> nullDist(0, 9);
    std::vector<FixedRow> rows(count);
    for (uint32_t i = 0; i < count; ++i) {
        FixedRow &row = rows[i];
        /* 一部分行使用很小的 a 值，方便构造“高位字节相同”的公共前缀。 */
        row.a = (i % 3 == 0) ? smallDist(rng) : valueDist(rng);
        row.b = valueDist(rng);
        row.d = doubleDist(rng);
        row.nulls = 0;
        if (withNulls) {
            if (nullDist(rng) == 0) {
                row.nulls |= 0x01;
            }
            if (nullDist(rng) == 0) {
                row.nulls |= 0x02;
            }
            if (nullDist(rng) == 0) {
                row.nulls |= 0x04;
            }
        }
        if ((row.nulls & 0x01) != 0) {
            row.a = 0;
        }
        if ((row.nulls & 0x02) != 0) {
            row.b = 0;
        }
        if ((row.nulls & 0x04) != 0) {
            row.d = 0.0;
        }
    }
    return rows;
}

/* 参考结果：稳定排序后的地址序列。 */
template <typename Row>
std::vector<uint64_t> ReferenceOrder(const std::vector<Row> &rows,
                                     int32_t (*compare)(const Row &, const Row &))
{
    std::vector<uint64_t> order(rows.size());
    for (uint64_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(),
                     [&](uint64_t left, uint64_t right) {
                         return compare(rows[left], rows[right]) < 0;
                     });
    return order;
}

/* 编码 + 地址：所有用例共用。 */
template <typename Row>
std::vector<uint8_t> EncodeRecords(const std::vector<Row> &rows,
                                   const RadixKeyDesc *keys, uint32_t numKeys,
                                   const RadixLayout &layout)
{
    std::vector<uint8_t> records(rows.size() * layout.recordWidth);
    for (size_t i = 0; i < rows.size(); ++i) {
        uint8_t *record = records.data() + i * layout.recordWidth;
        EncodeRadixRow(keys, numKeys, reinterpret_cast<const char *>(&rows[i]),
                       record);
        SetRadixAddress(record, layout.recordWidth, i);
    }
    return records;
}

void ExpectOrderMatches(const std::vector<uint64_t> &expected,
                        const std::vector<uint8_t> &records,
                        uint32_t recordWidth)
{
    ASSERT_EQ(expected.size(), records.size() / recordWidth);
    for (size_t i = 0; i < expected.size(); ++i) {
        const uint64_t actual =
            GetRadixAddress(records.data() + i * recordWidth, recordWidth);
        ASSERT_EQ(expected[i], actual) << "order mismatch at index " << i;
    }
}

/* ================================================================== */
/* 用例                                                                */
/* ================================================================== */

TEST(RadixSortAdapter, LayoutValidation)
{
    RadixKeyDesc good[] = {
        {0, 4, RadixKeyKind::kInt32, true, true, kNullByte, 0x01},
        {4, 8, RadixKeyKind::kInt64, true, false, kNullByte, 0x02},
    };
    const RadixLayout layout = MakeRadixLayout(good, 2, 64);
    ASSERT_TRUE(layout.valid);
    EXPECT_EQ(2u, layout.numKeys);
    EXPECT_EQ((1 + 4) + (1 + 8), layout.prefixBytes);
    EXPECT_EQ(16u + 8u, layout.recordWidth); /* align8(14) = 16 */

    /* 固定宽度键的 valueBytes 必须等于类型宽度。 */
    RadixKeyDesc wrongSize[] = {
        {0, 8, RadixKeyKind::kInt32, true, true, kNullByte, 0x01},
    };
    EXPECT_FALSE(MakeRadixLayout(wrongSize, 1, 64).valid);

    /* 前缀超预算 -> 无效（调用方回退比较排序）。 */
    RadixKeyDesc big[] = {
        {0, 16, RadixKeyKind::kVarChar, true, true, kNullByte, 0x01},
        {16, 16, RadixKeyKind::kVarChar, true, true, kNullByte, 0x01},
        {32, 16, RadixKeyKind::kVarChar, true, true, kNullByte, 0x01},
        {48, 16, RadixKeyKind::kVarChar, true, true, kNullByte, 0x01},
    };
    EXPECT_FALSE(MakeRadixLayout(big, 4, 64).valid);
    EXPECT_TRUE(MakeRadixLayout(big, 4, 68).valid); /* 4 * 17 = 68 */

    EXPECT_FALSE(MakeRadixLayout(nullptr, 1, 64).valid);
    EXPECT_FALSE(MakeRadixLayout(good, 0, 64).valid);

    /* 阈值：numRows < 1024 时 CanSortRadix 返回 false（与 velox minRows 对齐）。 */
    const RadixLayout single = MakeRadixLayout(good, 1, 64);
    EXPECT_TRUE(CanSortRadix(1024, single));
    EXPECT_FALSE(CanSortRadix(1023, single));
}

TEST(RadixSortAdapter, SingleKeyMsdAndLsdAgreeWithStdSort)
{
    const auto rows = MakeFixedRows(4000, 7, true);
    RadixKeyDesc key[] = {{0, 4, RadixKeyKind::kInt32, true, true, kNullByte, 0x01}};
    const RadixLayout layout = MakeRadixLayout(key, 1, 64);
    ASSERT_TRUE(layout.valid);

    /* 前缀只含键 a，残差比较用整行 (a, b, d) 决定全序。 */
    const std::vector<uint64_t> expected =
        ReferenceOrder<FixedRow>(rows, CompareFixedRow);

    const std::vector<uint8_t> encoded =
        EncodeRecords<FixedRow>(rows, key, 1, layout);
    std::vector<uint8_t> records = encoded;
    std::vector<uint8_t> temp(records.size());
    FixedCtx ctx{&rows};

    ASSERT_EQ(OMNI_SUBOP_OK,
              SortRadixRecords(records.data(), temp.data(),
                               static_cast<uint32_t>(rows.size()), layout, true));
    SortEqualPrefixGroups(records.data(), static_cast<uint32_t>(rows.size()),
                          layout, &CompareFixedByAddress, &ctx);
    ExpectOrderMatches(expected, records, layout.recordWidth);

    /* LSD 与 MSD 结果一致。 */
    std::vector<uint8_t> recordsLsd = encoded;
    ASSERT_EQ(OMNI_SUBOP_OK,
              SortRadixRecords(recordsLsd.data(), temp.data(),
                               static_cast<uint32_t>(rows.size()), layout, false));
    SortEqualPrefixGroups(recordsLsd.data(), static_cast<uint32_t>(rows.size()),
                          layout, &CompareFixedByAddress, &ctx);
    EXPECT_EQ(records, recordsLsd);
}

TEST(RadixSortAdapter, MsdSkipsConstantPrefix)
{
    constexpr uint32_t kCount = 6000;
    std::vector<FixedRow> rows(kCount);
    std::mt19937 rng(11);
    std::uniform_int_distribution<int32_t> smallDist(0, 3);
    for (uint32_t i = 0; i < kCount; ++i) {
        rows[i].a = smallDist(rng); /* 高字节全部相同 */
        rows[i].b = 0;
        rows[i].d = 0.0;
        rows[i].nulls = 0;
    }

    RadixKeyDesc key[] = {{0, 4, RadixKeyKind::kInt32, true, true, kNullByte, 0x01}};
    const RadixLayout layout = MakeRadixLayout(key, 1, 64);
    ASSERT_TRUE(layout.valid);

    std::vector<uint8_t> records = EncodeRecords<FixedRow>(rows, key, 1, layout);
    std::vector<uint8_t> temp(records.size());
    FixedCtx ctx{&rows};

    ASSERT_EQ(OMNI_SUBOP_OK,
              SortRadixRecords(records.data(), temp.data(), kCount, layout, true));
    SortEqualPrefixGroups(records.data(), kCount, layout, &CompareFixedByAddress,
                          &ctx);
    ExpectOrderMatches(ReferenceOrder<FixedRow>(rows, CompareFixedRow), records,
                       layout.recordWidth);
}

TEST(RadixSortAdapter, MultiKeyWithNullsAndDesc)
{
    const auto rows = MakeFixedRows(5000, 23, true);
    RadixKeyDesc keys[] = {
        {0, 4, RadixKeyKind::kInt32, true, true, kNullByte, 0x01},
        {4, 4, RadixKeyKind::kInt32, false, true, kNullByte, 0x02},
        {8, 8, RadixKeyKind::kDouble, true, false, kNullByte, 0x04},
    };
    const RadixLayout layout = MakeRadixLayout(keys, 3, 64);
    ASSERT_TRUE(layout.valid);
    EXPECT_EQ((1 + 4) * 2 + (1 + 8), layout.prefixBytes);

    std::vector<uint8_t> records = EncodeRecords<FixedRow>(rows, keys, 3, layout);
    std::vector<uint8_t> temp(records.size());
    FixedCtx ctx{&rows};

    ASSERT_EQ(OMNI_SUBOP_OK,
              SortRadixRecords(records.data(), temp.data(),
                               static_cast<uint32_t>(rows.size()), layout, true));
    SortEqualPrefixGroups(records.data(), static_cast<uint32_t>(rows.size()),
                          layout, &CompareFixedByAddress, &ctx);
    ExpectOrderMatches(ReferenceOrder<FixedRow>(rows, CompareFixedRow), records,
                       layout.recordWidth);
}

TEST(RadixSortAdapter, VarCharPrefixTruncation)
{
    constexpr uint32_t kCount = 4000;
    std::mt19937 rng(31);
    std::uniform_int_distribution<int32_t> lenDist(0, 20);
    std::uniform_int_distribution<int32_t> charDist(0, 3);
    std::uniform_int_distribution<int32_t> nullDist(0, 19);

    std::vector<std::string> values(kCount);
    std::vector<VarRow> rows(kCount);
    for (uint32_t i = 0; i < kCount; ++i) {
        const int32_t length = lenDist(rng);
        std::string text(static_cast<size_t>(length), 'a');
        for (int32_t c = 0; c < length; ++c) {
            text[static_cast<size_t>(c)] = static_cast<char>('a' + charDist(rng));
        }
        values[i] = text;
        rows[i].data = values[i].data();
        rows[i].length = static_cast<uint32_t>(values[i].size());
        rows[i].nulls = (nullDist(rng) == 0) ? 0x01 : 0x00;
        std::memset(rows[i].pad, 0, sizeof(rows[i].pad));
    }

    RadixKeyDesc key[] = {{0, 8, RadixKeyKind::kVarChar, true, true, kVarNullByte, 0x01}};
    const RadixLayout layout = MakeRadixLayout(key, 1, 64);
    ASSERT_TRUE(layout.valid);
    EXPECT_EQ(1u + 8u, layout.prefixBytes);

    std::vector<uint8_t> records = EncodeRecords<VarRow>(rows, key, 1, layout);
    std::vector<uint8_t> temp(records.size());
    VarCtx ctx{&rows, &values};

    ASSERT_EQ(OMNI_SUBOP_OK,
              SortRadixRecords(records.data(), temp.data(), kCount, layout, true));
    SortEqualPrefixGroups(records.data(), kCount, layout, &CompareVarByAddress,
                          &ctx);

    const std::vector<uint64_t> expected = ReferenceOrder<VarRow>(
        rows, [](const VarRow &left, const VarRow &right) {
            return CompareKey(
                (left.nulls & 0x01) != 0, (right.nulls & 0x01) != 0, true,
                CompareString(std::string(left.data, left.length),
                              std::string(right.data, right.length)),
                true);
        });
    ExpectOrderMatches(expected, records, layout.recordWidth);
}

TEST(RadixSortAdapter, LargeEqualPrefixGroupMergePath)
{
    constexpr uint32_t kCount = 600;
    /* 前缀只含 a（全部相同），b 作为残差键决定顺序；分组 > 256 走归并。 */
    std::vector<FixedRow> rows(kCount);
    for (uint32_t i = 0; i < kCount; ++i) {
        rows[i].a = 42;
        rows[i].b = static_cast<int32_t>(kCount - i);
        rows[i].d = 0.0;
        rows[i].nulls = 0;
    }
    RadixKeyDesc key[] = {{0, 4, RadixKeyKind::kInt32, true, true, kNullByte, 0x01}};
    const RadixLayout layout = MakeRadixLayout(key, 1, 64);
    ASSERT_TRUE(layout.valid);

    std::vector<uint8_t> records = EncodeRecords<FixedRow>(rows, key, 1, layout);
    std::vector<uint8_t> temp(records.size());
    FixedCtx ctx{&rows};

    ASSERT_EQ(OMNI_SUBOP_OK,
              SortRadixRecords(records.data(), temp.data(), kCount, layout, true));
    SortEqualPrefixGroups(records.data(), kCount, layout, &CompareFixedByAddress,
                          &ctx, 256 /* 强制走归并 */);
    ExpectOrderMatches(ReferenceOrder<FixedRow>(rows, CompareFixedRow), records,
                       layout.recordWidth);
}

TEST(RadixSortAdapter, Int128Ordering)
{
    constexpr uint32_t kCount = 2000;
    std::mt19937_64 rng(41);
    std::vector<HugeRow> rows(kCount);
    for (uint32_t i = 0; i < kCount; ++i) {
        rows[i].high = static_cast<int64_t>(rng());
        rows[i].low = rng();
        rows[i].nulls = 0;
        std::memset(rows[i].pad, 0, sizeof(rows[i].pad));
    }

    RadixKeyDesc key[] = {{0, 16, RadixKeyKind::kInt128, true, true,
                           kHugeNullByte, 0x01}};
    const RadixLayout layout = MakeRadixLayout(key, 1, 64);
    ASSERT_TRUE(layout.valid);
    EXPECT_EQ(1u + 16u, layout.prefixBytes);

    std::vector<uint8_t> records = EncodeRecords<HugeRow>(rows, key, 1, layout);
    std::vector<uint8_t> temp(records.size());
    HugeCtx ctx{&rows};

    ASSERT_EQ(OMNI_SUBOP_OK,
              SortRadixRecords(records.data(), temp.data(), kCount, layout, true));
    /* 前缀完整覆盖键值，无残差组；仍调用一次验证 no-op 安全。 */
    SortEqualPrefixGroups(records.data(), kCount, layout, &CompareHugeByAddress,
                          &ctx);
    ExpectOrderMatches(ReferenceOrder<HugeRow>(rows, CompareHugeRow), records,
                       layout.recordWidth);
}

} // namespace
