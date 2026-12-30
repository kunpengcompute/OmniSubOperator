/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: OmniOperator adapter for the radix sort micro-operator
 *
 * OmniSubOperator OmniOperator (omniruntime) adapter for the radix sort
 * micro-operator.
 *
 * Include this header from an OmniOperator translation unit (e.g.
 * core/src/operator/pages_index.cpp at PrepareRadixSort / SortWithRadixSort
 * and SortInplace) and link against libomni_subop.
 *
 * 设计要点
 * --------
 * 1. kernel 的契约是 big-endian：record 的前 prefixBytes 个字节按
 *    memcmp 语义即为多键字典序（byte 0 = 最高有效字节）。Omni 自己的
 *    radix 路径写的是 "小端值 + 末字节翻符号位"，两者字节序相反，
 *    因此本适配层在编码时统一输出 BE：
 *      record = [null 标记 + 编码值] x N | padding | 8 字节地址
 *    编码只做一次（每行一次），radix 是 k 轮 x n 行的搬运，bswap 的
 *    开销可以忽略。
 * 2. 多键复用 velox 侧的编码规则：每键一个 null 标记字节（位置绝对，
 *    不受 DESC 影响）+ 保序编码值；DESC 只反转数据字节。前缀相同
 *    的行由 SortEqualPrefixGroups 用调用方的整行比较器做稳定排序。
 * 3. 地址固定 8 字节：(sliceIdx << 32) | rowIdx，与 Omni 的
 *    valueAddresses / RowContainer 语义一致，且保持 8 字节对齐。
 *
 * 典型用法
 * --------
 *   RadixKeyDesc keys[] = {
 *       {offsetOfId, 4, RadixKeyKind::kInt32, true,  false, nullByte, 0x01},
 *       {offsetOfName, 16, RadixKeyKind::kVarChar, true, true, nullByte2, 0x01},
 *   };
 *   RadixLayout layout = MakeRadixLayout(keys, 2, 64);
 *   if (CanSortRadix(numRows, layout)) {
 *       // records / temp 由引擎分配（n * layout.recordWidth）
 *       for (each row) EncodeRadixRow(keys, 2, row, records + i * layout.recordWidth);
 *       SortRadixRecords(records, temp, numRows, layout, true);
 *       SortEqualPrefixGroups(records, numRows, layout, &CompareFullRow, ctx);
 *   }
 */

#ifndef OMNI_SUBOP_ADAPTER_OMNIRUNTIME_RADIX_SORT_H
#define OMNI_SUBOP_ADAPTER_OMNIRUNTIME_RADIX_SORT_H

