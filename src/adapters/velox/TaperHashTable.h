/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved. */
#pragma once

#include <cstring>
#include <memory>
#include <sstream>
#include <vector>

#include "kernel/taper/TaperHashTable.h"
#include "velox/common/testutil/TestValue.h"
#include "velox/exec/HashTable.h"

namespace facebook::velox::exec {

// Only this bridge accesses native table state. The adapter reuses the original
// decision, value-ID and hashing implementations without exposing all fields.
struct HashTableAdapterAccess {
    template <bool ignoreNullKeys>
    static void Initialize(HashTable<ignoreNullKeys>& table)
    {
        table.sizeBits_ = 0;
    }

    template <bool ignoreNullKeys>
    static void SetMode(HashTable<ignoreNullKeys>& table, BaseHashTable::HashMode mode)
    {
        table.hashMode_ = mode;
        if (mode != BaseHashTable::HashMode::kArray) table.capacity_ = 0;
    }

    template <bool ignoreNullKeys>
    static bool SetArrayMode(HashTable<ignoreNullKeys>& table, int32_t numNew,
        int8_t spillInputStartPartitionBit)
    {
        table.HashTable<ignoreNullKeys>::setHashMode(
            BaseHashTable::HashMode::kArray, numNew, spillInputStartPartitionBit);
        return table.table_ != nullptr;
    }

    template <bool ignoreNullKeys>
    static void SetNativeMode(HashTable<ignoreNullKeys>& table, BaseHashTable::HashMode mode,
        int32_t numNew, int8_t spillInputStartPartitionBit)
    {
        table.HashTable<ignoreNullKeys>::setHashMode(mode, numNew, spillInputStartPartitionBit);
    }

    template <bool ignoreNullKeys>
    static void ReleaseNativeTable(HashTable<ignoreNullKeys>& table)
    {
        if (table.table_ != nullptr) {
            table.rows()->pool()->freeContiguous(table.tableAllocation_);
            table.table_ = nullptr;
        }
    }

    template <bool ignoreNullKeys>
    static void AddGroups(HashTable<ignoreNullKeys>& table, int64_t count)
    {
        table.numDistinct_ += count;
    }

    template <bool ignoreNullKeys>
    static void PopulateNormalizedKeys(HashTable<ignoreNullKeys>& table, HashLookup& lookup)
    {
        table.populateNormalizedKeys(lookup, table.sizeBits_);
    }

    template <bool ignoreNullKeys>
    static bool HashRows(HashTable<ignoreNullKeys>& table, folly::Range<char**> rows,
        bool initNormalizedKeys, raw_vector<uint64_t>& hashes)
    {
        return table.hashRows(rows, initNormalizedKeys, hashes);
    }

    template <bool ignoreNullKeys>
    static bool PrepareJoin(HashTable<ignoreNullKeys>& table,
        std::vector<std::unique_ptr<BaseHashTable>> tables, folly::Executor* executor)
    {
        table.buildExecutor_ = executor;
        table.otherTables_.reserve(tables.size());
        for (auto& other : tables) {
            auto* typed = dynamic_cast<HashTable<ignoreNullKeys>*>(other.get());
            VELOX_CHECK_NOT_NULL(typed);
            other.release();
            table.otherTables_.emplace_back(typed);
        }
        for (size_t i = 0; i < table.rows_->columnTypes().size(); ++i) {
            bool hasNulls = table.rows_->columnHasNulls(i);
            for (auto& other : table.otherTables_) hasNulls |= other->rows()->columnHasNulls(i);
            table.columnHasNulls_.push_back(hasNulls);
        }
        auto mayUseIds = [](const auto& input) {
            if (input.hashMode() == BaseHashTable::HashMode::kHash) return false;
            for (auto& hasher : input.hashers()) if (!hasher->mayUseValueIds()) return false;
            return true;
        };
        bool useIds = mayUseIds(table);
        if (useIds) {
            for (auto& other : table.otherTables_) useIds &= mayUseIds(*other);
            if (useIds) {
                for (auto& other : table.otherTables_) {
                    for (size_t i = 0; i < table.hashers_.size(); ++i) {
                        table.hashers_[i]->merge(*other->hashers_[i]);
                        if (!table.hashers_[i]->mayUseValueIds()) { useIds = false; break; }
                    }
                    if (!useIds) break;
                }
            }
        }
        table.numDistinct_ = table.rows_->numRows();
        for (auto& other : table.otherTables_) table.numDistinct_ += other->rows()->numRows();
        return useIds;
    }

