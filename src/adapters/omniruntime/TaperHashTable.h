/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved. */
#pragma once

#include <new>
#include "kernel/taper/TaperHashTable.h"
#include "util/compiler_util.h"
#include "memory/allocator.h"
#include "memory/simple_arena_allocator.h"
#include "operator/hashmap/group_hasher.h"
#ifdef OMNI_SUBOP_ENABLED
#include "util/omni_exception.h"
#endif

namespace omni::subop::omniruntime {

// Index chunks use the original allocator; group/key storage keeps its arena.
class TaperMemory {
public:
    explicit TaperMemory(::omniruntime::mem::SimpleArenaAllocator& arena)
        : arena_(&arena), allocator_(::omniruntime::mem::Allocator::GetAllocator()) {}

    void* Allocate(size_t bytes)
    {
        auto* result = allocator_->Alloc(bytes, false);
        if (result == nullptr) throw std::bad_alloc();
        allocatedBytes_ += bytes;
        return result;
    }

    void Free(void* data, size_t bytes)
    {
        if (data != nullptr) {
            allocator_->Free(data, bytes);
            allocatedBytes_ -= bytes;
        }
    }

    size_t AllocatedBytes() const { return allocatedBytes_; }
    ::omniruntime::mem::SimpleArenaAllocator& Arena() const { return *arena_; }

private:
    ::omniruntime::mem::SimpleArenaAllocator* arena_;
    ::omniruntime::mem::Allocator* allocator_;
    size_t allocatedBytes_{0};
};

// Preserve the engine's optional keyHasher policy for build, probe and rehash.
// The common table has no knowledge of Omni types or keyHasher entry points.
template <typename Key, bool KeyScattered>
class TaperKeyOps {
public:
    using BatchHashFn = bool (*)(const Key*, uint32_t, uint64_t*);
    void SetBatchHash(BatchHashFn fn) { batchHash_ = fn; }
    bool HasBatchHash() const { return batchHash_ != nullptr; }
    size_t HashValue(const Key& key) const
    {
#ifdef OMNI_SUBOP_ENABLED
        if (batchHash_ != nullptr) {
            uint64_t hash = 0;
            OMNI_CHECK(batchHash_(&key, 1, &hash), "SubOp Taper keyHasher failed; no per-table fallback");
            return hash;
        }
#endif
        if constexpr (KeyScattered) return key;
        else return nativeHash_(key);
    }
    size_t operator()(const Key& key) const { return HashValue(key); }
    template <typename Source>
    auto HashBatch(const Source& keys, uint32_t size, uint64_t* hashes) const
        -> decltype(keys.data, bool())
    {
#ifdef OMNI_SUBOP_ENABLED
        if (batchHash_ != nullptr) {
            OMNI_CHECK(batchHash_(keys.data, size, hashes), "SubOp Taper batch keyHasher failed; no per-table fallback");
            return true;
        }
#endif
        return false;
    }
private:
    ::omniruntime::op::GroupbyHashCalculator<Key> nativeHash_{};
    BatchHashFn batchHash_{nullptr};
};

// Used by HashAgg and Join; row ownership and complete-key equality stay in Omni.
template <typename Key, bool KeyScattered = false>
class TaperHashTable : public ::omni::subop::taper::TaperFlatHashTable<
    Key, KeyScattered, TaperMemory, TaperKeyOps<Key, KeyScattered>> {
    using Base = ::omni::subop::taper::TaperFlatHashTable<
        Key, KeyScattered, TaperMemory, TaperKeyOps<Key, KeyScattered>>;
public:
    TaperHashTable(::omniruntime::mem::SimpleArenaAllocator& arena, uint8_t keySize, uint8_t valueSize)
        : Base(TaperMemory(arena), TaperKeyOps<Key, KeyScattered>{}, keySize, valueSize) {}

    ::omniruntime::mem::SimpleArenaAllocator& Pool() { return Base::MemoryResource().Arena(); }
    size_t AllocatedBytes() const override { return Base::AllocatedBytes() + Base::ScratchBytes(); }
    using OmniSubOpBatchHashFn = typename TaperKeyOps<Key, KeyScattered>::BatchHashFn;
    void SetOmniSubOpBatchHash(OmniSubOpBatchHashFn fn) { this->hashCalculator.SetBatchHash(fn); }
    bool HasOmniSubOpBatchHash() const { return this->hashCalculator.HasBatchHash(); }
};

} // namespace omni::subop::omniruntime