#include "kernel/common/sort/radix_sort.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace omni {
namespace subop {
namespace sort {

/* ================================================================== */
/* 键描述与布局                                                        */
/* ================================================================== */

enum class RadixKeyKind : uint8_t {
    kInt8,   /* 有符号 1 字节 */
    kInt16,  /* 有符号 2 字节 */
    kInt32,  /* 有符号 4 字节（int / date32） */
    kInt64,  /* 有符号 8 字节（long / timestamp / decimal64） */
    kInt128, /* 有符号 16 字节（hugeint；Omni decimal128 需先转成它） */
    kBool,   /* 1 字节布尔 */
    kFloat,  /* 4 字节浮点，NaN 视为最大、-0 等于 +0 */
    kDouble, /* 8 字节浮点，同上 */
    kVarChar /* 变长：行内是 RadixVarCharRef{const char*, uint32_t}，取前 valueBytes 字节 */
};

/* VARCHAR 键在引擎行内的布局约定：指针 + 长度。 */
struct RadixVarCharRef {
    const char *data;
    uint32_t length;
};

struct RadixKeyDesc {
    uint32_t valueOffset; /* 原始值在引擎行内的字节偏移 */
    uint32_t valueBytes;  /* 参与前缀的编码字节数（varchar 为前缀长度） */
    RadixKeyKind kind;
    bool ascending;
    bool nullsFirst;
    int32_t nullByte;  /* 行内 null 标记字节的偏移 */
    uint8_t nullMask;  /* null 标记位 */
};

struct RadixLayout {
    bool valid;
    uint32_t numKeys;
    uint32_t prefixBytes; /* 所有键 (1 + valueBytes) 之和 */
    uint32_t recordWidth; /* align8(prefixBytes) + 8 */
};

struct RadixSortLimits {
    uint32_t minRows = 1024;      /* 小 run 走比较排序更划算 */
    uint32_t maxPrefixBytes = 64; /* 前缀预算，超过则回退 */
};

inline uint32_t RadixAlign8(uint32_t value)
{
    return (value + 7u) & ~7u;
}

inline uint32_t RadixKindBytes(RadixKeyKind kind)
{
    switch (kind) {
        case RadixKeyKind::kInt8:
        case RadixKeyKind::kBool:
            return 1;
        case RadixKeyKind::kInt16:
            return 2;
        case RadixKeyKind::kInt32:
        case RadixKeyKind::kFloat:
            return 4;
        case RadixKeyKind::kInt64:
        case RadixKeyKind::kDouble:
            return 8;
        case RadixKeyKind::kInt128:
            return 16;
        case RadixKeyKind::kVarChar:
            return 0; /* 由调用方指定前缀长度 */
    }
    return 0;
}

/* 生成布局；键描述非法或前缀超预算时 valid=false（调用方回退到比较排序）。 */
inline RadixLayout MakeRadixLayout(
    const RadixKeyDesc *keys, uint32_t numKeys, uint32_t maxPrefixBytes)
{
    RadixLayout layout{false, 0, 0, 0};
    if (keys == nullptr || numKeys == 0 || maxPrefixBytes == 0) {
        return layout;
    }
    uint32_t prefix = 0;
    for (uint32_t i = 0; i < numKeys; ++i) {
        const auto &key = keys[i];
        if (key.valueBytes == 0) {
            return layout;
        }
        if (key.kind != RadixKeyKind::kVarChar && key.valueBytes != RadixKindBytes(key.kind)) {
            return layout;
        }
        const uint64_t next = static_cast<uint64_t>(prefix) + 1 + key.valueBytes;
        if (next > maxPrefixBytes) {
            return layout;
        }
        prefix = static_cast<uint32_t>(next);
    }
    layout.valid = true;
    layout.numKeys = numKeys;
    layout.prefixBytes = prefix;
    layout.recordWidth = RadixAlign8(prefix) + 8;
    return layout;
}

inline bool CanSortRadix(uint32_t numRows, const RadixLayout &layout,
                         const RadixSortLimits &limits = RadixSortLimits{})
{
    return layout.valid && numRows >= limits.minRows;
}

/* ================================================================== */
/* 地址与记录访问                                                      */
/* ================================================================== */

inline uint64_t RadixPackAddress(uint32_t sliceIdx, uint32_t rowIdx)
{
    return (static_cast<uint64_t>(sliceIdx) << 32) | rowIdx;
}

inline uint32_t RadixAddressOffset(uint32_t recordWidth)
{
    return recordWidth - 8;
}

inline uint64_t GetRadixAddress(const uint8_t *record, uint32_t recordWidth)
{
    uint64_t address = 0;
    std::memcpy(&address, record + RadixAddressOffset(recordWidth), sizeof(address));
    return address;
}

inline void SetRadixAddress(uint8_t *record, uint32_t recordWidth, uint64_t address)
{
    std::memcpy(record + RadixAddressOffset(recordWidth), &address, sizeof(address));
}

/* ================================================================== */
/* 保序编码（big-endian）                                              */
/* ================================================================== */

namespace radix_detail {

inline uint16_t Bswap16(uint16_t value)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap16(value);
#else
    return static_cast<uint16_t>((value >> 8) | (value << 8));
#endif
}

inline uint32_t Bswap32(uint32_t value)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap32(value);
#else
    return ((value & 0x000000FFu) << 24) | ((value & 0x0000FF00u) << 8)
        | ((value & 0x00FF0000u) >> 8) | ((value & 0xFF000000u) >> 24);
#endif
}

inline uint64_t Bswap64(uint64_t value)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap64(value);
#else
    return ((value & 0x00000000000000FFull) << 56)
        | ((value & 0x000000000000FF00ull) << 40)
        | ((value & 0x0000000000FF0000ull) << 24)
        | ((value & 0x00000000FF000000ull) << 8)
        | ((value & 0x000000FF00000000ull) >> 8)
        | ((value & 0x0000FF0000000000ull) >> 24)
        | ((value & 0x00FF000000000000ull) >> 40)
        | ((value & 0xFF00000000000000ull) >> 56);
#endif
}