    template <bool ignoreNullKeys>
    static void GenericJoinMode(HashTable<ignoreNullKeys>& table)
    {
        table.hashMode_ = BaseHashTable::HashMode::kHash;
        for (auto& hasher : table.hashers_) hasher->resetStats();
        table.rows_->disableNormalizedKeys();
        ReleaseNativeTable(table);
        table.capacity_ = 0;
    }

    template <bool ignoreNullKeys>
    static bool EqualJoinRows(HashTable<ignoreNullKeys>& table, const char* a, const char* b)
    {
        return table.compareKeys(a, b);
    }

    template <bool ignoreNullKeys>
    static bool EqualJoinProbe(HashTable<ignoreNullKeys>& table, const char* row,
        HashLookup& lookup, vector_size_t input)
    {
        return table.compareKeys(row, lookup, input);
    }

    template <bool ignoreNullKeys>
    static void LinkJoinRows(HashTable<ignoreNullKeys>& table, char* row, char* next)
    {
        if (table.nextOffset_ != 0) {
            if (table.rows_->getNextRowVector(next) != nullptr) {
                VELOX_CHECK(table.rows_->getNextRowVector(row) == table.rows_->getNextRowVector(next));
                return;
            }
            table.pushNext(table.rows_.get(), row, next, &table.rows_->stringAllocator());
        }
    }
};

} // namespace facebook::velox::exec

namespace omni::subop::velox {
namespace taper_detail {
namespace engine = ::facebook::velox;

class Memory {
public:
    explicit Memory(engine::memory::MemoryPool* pool) : pool_(pool) {}
    void* Allocate(size_t bytes)
    {
        auto* data = pool_->allocate(bytes);
        allocatedBytes_ += bytes;
        return data;
    }
    void Free(void* data, size_t bytes)
    {
        if (data != nullptr) {
            pool_->free(data, bytes);
            allocatedBytes_ -= bytes;
        }
    }
    size_t AllocatedBytes() const { return allocatedBytes_; }
private:
    engine::memory::MemoryPool* pool_;
    size_t allocatedBytes_{0};
};

struct Hash {
    size_t operator()(uint64_t value) const { return value; }
};
using Table = ::omni::subop::taper::TaperFlatHashTable<uint64_t, true, Memory, Hash>;

inline char* LoadRow(const char* value)
{
    char* row;
    std::memcpy(&row, value, sizeof(row));
    return row;
}
inline void StoreRow(char* value, char* row) { std::memcpy(value, &row, sizeof(row)); }
} // namespace taper_detail

// Only GroupingSet creates this adapter. All Join factories and methods remain
// in the original engine. Reuse its RowContainer, decoding and string ownership.
template <bool ignoreNullKeys>
class TaperHashAggTable final : public ::facebook::velox::exec::HashTable<ignoreNullKeys> {
    using EngineTable = ::facebook::velox::exec::HashTable<ignoreNullKeys>;
    using BaseHashTable = ::facebook::velox::exec::BaseHashTable;
    using HashLookup = ::facebook::velox::exec::HashLookup;
    using HashMode = BaseHashTable::HashMode;
    using EngineAccess = ::facebook::velox::exec::HashTableAdapterAccess;
    using Table = taper_detail::Table;
    using RowContainer = ::facebook::velox::exec::RowContainer;
    using Row = ::facebook::velox::vector_size_t;

public:
    TaperHashAggTable(
        std::vector<std::unique_ptr<::facebook::velox::exec::VectorHasher>>&& hashers,
        const std::vector<::facebook::velox::exec::Accumulator>& accumulators,
        ::facebook::velox::memory::MemoryPool* pool)
        : EngineTable(std::move(hashers), accumulators, {}, false, false, false, 0, pool)
    {
        EngineAccess::Initialize<ignoreNullKeys>(*this);
    }

