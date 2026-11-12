/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: velox sort plugin
 *
 * OmniSubOperator sort micro-operator plugin for velox.
 *
 * velox does not carry the spill radix sort implementation: the algorithm
 * lives in OmniSubOperator (radix_sort kernel) and is reached from here. The
 * plugin installs two hooks declared in velox's neutral seam header
 * velox/exec/SortHooks.h (velox itself has no micro-operator naming):
 *
 *   1. SortBufferQuickSortHook  - SortBuffer::noMoreInput (in-memory sort,
 *      replaces PrefixSort::sort). Path:
 *        hook -> adapter (QuickSortPrefix) -> kernel omni_subop_quick_sort
 *
 *   2. SpillerSortHook  - SpillerBase::ensureSorted (spilled run sort,
 *      replaces PrefixSort::sort / gfx::timsort). Path:
 *        hook -> adapter (SpillRadixSortViaKernel)
 *             -> kernel omni_subop_radix_sort_lsd (+ residual group sort)
 *
 * Both hooks normalize the sort keys exactly like velox's PrefixSortEncoder
 * (null byte at an absolute position, big-endian sign-flipped integers,
 * total-order floats, DESC data inversion) and fall back to the native velox
 * path by returning false whenever the key layout is unsupported.
 *
 * Allocation: the temporary record/scratch buffers come from the caller's
 * memory pool (SortBuffer's pool, or memory::spillMemoryPool() for spills), so
 * the memory is accounted and capped by velox. An exhausted pool raises
 * VeloxRuntimeError(kMemAllocError), which is handled by velox's existing
 * fallback (the caller keeps its native sort path).
 *
 * Registration: the plugin exports the Gluten UDF entry points
 * (registerUdf / getNumUdf / getUdfEntries) plus the explicit
 * omniSubOpSortPlugin* symbols; both are safe to call more than once.
 */

#include "velox/exec/SortHooks.h"

#include "adapters/velox/sort/QuickSort.h"
#include "adapters/velox/sort/SpillRadixSort.h"
#include "kernel/sort/common.h"

#include "velox/common/base/CompareFlags.h"
#include "velox/common/base/PrefixSortConfig.h"
#include "velox/common/memory/MemoryPool.h"
#include "velox/exec/RowContainer.h"
#include "velox/type/StringView.h"
#include "velox/type/Type.h"

#if defined(__linux__)
#include <dlfcn.h>
#include <link.h>
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

using facebook::velox::CompareFlags;
using facebook::velox::StringView;
using facebook::velox::TypeKind;
using facebook::velox::common::PrefixSortConfig;
using facebook::velox::exec::SortBufferQuickSortHook;
using facebook::velox::exec::SpillerSortHook;
using facebook::velox::exec::RowContainer;
using facebook::velox::memory::MemoryPool;
using omni::subop::sort::QuickSortPrefix;
using omni::subop::sort::SpillRadixSortViaKernel;

/* ------------------------------------------------------------------ */
/* Load the host velox with RTLD_GLOBAL so the plugin can call its      */
/* (hidden-visibility) symbols, e.g. RowContainer::compareRows.         */
/* ------------------------------------------------------------------ */

#if defined(__linux__)
int PromoteVeloxLibrary(struct dl_phdr_info* info, size_t /* size */, void* /* data */)
{
    const char* name = info->dlpi_name;
    if (name != nullptr && name[0] != '\0' && std::strstr(name, "velox") != nullptr) {
        dlopen(name, RTLD_LAZY | RTLD_GLOBAL | RTLD_NOLOAD);
    }
    return 0;
}

void PromoteLoadedVeloxToGlobalScope()
{
    dl_iterate_phdr(&PromoteVeloxLibrary, nullptr);
}
#else
void PromoteLoadedVeloxToGlobalScope()
{
}
#endif

/* ------------------------------------------------------------------ */
/* Key layout + normalized-key encoding (PrefixSortEncoder rules)      */
/* ------------------------------------------------------------------ */

enum class KeyKind { kInt8, kInt16, kInt32, kInt64, kFloat, kDouble, kVarchar };

struct KeyDesc {
    int32_t nullByte;
    uint8_t nullMask;
    int32_t dataOffset;
    bool ascending;
    bool nullsFirst;
    KeyKind kind;
    uint32_t dataBytes; /* encoded payload size of this key */
};

struct EncodeCtx {
    const RowContainer* container;
    std::vector<KeyDesc> keys;
    uint32_t prefixBytes;
};

bool BuildEncodeCtx(
    const RowContainer* container,
    const std::vector<CompareFlags>& compareFlags,
    uint32_t maxStringPrefixLength,
    uint32_t maxNormalizedKeyBytes,
    EncodeCtx& out)
{
    if (container == nullptr) {
        return false;
    }
    const auto& keyTypes = container->keyTypes();
    if (keyTypes.empty() || keyTypes.size() != compareFlags.size()) {
        return false;
    }

    uint32_t total = 0;
    out.keys.clear();
    out.keys.reserve(keyTypes.size());
    for (size_t i = 0; i < keyTypes.size(); ++i) {
        KeyDesc desc{};
        desc.ascending = compareFlags[i].ascending;
        desc.nullsFirst = compareFlags[i].nullsFirst;

        const auto column = container->columnAt(static_cast<int32_t>(i));
        desc.nullByte = column.nullByte();
        desc.nullMask = column.nullMask();
        desc.dataOffset = column.offset();

        switch (keyTypes[i]->kind()) {
            case TypeKind::TINYINT:
                desc.kind = KeyKind::kInt8;
                desc.dataBytes = 1;
                break;
            case TypeKind::SMALLINT:
                desc.kind = KeyKind::kInt16;
                desc.dataBytes = 2;
                break;
            case TypeKind::INTEGER:
                desc.kind = KeyKind::kInt32;
                desc.dataBytes = 4;
                break;
            case TypeKind::BIGINT:
                desc.kind = KeyKind::kInt64;
                desc.dataBytes = 8;
                break;
            case TypeKind::REAL:
                desc.kind = KeyKind::kFloat;
                desc.dataBytes = 4;
                break;
            case TypeKind::DOUBLE:
                desc.kind = KeyKind::kDouble;
                desc.dataBytes = 8;
                break;
            case TypeKind::VARCHAR:
            case TypeKind::VARBINARY:
                desc.kind = KeyKind::kVarchar;
                desc.dataBytes = maxStringPrefixLength;
                break;
            default:
                return false; /* unsupported key type -> native path */
        }
        total += 1 + desc.dataBytes; /* null byte + payload */
        out.keys.push_back(desc);
    }

    if (total == 0 || total > maxNormalizedKeyBytes) {
        return false;
    }
    out.prefixBytes = total;
    out.container = container;
    return true;
}

uint16_t Bswap16(uint16_t v)
{
    return static_cast<uint16_t>((v >> 8) | (v << 8));
}

uint32_t Bswap32(uint32_t v)
{
    return __builtin_bswap32(v);
}

uint64_t Bswap64(uint64_t v)
{
    return __builtin_bswap64(v);
}

/* Total-order mapping for doubles/floats: -0 -> +0, negative -> ~bits,
 * NaN -> largest. */
uint64_t DoubleTotalOrder(uint64_t bits)
{
    if (bits == 0x8000000000000000ULL) {
        bits = 0;
    }
    if ((bits & 0x8000000000000000ULL) != 0) {
        bits = ~bits;
    }
    if (bits > 0x7FF0000000000000ULL) {
        bits = 0x7FFFFFFFFFFFFFFFULL;
    }
    return bits;
}

uint32_t FloatTotalOrder(uint32_t bits)
{
    if (bits == 0x80000000u) {
        bits = 0;
    }
    if ((bits & 0x80000000u) != 0) {
        bits = ~bits;
    }
    if (bits > 0x7F800000u) {
        bits = 0x7FFFFFFFu;
    }
    return bits;
}

void EncodeRow(void* ctx, char* row, uint8_t* dst)
{
    auto* c = static_cast<EncodeCtx*>(ctx);
    const auto* bytes = reinterpret_cast<const uint8_t*>(row);
    uint32_t off = 0;
    for (const auto& key : c->keys) {
        const bool isNull = (bytes[key.nullByte] & key.nullMask) != 0;
        if (isNull) {
            /* Null position is absolute: DESC does not invert the null byte. */
            dst[off] = key.nullsFirst ? 0x00 : 0xFF;
            std::memset(dst + off + 1, 0, key.dataBytes);
            off += 1 + key.dataBytes;
            continue;
        }
        dst[off] = key.nullsFirst ? 0xFF : 0x00;
        uint8_t* data = dst + off + 1;
        const uint8_t* src = bytes + key.dataOffset;

        switch (key.kind) {
            case KeyKind::kInt8: {
                int8_t v;
                std::memcpy(&v, src, 1);
                data[0] = static_cast<uint8_t>(
                    static_cast<uint8_t>(v) ^ 0x80u);
                break;
            }
            case KeyKind::kInt16: {
                int16_t v;
                std::memcpy(&v, src, 2);
                const uint16_t e =
                    Bswap16(static_cast<uint16_t>(v) ^ 0x8000u);
                std::memcpy(data, &e, 2);
                break;
            }
            case KeyKind::kInt32: {
                int32_t v;
                std::memcpy(&v, src, 4);
                const uint32_t e =
                    Bswap32(static_cast<uint32_t>(v) ^ 0x80000000u);
                std::memcpy(data, &e, 4);
                break;
            }
            case KeyKind::kInt64: {
                int64_t v;
                std::memcpy(&v, src, 8);
                const uint64_t e =
                    Bswap64(static_cast<uint64_t>(v) ^ 0x8000000000000000ULL);
                std::memcpy(data, &e, 8);
                break;
            }
            case KeyKind::kFloat: {
                float v;
                std::memcpy(&v, src, 4);
                uint32_t bits;
                std::memcpy(&bits, &v, 4);
                const uint32_t e = Bswap32(FloatTotalOrder(bits));
                std::memcpy(data, &e, 4);
                break;
            }
            case KeyKind::kDouble: {
                double v;
                std::memcpy(&v, src, 8);
                uint64_t bits;
                std::memcpy(&bits, &v, 8);
                const uint64_t e = Bswap64(DoubleTotalOrder(bits));
                std::memcpy(data, &e, 8);
                break;
            }
            case KeyKind::kVarchar: {
                const auto sv = *reinterpret_cast<const StringView*>(src);
                const uint32_t copy =
                    std::min<uint32_t>(static_cast<uint32_t>(sv.size()),
                                       key.dataBytes);
                std::memcpy(data, sv.data(), copy);
                if (copy < key.dataBytes) {
                    std::memset(data + copy, 0, key.dataBytes - copy);
                }
                break;
            }
        }

        if (!key.ascending) {
            /* DESC: invert the data bytes; the null byte stays absolute. */
            for (uint32_t b = 0; b < key.dataBytes; ++b) {
                data[b] = static_cast<uint8_t>(~data[b]);
            }
        }
        off += 1 + key.dataBytes;
    }
}

/* Residual comparison (multi-key ties / long VARCHAR): full row compare. */
struct ResidualCtx {
    const RowContainer* container;
    const std::vector<CompareFlags>* flags;
};

int32_t ResidualCompare(void* ctx, char* left, char* right)
{
    auto* c = static_cast<ResidualCtx*>(ctx);
    return c->container->compareRows(left, right, *c->flags);
}

/* ------------------------------------------------------------------ */
/* Record buffer helpers                                               */
/* ------------------------------------------------------------------ */

uint32_t RecordWidth(uint32_t prefixBytes)
{
    return ((prefixBytes + 7) / 8) * 8 + 8; /* prefix | padding | row pointer */
}

void BuildRecords(
    char** rowPointers, uint32_t numRows, uint32_t rowWidth,
    EncodeCtx& encodeCtx, uint8_t* buffer)
{
    for (uint32_t i = 0; i < numRows; ++i) {
        uint8_t* rec = buffer + static_cast<uint64_t>(i) * rowWidth;
        EncodeRow(&encodeCtx, rowPointers[i], rec);
        std::memset(rec + encodeCtx.prefixBytes, 0,
                    rowWidth - encodeCtx.prefixBytes - 8);
        std::memcpy(rec + rowWidth - 8, &rowPointers[i], 8);
    }
}

char* RecordRowPointer(const uint8_t* rec, uint32_t rowWidth)
{
    char* row = nullptr;
    std::memcpy(&row, rec + rowWidth - 8, 8);
    return row;
}

/*
 * Sorts the equal-prefix groups of a record buffer with the engine's full row
 * comparison (stable insertion sort, matching the groups produced by the
 * prefix-only sort).
 */
void SortResidualGroups(
    uint8_t* buffer, uint32_t numRows, uint32_t rowWidth, uint32_t prefixBytes,
    void* residualCtx, int32_t (*residualCompare)(void*, char*, char*))
{
    std::vector<uint8_t> keyRec(rowWidth);
    uint32_t groupStart = 0;
    for (uint32_t i = 1; i <= numRows; ++i) {
        const bool groupEnds = (i == numRows) ||
            std::memcmp(buffer + static_cast<uint64_t>(i - 1) * rowWidth,
                        buffer + static_cast<uint64_t>(i) * rowWidth,
                        prefixBytes) != 0;
        if (!groupEnds) {
            continue;
        }
        if (i - groupStart > 1) {
            for (uint32_t j = groupStart + 1; j < i; ++j) {
                std::memcpy(keyRec.data(),
                            buffer + static_cast<uint64_t>(j) * rowWidth,
                            rowWidth);
                char* keyRow = RecordRowPointer(keyRec.data(), rowWidth);

                int32_t k = static_cast<int32_t>(j) - 1;
                while (k >= static_cast<int32_t>(groupStart)) {
                    char* prevRow = RecordRowPointer(
                        buffer + static_cast<uint64_t>(k) * rowWidth, rowWidth);
                    if (residualCompare(residualCtx, prevRow, keyRow) <= 0) {
                        break;
                    }
                    std::memcpy(buffer + static_cast<uint64_t>(k + 1) * rowWidth,
                                buffer + static_cast<uint64_t>(k) * rowWidth,
                                rowWidth);
                    --k;
                }
                std::memcpy(buffer + static_cast<uint64_t>(k + 1) * rowWidth,
                            keyRec.data(), rowWidth);
            }
        }
        groupStart = i;
    }
}

/* ------------------------------------------------------------------ */
/* Pool-backed allocator for the adapter buffers                       */
/* ------------------------------------------------------------------ */

struct PoolAllocCtx {
    MemoryPool* pool;
};

uint8_t* PoolAllocate(void* ctx, uint64_t bytes)
{
    auto* c = static_cast<PoolAllocCtx*>(ctx);
    return static_cast<uint8_t*>(c->pool->allocate(static_cast<int64_t>(bytes)));
}

void PoolFree(void* ctx, uint8_t* p, uint64_t bytes)
{
    auto* c = static_cast<PoolAllocCtx*>(ctx);
    c->pool->free(p, static_cast<int64_t>(bytes));
}

/* ------------------------------------------------------------------ */
/* Hook 1: in-memory sort (SortBuffer)                                 */
/* ------------------------------------------------------------------ */

bool SortBufferQuickSortHookImpl(
    const RowContainer* container,
    const std::vector<CompareFlags>& compareFlags,
    const PrefixSortConfig& config,
    MemoryPool* pool,
    char** rowPointers,
    uint32_t numRows)
{
    if (numRows < 2) {
        return true; /* trivially sorted */
    }
    if (container == nullptr || rowPointers == nullptr || pool == nullptr) {
        return false;
    }

    EncodeCtx encCtx{};
    if (!BuildEncodeCtx(
            container, compareFlags, config.maxStringPrefixLength,
            config.maxNormalizedKeyBytes, encCtx)) {
        return false;
    }

    const uint32_t rowWidth = RecordWidth(encCtx.prefixBytes);
    const uint64_t bytes = static_cast<uint64_t>(numRows) * rowWidth;
    PoolAllocCtx allocCtx{pool};
    auto* buffer = PoolAllocate(&allocCtx, bytes);
    if (buffer == nullptr) {
        return false;
    }

    BuildRecords(rowPointers, numRows, rowWidth, encCtx, buffer);

    std::vector<char> swapBuffer(rowWidth);
    const int32_t rc = QuickSortPrefix(
        reinterpret_cast<char*>(buffer),
        reinterpret_cast<char*>(buffer) + bytes,
        rowWidth, swapBuffer.data(), encCtx.prefixBytes);
    if (rc != OMNI_SUBOP_OK) {
        PoolFree(&allocCtx, buffer, bytes);
        return false;
    }

    ResidualCtx residualCtx{container, &compareFlags};
    SortResidualGroups(
        buffer, numRows, rowWidth, encCtx.prefixBytes, &residualCtx,
        &ResidualCompare);

    for (uint32_t i = 0; i < numRows; ++i) {
        rowPointers[i] = RecordRowPointer(
            buffer + static_cast<uint64_t>(i) * rowWidth, rowWidth);
    }
    PoolFree(&allocCtx, buffer, bytes);
    return true;
}

/* ------------------------------------------------------------------ */
/* Hook 2: spill-run sort (SpillerBase::ensureSorted)                  */
/* ------------------------------------------------------------------ */

bool SpillerSortHookImpl(
    const RowContainer* container,
    const std::vector<CompareFlags>& compareFlags,
    const PrefixSortConfig* config,
    MemoryPool* pool,
    char** rowPointers,
    uint32_t numRows)
{
    /* No prefix-sort config means the query opted out of normalized-key
     * sorting; keep velox's gfx::timsort path. */
    if (config == nullptr || numRows < 2) {
        return false;
    }
    if (container == nullptr || rowPointers == nullptr || pool == nullptr) {
        return false;
    }

    EncodeCtx encCtx{};
    if (!BuildEncodeCtx(
            container, compareFlags, config->maxStringPrefixLength,
            config->maxNormalizedKeyBytes, encCtx)) {
        return false;
    }

    /* The adapter sorts its own row-pointer vector in place; copy the caller's
     * pointers in and write the sorted order back afterwards. */
    std::vector<char*> rows(rowPointers, rowPointers + numRows);
    ResidualCtx residualCtx{container, &compareFlags};
    PoolAllocCtx allocCtx{pool};
    const omni::subop::sort::RadixBufferAllocator allocator{
        &allocCtx, &PoolAllocate, &PoolFree};

    const int32_t rc = SpillRadixSortViaKernel(
        rows, encCtx.prefixBytes, &EncodeRow, &encCtx,
        1 /* ascending; per-key DESC handled by the encoder */,
        &ResidualCompare, &residualCtx, allocator);
    if (rc != OMNI_SUBOP_OK) {
        return false;
    }

    std::memcpy(rowPointers, rows.data(), numRows * sizeof(char*));
    return true;
}

/* ------------------------------------------------------------------ */
/* Registration                                                        */
/* ------------------------------------------------------------------ */

void RegisterSortHooks()
{
    PromoteLoadedVeloxToGlobalScope();
    facebook::velox::exec::setQuickSortHook(&SortBufferQuickSortHookImpl);
    facebook::velox::exec::setSpillerSortHook(&SpillerSortHookImpl);
}

void UnregisterSortHooks()
{
    facebook::velox::exec::setQuickSortHook(nullptr);
    facebook::velox::exec::setSpillerSortHook(nullptr);
}

} // namespace