/* -0 -> +0，负数取反，NaN 置为最大：映射后无符号比较等于浮点全序比较。 */
inline uint32_t FloatTotalOrder(uint32_t bits)
{
    if ((bits & 0x7FFFFFFFu) == 0) {
        return 0x80000000u;
    }
    if ((bits & 0x7FFFFFFFu) > 0x7F800000u) {
        return 0xFFFFFFFFu;
    }
    return (bits & 0x80000000u) != 0 ? ~bits : (bits | 0x80000000u);
}

inline uint64_t DoubleTotalOrder(uint64_t bits)
{
    if ((bits & 0x7FFFFFFFFFFFFFFFull) == 0) {
        return 0x8000000000000000ull;
    }
    if ((bits & 0x7FFFFFFFFFFFFFFFull) > 0x7FF0000000000000ull) {
        return 0xFFFFFFFFFFFFFFFFull;
    }
    return (bits & 0x8000000000000000ull) != 0
        ? ~bits
        : (bits | 0x8000000000000000ull);
}

} // namespace radix_detail

/*
 * 把一行编码进 dst：写满 layout.prefixBytes 个字节（含每键 null 标记），
 * 不写地址部分（由调用方 SetRadixAddress）。
 *
 * 语义与 velox PrefixSortEncoder / Omni 的 CompareFlags 对齐：
 *   - null 标记字节位置绝对：nullsFirst 时 null=0x00、非 null=0xFF，
 *     否则反过来；DESC 不改变标记字节。
 *   - DESC 只反转该键的数据字节。
 */
inline void EncodeRadixRow(
    const RadixKeyDesc *keys, uint32_t numKeys, const char *row, uint8_t *dst)
{
    using namespace radix_detail;

    const auto *bytes = reinterpret_cast<const uint8_t *>(row);
    uint32_t off = 0;
    for (uint32_t i = 0; i < numKeys; ++i) {
        const auto &key = keys[i];
        const bool isNull = (bytes[key.nullByte] & key.nullMask) != 0;
        if (isNull) {
            dst[off] = key.nullsFirst ? 0x00 : 0xFF;
            std::memset(dst + off + 1, 0, key.valueBytes);
            off += 1 + key.valueBytes;
            continue;
        }
        dst[off] = key.nullsFirst ? 0xFF : 0x00;
        uint8_t *data = dst + off + 1;
        const uint8_t *src = bytes + key.valueOffset;

        switch (key.kind) {
            case RadixKeyKind::kInt8: {
                data[0] = static_cast<uint8_t>(src[0] ^ 0x80u);
                break;
            }
            case RadixKeyKind::kBool: {
                data[0] = src[0] != 0 ? 1 : 0;
                break;
            }
            case RadixKeyKind::kInt16: {
                uint16_t value;
                std::memcpy(&value, src, 2);
                const uint16_t encoded = Bswap16(
                    static_cast<uint16_t>(value ^ 0x8000u));
                std::memcpy(data, &encoded, 2);
                break;
            }
            case RadixKeyKind::kInt32: {
                uint32_t value;
                std::memcpy(&value, src, 4);
                const uint32_t encoded = Bswap32(value ^ 0x80000000u);
                std::memcpy(data, &encoded, 4);
                break;
            }
            case RadixKeyKind::kInt64: {
                uint64_t value;
                std::memcpy(&value, src, 8);
                const uint64_t encoded =
                    Bswap64(value ^ 0x8000000000000000ull);
                std::memcpy(data, &encoded, 8);
                break;
            }
            case RadixKeyKind::kInt128: {
                uint64_t high;
                uint64_t low;
                std::memcpy(&high, src, 8);
                std::memcpy(&low, src + 8, 8);
                const uint64_t encodedHigh =
                    Bswap64(high ^ 0x8000000000000000ull);
                const uint64_t encodedLow = Bswap64(low);
                std::memcpy(data, &encodedHigh, 8);
                std::memcpy(data + 8, &encodedLow, 8);
                break;
            }
            case RadixKeyKind::kFloat: {
                uint32_t bits;
                std::memcpy(&bits, src, 4);
                const uint32_t encoded = Bswap32(FloatTotalOrder(bits));
                std::memcpy(data, &encoded, 4);
                break;
            }
            case RadixKeyKind::kDouble: {
                uint64_t bits;
                std::memcpy(&bits, src, 8);
                const uint64_t encoded = Bswap64(DoubleTotalOrder(bits));
                std::memcpy(data, &encoded, 8);
                break;
            }
            case RadixKeyKind::kVarChar: {
                RadixVarCharRef ref{};
                std::memcpy(&ref, src, sizeof(ref));
                const uint32_t copy =
                    ref.length < key.valueBytes ? ref.length : key.valueBytes;
                if (copy != 0) {
                    std::memcpy(data, ref.data, copy);
                }
                if (copy < key.valueBytes) {
                    std::memset(data + copy, 0, key.valueBytes - copy);
                }
                break;
            }
        }

        if (!key.ascending) {
            for (uint32_t b = 0; b < key.valueBytes; ++b) {
                data[b] = static_cast<uint8_t>(~data[b]);
            }
        }
        off += 1 + key.valueBytes;
    }
}