    void groupProbe(HashLookup& lookup, int8_t spillInputStartPartitionBit) override
    {
        if (lookup.rows.empty()) return;
        const auto mode = this->hashMode();
        if (mode == HashMode::kArray) {
            EngineTable::groupProbe(lookup, spillInputStartPartitionBit);
            return;
        }
        if (mode == HashMode::kNormalizedKey) {
            EngineAccess::PopulateNormalizedKeys<ignoreNullKeys>(*this, lookup);
        }
        if (!table_) {
            table_ = std::make_unique<Table>(taper_detail::Memory(this->rows_->pool()),
                taper_detail::Hash{}, sizeof(uint64_t), sizeof(char*));
        }
        if (table_->Size() == 0 && table_->Tombstones() == 0) {
            table_->Reserve(lookup.rows.size());
        }
        auto create = [&](Row input, char* value) {
            taper_detail::StoreRow(value, CreateRow(lookup, input));
        };
        candidates_.clear();
        table_->EmplaceBatch(lookup.hashes.data(), lookup.rows.data(), lookup.rows.size(),
            [](Row) { return false; }, create,
            [&](Row input, char* value, bool isNew) {
                lookup.hits[input] = taper_detail::LoadRow(value);
                if (!isNew) candidates_.push_back(input);
            });

        // Compare hash candidates by NK or by full key columns, then reprobe
        // only the inputs with unequal keys.
        size_t mismatches = 0;
        if (mode == HashMode::kNormalizedKey) {
            for (size_t i = 0; i < candidates_.size(); ++i) {
                const Row input = candidates_[i];
                if (RowContainer::normalizedKey(lookup.hits[input]) != lookup.normalizedKeys[input]) {
                    std::swap(candidates_[i], candidates_[mismatches++]);
                }
            }
        } else {
            for (size_t col = 0; col < this->hashers_.size(); ++col) {
                auto& decoded = this->hashers_[col]->decodedVector();
                const auto column = this->rows_->columnAt(col);
                for (size_t i = mismatches; i < candidates_.size(); ++i) {
                    const Row input = candidates_[i];
                    if (!this->rows_->template equals<!ignoreNullKeys>(
                            lookup.hits[input], column, decoded, input)) {
                        std::swap(candidates_[i], candidates_[mismatches++]);
                    }
                }
            }
        }
        for (size_t i = 0; i < mismatches; ++i) {
            const Row input = candidates_[i];
            table_->Emplace(lookup.hashes[input],
                [&](auto, typename Table::ChunkType& chunk, uint8_t slot) {
                    return EqualKeys(taper_detail::LoadRow(table_->GetChunkValue(chunk, slot).buf), lookup, input);
                },
                [&](char* value) { create(input, value); },
                [&](char* value, bool) { lookup.hits[input] = taper_detail::LoadRow(value); });
        }
    }

    void clear(bool freeTable) override
    {
        if (freeTable) {
            if (table_) numRehashes_ += table_->NumRehashes();
            table_.reset();
            std::vector<Row>().swap(candidates_);
        } else {
            if (table_) table_->Reset();
            candidates_.clear();
        }
        EngineTable::clear(freeTable);
    }