/* ------------------------------------------------------------------ */
/* Gluten UDF ABI entry points                                         */
/* ------------------------------------------------------------------ */

namespace facebook {
namespace velox {
namespace exec {

void registerOmniSubOpSort()
{
    RegisterSortHooks();
}

void unregisterOmniSubOpSort()
{
    UnregisterSortHooks();
}

bool isOmniSubOpSortRegistered()
{
    return quickSortHook() == &SortBufferQuickSortHookImpl
        && spillerSortHook() == &SpillerSortHookImpl;
}

} // namespace exec
} // namespace velox
} // namespace facebook

namespace gluten {
struct UdfEntry;
}

extern "C" int getNumUdf()
{
    return 0;
}

extern "C" void getUdfEntries(gluten::UdfEntry* /* udfEntries */)
{
}

extern "C" void registerUdf()
{
    facebook::velox::exec::registerOmniSubOpSort();
}

extern "C" int omniSubOpSortPluginRegister()
{
    facebook::velox::exec::registerOmniSubOpSort();
    return 0;
}

extern "C" int omniSubOpSortPluginUnregister()
{
    facebook::velox::exec::unregisterOmniSubOpSort();
    return 0;
}

extern "C" int omniSubOpSortPluginIsRegistered()
{
    return facebook::velox::exec::isOmniSubOpSortRegistered() ? 1 : 0;
}