/* ================================================================== */
/* 排序与残差比较                                                      */
/* ================================================================== */

/* 返回 OMNI_SUBOP_OK 或错误码；records/temp 由调用方按 numRows *
 * layout.recordWidth 分配。msd=true 用 MSD（公共前缀友好），false 用 LSD
 * （轮数固定、稳定）。 */
inline int32_t SortRadixRecords(
    uint8_t *records, uint8_t *temp, uint32_t numRows,
    const RadixLayout &layout, bool msd = true)
{
    if (!layout.valid || records == nullptr || temp == nullptr) {
        return OMNI_SUBOP_ERR_INVALID_ARG;
    }
    if (numRows <= 1) {
        return OMNI_SUBOP_OK;
    }
    if (msd) {
        return omni_subop_radix_sort_msd(
            records, temp, numRows, layout.prefixBytes, layout.recordWidth, 1);
    }
    return omni_subop_radix_sort_lsd(
        records, temp, numRows, layout.prefixBytes, layout.recordWidth, 1);
}

/* 整行比较器：参数是从 record 中取出的 8 字节地址（引擎用它定位原始行）。 */
using RadixRowCompare = int32_t (*)(void *ctx, uint64_t leftAddress,
                                    uint64_t rightAddress);

namespace radix_detail {

inline int32_t CompareRecords(
    const uint8_t *left, const uint8_t *right, uint32_t recordWidth,
    RadixRowCompare compare, void *ctx)
{
    return compare(ctx, GetRadixAddress(left, recordWidth),
                   GetRadixAddress(right, recordWidth));
}

/* 小分组插入排序（稳定）：每条记录只搬一次，saved 在循环外分配一次。 */
inline void InsertionSortGroup(
    uint8_t *records, uint32_t numRows, uint32_t recordWidth,
    RadixRowCompare compare, void *ctx)
{
    std::vector<uint8_t> saved(recordWidth);
    for (uint32_t i = 1; i < numRows; ++i) {
        uint8_t *current = records + static_cast<uint64_t>(i) * recordWidth;
        std::memcpy(saved.data(), current, recordWidth);
        uint32_t j = i;
        while (j > 0) {
            uint8_t *previous =
                records + static_cast<uint64_t>(j - 1) * recordWidth;
            if (CompareRecords(previous, saved.data(), recordWidth, compare, ctx) <= 0) {
                break;
            }
            std::memcpy(records + static_cast<uint64_t>(j) * recordWidth,
                        previous, recordWidth);
            --j;
        }
        if (j != i) {
            std::memcpy(records + static_cast<uint64_t>(j) * recordWidth,
                        saved.data(), recordWidth);
        }
    }
}

/* 大分组稳定归并排序（用外部 scratch，避免反复分配）。 */
inline void MergeSortGroup(
    uint8_t *records, uint32_t numRows, uint32_t recordWidth,
    RadixRowCompare compare, void *ctx, uint8_t *scratch)
{
    uint8_t *src = records;
    uint8_t *dst = scratch;
    for (uint32_t width = 1; width < numRows; width *= 2) {
        for (uint32_t start = 0; start < numRows; start += 2 * width) {
            const uint32_t mid = start + width < numRows ? start + width : numRows;
            const uint32_t end = start + 2 * width < numRows
                ? start + 2 * width
                : numRows;
            uint32_t left = start;
            uint32_t right = mid;
            uint32_t out = start;
            while (left < mid && right < end) {
                const uint8_t *leftRecord =
                    src + static_cast<uint64_t>(left) * recordWidth;
                const uint8_t *rightRecord =
                    src + static_cast<uint64_t>(right) * recordWidth;
                if (CompareRecords(leftRecord, rightRecord, recordWidth,
                                   compare, ctx) <= 0) {
                    std::memcpy(dst + static_cast<uint64_t>(out) * recordWidth,
                                leftRecord, recordWidth);
                    ++left;
                } else {
                    std::memcpy(dst + static_cast<uint64_t>(out) * recordWidth,
                                rightRecord, recordWidth);
                    ++right;
                }
                ++out;
            }
            while (left < mid) {
                std::memcpy(dst + static_cast<uint64_t>(out) * recordWidth,
                            src + static_cast<uint64_t>(left) * recordWidth,
                            recordWidth);
                ++left;
                ++out;
            }
            while (right < end) {
                std::memcpy(dst + static_cast<uint64_t>(out) * recordWidth,
                            src + static_cast<uint64_t>(right) * recordWidth,
                            recordWidth);
                ++right;
                ++out;
            }
        }
        uint8_t *swap = src;
        src = dst;
        dst = swap;
    }
    if (src != records) {
        std::memcpy(records, src, static_cast<size_t>(numRows) * recordWidth);
    }
}

} // namespace radix_detail