    void erase(folly::Range<char**> rows) override
    {
        if (rows.empty()) return;
        if (this->hashMode() == HashMode::kArray) {
            EngineTable::erase(rows);
            return;
        }
        ::facebook::velox::raw_vector<uint64_t> hashes;
        hashes.resize(rows.size());
        VELOX_CHECK(EngineAccess::HashRows<ignoreNullKeys>(*this, rows, false, hashes),
            "Value ids in erase must exist for all keys");
        for (size_t i = 0; i < rows.size(); ++i) {
            VELOX_CHECK_NOT_NULL(table_.get());
            VELOX_CHECK(table_->Erase(hashes[i], [&](char* value) {
                return taper_detail::LoadRow(value) == rows[i];
            }), "Missing Taper group during erase");
        }
        EngineAccess::AddGroups<ignoreNullKeys>(*this, -static_cast<int64_t>(rows.size()));
        this->rows_->eraseRows(rows);
    }

    uint64_t capacity() const override
    {
        return this->hashMode() == HashMode::kArray ? EngineTable::capacity() :
            (table_ ? table_->Capacity() : 0);
    }
    int64_t allocatedBytes() const override
    {
        if (this->hashMode() == HashMode::kArray) {
            return EngineTable::allocatedBytes() + candidates_.capacity() * sizeof(Row);
        }
        return this->rows_->allocatedBytes() + candidates_.capacity() * sizeof(Row) +
            (table_ ? table_->AllocatedBytes() + table_->ScratchBytes() : 0);
    }
    ::facebook::velox::exec::HashTableStats stats() const override
    {
        const auto nativeStats = EngineTable::stats();
        return {static_cast<int64_t>(capacity()),
            nativeStats.numRehashes + static_cast<int64_t>(numRehashes_ + (table_ ? table_->NumRehashes() : 0)),
            static_cast<int64_t>(this->numDistinct()),
            table_ ? static_cast<int64_t>(table_->Tombstones()) : nativeStats.numTombstones};
    }
    uint64_t estimateHashTableSize(uint64_t count) const override
    {
        if (this->hashMode() == HashMode::kArray) return EngineTable::estimateHashTableSize(count);
        return Table::EstimateTableBytes(sizeof(uint64_t), sizeof(char*), count);
    }
    uint64_t hashTableSizeIncrease(int32_t numNewDistinct) const override
    {
        if (this->hashMode() == HashMode::kArray) return EngineTable::hashTableSizeIncrease(numNewDistinct);
        const auto count = this->numDistinct() + std::max<int32_t>(0, numNewDistinct) +
            (table_ ? table_->Tombstones() : 0);
        const auto needed = estimateHashTableSize(count);
        const auto current = table_ ? table_->AllocatedBytes() : 0;
        return needed > current ? needed - current : 0;
    }

    void extractColumn(folly::Range<char* const*> rows, int32_t column,
        const ::facebook::velox::VectorPtr& result) override
    {
        ::facebook::velox::exec::RowContainer::extractColumn(rows.data(), rows.size(),
            this->rows_->columnAt(column), this->rows_->columnHasNulls(column), result);
    }

