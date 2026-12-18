/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved. */
#include "kernel/taper/TaperHashTable.h"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <random>
#include <unordered_map>
#include <unordered_set>

namespace {
void Check(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}
struct Allocations {
    std::unordered_map<void*, size_t> blocks;
    size_t bytes{0};
    bool failNext{false};
};
class Memory {
public:
    explicit Memory(std::shared_ptr<Allocations> allocations) : allocations_(std::move(allocations)) {}
    void* Allocate(size_t bytes)
    {
        if (allocations_->failNext) {
            allocations_->failNext = false;
            throw std::bad_alloc();
        }
        auto* data = new char[bytes];
        allocations_->blocks.emplace(data, bytes);
        allocations_->bytes += bytes;
        return data;
    }
    void Free(void* data, size_t bytes)
    {
        const auto found = allocations_->blocks.find(data);
        if (found == allocations_->blocks.end() || found->second != bytes) std::abort();
        allocations_->bytes -= bytes;
        allocations_->blocks.erase(found);
        delete[] static_cast<char*>(data);
    }
    size_t AllocatedBytes() const { return allocations_->bytes; }
private:
    std::shared_ptr<Allocations> allocations_;
};
struct Hash { size_t operator()(uint64_t value) const { return value; } };
using Table = omni::subop::taper::TaperFlatHashTable<uint64_t, true, Memory, Hash>;

uint64_t Load(const char* value)
{
    uint64_t result;
    std::memcpy(&result, value, sizeof(result));
    return result;
}
void Store(char* value, uint64_t data) { std::memcpy(value, &data, sizeof(data)); }

bool Find(Table& table, uint64_t key, uint64_t expected)
{
    bool found = false;
    table.Probe(key,
        [&](auto, Table::ChunkType& chunk, uint8_t slot) {
            return Load(table.GetChunkValue(chunk, slot).buf) == expected;
        },
        [&](char*) { found = false; },
        [&](char* data, bool) { found = Load(data) == expected; });
    return found;
}
void Insert(Table& table, uint64_t key, uint64_t payload)
{
    table.Emplace(key,
        [&](auto, Table::ChunkType& chunk, uint8_t slot) {
            return Load(table.GetChunkValue(chunk, slot).buf) == payload;
        },
        [&](char* data) { Store(data, payload); }, [](char*, bool) {});
}

void BatchDuplicatesAndGrowth()
{
    auto allocations = std::make_shared<Allocations>();
    {
        Table table(Memory(allocations), Hash{}, 8, 8);
        std::vector<uint64_t> keys(12000);
        for (size_t i = 0; i < keys.size(); ++i) keys[i] = (i % 2048) << 32;
        size_t created = 0;
        for (size_t begin = 0; begin < keys.size(); begin += 137) {
            const auto count = std::min<size_t>(137, keys.size() - begin);
            table.EmplaceBatch(keys.data() + begin, count, [](uint32_t) { return false; },
                [&](uint32_t row, char* value) { Store(value, keys[begin + row]); ++created; },
                [&](uint32_t row, char* value, bool) {
                    Check(Load(value) == keys[begin + row], "batch hit points at wrong group");
                });
        }
        Check(table.Size() == 2048 && created == 2048, "same-batch duplicates created extra states");
        Check(table.NumRehashes() != 0, "growth path was not covered");
        for (uint64_t i = 0; i < 2048; ++i) Check(Find(table, i << 32, i << 32), "lost group during rehash");
        size_t visited = 0;
        auto visitor = table.GetResultVisitor();
        while (!visitor.Finished()) { ++visited; visitor.Next(); }
        Check(visited == table.Size(), "visitor count differs from live groups");
        const auto capacity = table.Capacity();
        table.Reset();
        Check(table.Size() == 0 && table.Capacity() == capacity, "partial flush did not retain capacity");
        Check(!Find(table, 0, 0), "reset retained a group");
    }
    Check(allocations->bytes == 0 && allocations->blocks.empty(), "chunk allocation leaked");
}

void SelectedRowsAndFullHashCollisions()
{
    auto allocations = std::make_shared<Allocations>();
    {
        Table table(Memory(allocations), Hash{}, 8, 8);
        std::vector<uint64_t> keys(20, 555);
        keys[2] = 7; keys[5] = 9; keys[11] = 7; keys[18] = 13;
        const int32_t selected[]{2, 5, 11, 18};
        std::unordered_set<uint32_t> callbackRows;
        table.EmplaceBatch(keys.data(), selected, 4,
            [](uint32_t row) { return row == 18; },
            [&](uint32_t row, char* value) { Store(value, keys[row]); },
            [&](uint32_t row, char* value, bool) {
                callbackRows.insert(row);
                Check(Load(value) == keys[row], "selection lost original row id");
            });
        Check(table.Size() == 2 && callbackRows == std::unordered_set<uint32_t>({2, 5, 11}),
            "selected-row callback/filter contract failed");
        // Different full keys with the same hash remain distinct through adapter equality.
        Insert(table, 42, 100); Insert(table, 42, 200); Insert(table, 42, 100);
        Check(table.Size() == 4, "full hash was used as full key identity");
        Check(Find(table, 42, 100) && Find(table, 42, 200), "lost full-hash collision entry");
    }
    Check(allocations->bytes == 0, "collision test leaked");
}

void EraseRetainsProbeChains()
{
    auto allocations = std::make_shared<Allocations>();
    {
        Table table(Memory(allocations), Hash{}, 8, 8);
        std::unordered_set<uint64_t> expected;
        for (uint64_t i = 0; i < 350; ++i) { Insert(table, i << 32, i); expected.insert(i); }
        for (uint64_t i = 0; i < 350; i += 2) {
            Check(table.Erase(i << 32, [&](char* data) { return Load(data) == i; }), "erase missed a live entry");
            expected.erase(i);
        }
        auto visitor = table.GetResultVisitor();
        size_t visited = 0;
        while (!visitor.Finished()) {
            Check(expected.count(Load(visitor.CurVal().buf)) != 0, "visitor exposed a deleted payload");
            ++visited; visitor.Next();
        }
        Check(visited == expected.size(), "visitor did not skip tombstones");
        for (uint64_t i = 0; i < 350; ++i) Check(Find(table, i << 32, i) == (expected.count(i) != 0),
            "erase broke a later collision-chain entry");
        for (uint64_t i = 350; i < 1500; ++i) { Insert(table, i << 32, i); expected.insert(i); }
        Check(table.Size() == expected.size(), "live count differs after deleted-entry growth");
        for (auto key : expected) Check(Find(table, key << 32, key), "rehash lost a survivor");
    }
    Check(allocations->bytes == 0, "erase/rehash leaked a chunk");
}

void FullTableMissAndAllocationFailure()
{
    auto allocations = std::make_shared<Allocations>();
    {
        Table table(Memory(allocations), Hash{}, 8, 8);
        const auto slots = table.Capacity();
        for (uint64_t i = 0; i < slots; ++i) Insert(table, i, i);
        Check(!Find(table, 999, 999), "full-table miss did not terminate");
        bool threw = false;
        allocations->failNext = true;
        try { Insert(table, slots + 1, slots + 1); } catch (const std::bad_alloc&) { threw = true; }
        Check(threw && table.Size() == slots, "failed growth changed live count");
        for (uint64_t i = 0; i < slots; ++i) Check(Find(table, i, i), "failed allocation lost old table");
        Insert(table, slots + 1, slots + 1);
        for (uint64_t i = 0; i < slots; ++i) table.Erase(i, [&](char* value) { return Load(value) == i; });
        Check(Find(table, slots + 1, slots + 1), "survivor after erases is unreachable");
    }
    Check(allocations->bytes == 0, "failed growth leaked memory");
}

void KeyOnlyAndNarrowKeys()
{
    auto allocations = std::make_shared<Allocations>();
    {
        using Narrow = omni::subop::taper::TaperFlatHashTable<uint32_t, true, Memory, Hash>;
        Narrow table(Memory(allocations), Hash{}, 4, 0);
        uint32_t keys[]{0, 1, 1, 0xffffffffu, 0, 42};
        table.EmplaceKeyBatch(keys, 6, [](uint32_t) { return false; });
        Check(table.Size() == 4, "key-only map lost a key or inserted a duplicate");
        Check(Narrow::EstimateTableBytes(4, 0, 100) >= 128, "invalid capacity estimate");
    }
    Check(allocations->bytes == 0, "key-only map leaked");
}

struct PolicyCounts { size_t scalar{0}; size_t batch{0}; };
struct BatchHashPolicy {
    std::shared_ptr<PolicyCounts> calls;
    size_t HashValue(uint64_t key) const { ++calls->scalar; return key * 131 + 19; }
    size_t operator()(uint64_t key) const { return HashValue(key); }
    template <typename Source>
    auto HashBatch(const Source& keys, uint32_t size, uint64_t* hashes) const
        -> decltype(keys.data, bool())
    {
        ++calls->batch;
        for (uint32_t i = 0; i < size; ++i) hashes[i] = keys.data[i] * 131 + 19;
        return true;
    }
};

void BatchPolicyAndSelectedJoinProbe()
{
    auto allocations = std::make_shared<Allocations>();
    auto counts = std::make_shared<PolicyCounts>();
    using Hashed = omni::subop::taper::TaperFlatHashTable<uint64_t, true, Memory, BatchHashPolicy>;
    {
        Hashed table(Memory(allocations), BatchHashPolicy{counts}, 8, 8);
        std::vector<uint64_t> keys(1024);
        for (size_t i = 0; i < keys.size(); ++i) keys[i] = i;
        for (size_t begin = 0; begin < keys.size(); begin += 64) {
            table.EmplaceBatch(keys.data() + begin, 64, [](uint32_t) { return false; },
                [&](uint32_t i, char* value) { Store(value, keys[begin + i]); }, [](uint32_t, char*, bool) {});
        }
        Check(counts->batch != 0, "external hash policy did not use its batch entry");
        Check(counts->scalar != 0, "growth did not use the same scalar hash policy");
        uint64_t probe[]{10000, 17, 10001, 999, 10002, 42};
        int32_t selected[]{1, 2, 3, 5};
        bool hit[6]{};
        bool missed = false;
        table.ProbeBatch(probe, selected, 4, [](int32_t row) { return row == 5; },
            [&](int32_t row, char*) { Check(row == 2, "miss callback has wrong selected row"); missed = true; },
            [&](int32_t row, char* value, bool) {
                Check(Load(value) == probe[row], "selected probe lost the stored key");
                hit[row] = true;
            });
        Check(hit[1] && hit[3] && !hit[5] && missed, "selected Join probe or null filter is incorrect");
        table.Probe(17, [](auto, auto&, uint8_t) { return true; },
            [](char*) { Check(false, "scalar hash disagrees with batch hash"); },
            [](char* value, bool) { Check(Load(value) == 17, "scalar probe selected another key"); });
    }
    Check(allocations->bytes == 0, "policy hash table leaked");
}
} // namespace

int main()
{
    try {
        BatchDuplicatesAndGrowth();
        SelectedRowsAndFullHashCollisions();
        EraseRetainsProbeChains();
        FullTableMissAndAllocationFailure();
        KeyOnlyAndNarrowKeys();
        BatchPolicyAndSelectedJoinProbe();
        std::cout << "Taper HashAgg/Join kernel checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