/*
 * 前缀相同的分组用整行比较器做稳定排序：前缀只是"归一化键"，当前缀相同
 * （键值相等、varchar 被截断、或前缀预算截断）时由这个函数保证最终是全序。
 *
 * insertionThreshold：分组不超过该值时用插入排序，否则用稳定归并。
 */
inline void SortEqualPrefixGroups(
    uint8_t *records, uint32_t numRows, const RadixLayout &layout,
    RadixRowCompare compare, void *ctx, uint32_t insertionThreshold = 256)
{
    if (!layout.valid || records == nullptr || compare == nullptr || numRows <= 1) {
        return;
    }
    const uint32_t recordWidth = layout.recordWidth;
    std::unique_ptr<uint8_t[]> scratch;

    uint32_t start = 0;
    while (start < numRows) {
        uint32_t end = start + 1;
        const uint8_t *first = records + static_cast<uint64_t>(start) * recordWidth;
        while (end < numRows
               && std::memcmp(first,
                              records + static_cast<uint64_t>(end) * recordWidth,
                              layout.prefixBytes) == 0) {
            ++end;
        }
        const uint32_t count = end - start;
        if (count > 1) {
            uint8_t *group = records + static_cast<uint64_t>(start) * recordWidth;
            if (count <= insertionThreshold) {
                radix_detail::InsertionSortGroup(
                    group, count, recordWidth, compare, ctx);
            } else {
                if (!scratch) {
                    scratch.reset(new uint8_t[numRows * recordWidth]);
                }
                radix_detail::MergeSortGroup(
                    group, count, recordWidth, compare, ctx, scratch.get());
            }
        }
        start = end;
    }
}

} // namespace sort
} // namespace subop
} // namespace omni

#endif // OMNI_SUBOP_ADAPTER_OMNIRUNTIME_RADIX_SORT_H