    std::string toString() override
    {
        std::ostringstream out;
        out << "SubOp Taper HashAgg: " << this->numDistinct() << " groups, "
            << capacity() << " slots, " << allocatedBytes() << " bytes, "
            << BaseHashTable::modeString(this->hashMode());
        return out.str();
    }

protected:
    void setHashMode(HashMode mode, int32_t numNew, int8_t spillInputStartPartitionBit) override
    {
        VELOX_CHECK(this->hashMode() != HashMode::kHash);
        if (mode == HashMode::kArray) {
            const bool hasNativeTable = EngineAccess::SetArrayMode<ignoreNullKeys>(
                *this, numNew, spillInputStartPartitionBit);
            if (this->hashMode() == HashMode::kArray) {
                if (table_) numRehashes_ += table_->NumRehashes();
                table_.reset();
                candidates_.clear();
            } else if (hasNativeTable) {
                // Native rehash or a test hook may have selected a fallback.
                EngineAccess::SetMode<ignoreNullKeys>(*this, this->hashMode());
                RebuildTable(numNew, spillInputStartPartitionBit);
            }
            return;
        }
        ::facebook::velox::common::testutil::TestValue::adjust(
            "facebook::velox::exec::HashTable::setHashMode", &mode);
        if (mode == HashMode::kArray) {
            setHashMode(mode, numNew, spillInputStartPartitionBit);
            return;
        }
        if (mode == HashMode::kHash) {
            for (auto& hasher : this->hashers_) hasher->resetStats();
            this->rows_->disableNormalizedKeys();
        }
        EngineAccess::SetMode<ignoreNullKeys>(*this, mode);
        RebuildTable(numNew, spillInputStartPartitionBit);
    }

private:
    void RebuildTable(int32_t numNew, int8_t spillInputStartPartitionBit)
    {
        auto table = std::make_unique<Table>(taper_detail::Memory(this->rows_->pool()),
            taper_detail::Hash{}, sizeof(uint64_t), sizeof(char*));
        table->Reserve(this->rows_->numRows() + std::max<int32_t>(0, numNew));

        // Re-encode stored rows through the original VectorHashers. A changed
        // range or multiplier changes normalized keys, not just their positions.
        constexpr int32_t kBatchSize = 1024;
        char* groups[kBatchSize];
        ::facebook::velox::exec::RowContainerIterator iterator;
        ::facebook::velox::raw_vector<uint64_t> hashes;
        int32_t count;
        while ((count = this->rows_->listRows(&iterator, kBatchSize, groups)) != 0) {
            hashes.resize(count);
            if (!EngineAccess::HashRows<ignoreNullKeys>(*this, folly::Range<char**>(groups, count), true, hashes)) {
                // Match the engine's fallback when existing rows cannot be encoded.
                this->forceGenericHashMode(spillInputStartPartitionBit);
                return;
            }
            for (int32_t i = 0; i < count; ++i) {
                // Existing groups stay distinct even when their full hashes collide.
                table->Emplace(hashes[i], [](auto, auto&, uint8_t) { return false; },
                    [&](char* value) { taper_detail::StoreRow(value, groups[i]); }, [](char*, bool) {});
            }
        }
        if (table_) numRehashes_ += table_->NumRehashes();
        if (this->rows_->numRows() != 0) ++numRehashes_;
        table_ = std::move(table);
        EngineAccess::ReleaseNativeTable<ignoreNullKeys>(*this);
        candidates_.clear();
    }

    char* CreateRow(HashLookup& lookup, Row input)
    {
        auto* row = this->rows_->newRow();
        for (size_t col = 0; col < this->hashers_.size(); ++col) {
            this->rows_->store(this->hashers_[col]->decodedVector(), input, row, col);
        }
        if (this->hashMode() == HashMode::kNormalizedKey) {
            RowContainer::normalizedKey(row) = lookup.normalizedKeys[input];
        }
        lookup.newGroups.push_back(input);
        EngineAccess::AddGroups<ignoreNullKeys>(*this, 1);
        return row;
    }

    bool EqualKeys(const char* row, HashLookup& lookup, Row input)
    {
        if (this->hashMode() == HashMode::kNormalizedKey) {
            return RowContainer::normalizedKey(const_cast<char*>(row)) == lookup.normalizedKeys[input];
        }
        for (size_t col = 0; col < this->hashers_.size(); ++col) {
            if (!this->rows_->template equals<!ignoreNullKeys>(row,
                    this->rows_->columnAt(col), lookup.hashers[col]->decodedVector(), input)) return false;
        }
        return true;
    }

    std::unique_ptr<Table> table_;
    std::vector<Row> candidates_;
    uint64_t numRehashes_{0};
};

template <bool ignoreNullKeys>
std::unique_ptr<::facebook::velox::exec::BaseHashTable> CreateTaperHashAgg(
    std::vector<std::unique_ptr<::facebook::velox::exec::VectorHasher>>&& hashers,
    const std::vector<::facebook::velox::exec::Accumulator>& accumulators,
    ::facebook::velox::memory::MemoryPool* pool)
{
    return std::make_unique<TaperHashAggTable<ignoreNullKeys>>(std::move(hashers), accumulators, pool);
}

// Join keeps the engine's RowContainers, duplicate chains, probed flags, value-ID
// selection, spill and output paths. Only the generic hash index is shared Taper.
// Array/NK and the multi-driver fallback match the embedded Taper integration.
template <bool ignoreNullKeys>
class TaperJoinHashTable final : public ::facebook::velox::exec::HashTable<ignoreNullKeys> {
    using EngineTable = ::facebook::velox::exec::HashTable<ignoreNullKeys>;
    using BaseHashTable = ::facebook::velox::exec::BaseHashTable;
    using HashLookup = ::facebook::velox::exec::HashLookup;
    using HashMode = BaseHashTable::HashMode;
    using Access = ::facebook::velox::exec::HashTableAdapterAccess;
    using Row = ::facebook::velox::vector_size_t;
    using Table = taper_detail::Table;
    // Match the embedded Join's 48-bit RowContainer pointers and 8-slot chunks.
    static constexpr size_t kRowPointerBytes = 6;
    struct Candidate { Row input; char* row; };
public:
    using EngineTable::EngineTable;

    static std::unique_ptr<EngineTable> createForJoin(
        std::vector<std::unique_ptr<::facebook::velox::exec::VectorHasher>>&& hashers,
        const std::vector<::facebook::velox::TypePtr>& dependentTypes,
        bool allowDuplicates, bool hasProbedFlag,
        uint32_t minTableSizeForParallelJoinBuild, ::facebook::velox::memory::MemoryPool* pool)
    {
        return std::make_unique<TaperJoinHashTable>(std::move(hashers),
            std::vector<::facebook::velox::exec::Accumulator>{}, dependentTypes,
            allowDuplicates, true, hasProbedFlag, minTableSizeForParallelJoinBuild, pool);
    }

    void setTaperEnabled(bool enabled) override { enabled_ = enabled; }

    void prepareJoinTable(std::vector<std::unique_ptr<BaseHashTable>> tables,
        int8_t spillInputStartPartitionBit, folly::Executor* executor = nullptr) override
    {
        if (!enabled_) {
            EngineTable::prepareJoinTable(std::move(tables), spillInputStartPartitionBit, executor);
            return;
        }
        if (Access::PrepareJoin(*this, std::move(tables), executor)) {
            this->decideHashMode(0, spillInputStartPartitionBit);
        } else {
            setHashMode(HashMode::kHash, 0, spillInputStartPartitionBit);
        }
    }

    void joinProbe(HashLookup& lookup) override
    {
        if (!table_) { EngineTable::joinProbe(lookup); return; }
        candidates_.clear();
        table_->ProbeBatch(lookup.hashes.data(), lookup.rows.data(), lookup.rows.size(),
            [](Row) { return false; },
            [&](Row row, char*) { lookup.hits[row] = nullptr; },
            [&](Row row, char* value, bool) {
                lookup.hits[row] = LoadRow(value);
                candidates_.push_back({row, lookup.hits[row]});
            });
        for (const auto& candidate : candidates_) {
            const auto row = candidate.input;
            if (Access::EqualJoinProbe(*this, candidate.row, lookup, row)) continue;
            table_->Probe(lookup.hashes[row],
                [&](auto, typename Table::ChunkType& chunk, uint8_t slot) {
                    return Access::EqualJoinProbe(*this, LoadRow(table_->GetChunkValue(chunk, slot).buf), lookup, row);
                },
                [&](char*) { lookup.hits[row] = nullptr; },
                [&](char* value, bool) { lookup.hits[row] = LoadRow(value); });
        }
    }

    void clear(bool freeTable) override
    {
        table_.reset();
        if (freeTable) std::vector<Candidate>().swap(candidates_);
        else candidates_.clear();
        EngineTable::clear(freeTable);
    }

    uint64_t capacity() const override { return table_ ? table_->Capacity() : EngineTable::capacity(); }
    int64_t allocatedBytes() const override
    {
        return EngineTable::allocatedBytes() + candidates_.capacity() * sizeof(Candidate) +
            (table_ ? table_->AllocatedBytes() + table_->ScratchBytes() : 0);
    }
    uint64_t estimateHashTableSize(uint64_t count) const override
    {
        // Before mode selection, also cover a possible native array/NK table.
        return enabled_ ? std::max(EngineTable::estimateHashTableSize(count),
            Table::EstimateTableBytes(sizeof(uint64_t), kRowPointerBytes, count)) :
            EngineTable::estimateHashTableSize(count);
    }
    uint64_t hashTableSizeIncrease(int32_t numNew) const override
    {
        if (!table_) return EngineTable::hashTableSizeIncrease(numNew);
        const auto needed = Table::EstimateTableBytes(sizeof(uint64_t), kRowPointerBytes,
            table_->Size() + std::max<int32_t>(0, numNew));
        return needed > table_->AllocatedBytes() ? needed - table_->AllocatedBytes() : 0;
    }
    ::facebook::velox::exec::HashTableStats stats() const override
    {
        auto stats = EngineTable::stats();
        if (table_) {
            stats.capacity = table_->Capacity();
            stats.numRehashes += table_->NumRehashes();
        }
        return stats;
    }
    std::string toString() override
    {
        if (!table_) return EngineTable::toString();
        return "SubOp Taper HashJoin: " + std::to_string(this->numDistinct()) + " build rows";
    }

protected:
    void setHashMode(HashMode mode, int32_t numNew, int8_t spillInputStartPartitionBit) override
    {
        if (!enabled_ || mode != HashMode::kHash) {
            Access::SetNativeMode(*this, mode, numNew, spillInputStartPartitionBit);
            return;
        }
        Access::GenericJoinMode(*this);
        table_ = std::make_unique<Table>(taper_detail::Memory(this->rows_->pool()),
            taper_detail::Hash{}, sizeof(uint64_t), kRowPointerBytes);
        table_->Reserve(this->numDistinct());
        constexpr int32_t kBatchSize = 1024;
        char* rows[kBatchSize];
        ::facebook::velox::raw_vector<uint64_t> hashes;
        for (auto* container : this->allRows()) {
            ::facebook::velox::exec::RowContainerIterator iterator;
            int32_t count;
            while ((count = container->listRows(&iterator, kBatchSize, rows)) != 0) {
                hashes.resize(count);
                VELOX_CHECK(Access::HashRows(*this, folly::Range<char**>(rows, count), false, hashes));
                candidates_.clear();
                table_->EmplaceBatch(hashes.data(), count, [](uint32_t) { return false; },
                    [&](uint32_t i, char* value) { StoreRow(value, rows[i]); },
                    [&](uint32_t i, char* value, bool isNew) {
                        if (!isNew) candidates_.push_back({static_cast<Row>(i), LoadRow(value)});
                    });
                for (const auto& candidate : candidates_) {
                    auto* inserted = rows[candidate.input];
                    if (Access::EqualJoinRows(*this, candidate.row, inserted)) {
                        Access::LinkJoinRows(*this, candidate.row, inserted);
                        continue;
                    }
                    table_->Emplace(hashes[candidate.input],
                        [&](auto, typename Table::ChunkType& chunk, uint8_t slot) {
                            return Access::EqualJoinRows(*this, LoadRow(table_->GetChunkValue(chunk, slot).buf), inserted);
                        },
                        [&](char* value) { StoreRow(value, inserted); },
                        [&](char* value, bool isNew) {
                            if (!isNew) Access::LinkJoinRows(*this, LoadRow(value), inserted);
                        });
                }
            }
        }
    }

private:
    static char* LoadRow(const char* value)
    {
        uintptr_t row = 0;
        std::memcpy(&row, value, kRowPointerBytes);
        return reinterpret_cast<char*>(row);
    }
    static void StoreRow(char* value, char* row) { std::memcpy(value, &row, kRowPointerBytes); }
    bool enabled_{true};
    std::unique_ptr<Table> table_;
    std::vector<Candidate> candidates_;
};

} // namespace omni::subop::velox
