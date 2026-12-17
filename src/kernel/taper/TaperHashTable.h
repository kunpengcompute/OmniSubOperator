/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Extracted from OmniOperator taper_hashtable.h. Engine integration lives in adapters/.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__GNUC__) || defined(__clang__)
#define OMNI_SUBOP_TAPER_INLINE __attribute__((always_inline)) inline
#define OMNI_SUBOP_TAPER_LIKELY(x) __builtin_expect(!!(x), 1)
#else
#define OMNI_SUBOP_TAPER_INLINE inline
#define OMNI_SUBOP_TAPER_LIKELY(x) (x)
#endif
#define OMNI_SUBOP_TAPER_CHECK(x) do { if (!(x)) throw std::logic_error("Taper invariant: " #x); } while (false)

namespace omni::subop::taper {
namespace detail {
template <typename Ops, typename Key, typename = void>
struct HasHashValue : std::false_type {};
template <typename Ops, typename Key>
struct HasHashValue<Ops, Key, std::void_t<decltype(
    std::declval<const Ops&>().HashValue(std::declval<const Key&>()))>> : std::true_type {};
template <typename Ops, typename Source, typename = void>
struct HasHashBatch : std::false_type {};
template <typename Ops, typename Source>
struct HasHashBatch<Ops, Source, std::void_t<decltype(
    std::declval<const Ops&>().HashBatch(std::declval<const Source&>(),
        uint32_t{}, static_cast<uint64_t*>(nullptr)))>> : std::true_type {};
template <typename T> constexpr T DivRoundUp(T a, T b) { return a / b + (a % b != 0); }
inline size_t NextPowerOfTwo(size_t value) {
  size_t result = 1;
  while (result < value) {
    if (result > (std::numeric_limits<uint32_t>::max() >> 1)) throw std::length_error("Taper capacity overflow");
    result <<= 1;
  }
  return result;
}
template <typename Memory> struct ChunkGuard {
  Memory& memory;
  void* data;
  size_t bytes;
  ChunkGuard(Memory& m, void* p, size_t n) : memory(m), data(p), bytes(n) {}
  ~ChunkGuard() { memory.Free(data, bytes); }
  ChunkGuard(const ChunkGuard&) = delete;
  ChunkGuard& operator=(const ChunkGuard&) = delete;
};
} // namespace detail

static constexpr size_t kHashMapPrefetchDist = 16;

namespace taper {

struct FixedBuf {
  char buf[0];
};

constexpr size_t BroadcastByte(uint8_t val, size_t num) {
  size_t ret = 0;
  size_t typedVal = val;
  for (size_t i = 0; i < num; i++) {
    ret |= (typedVal << (i * 8));
  }
  return ret;
}

// refer to:
// https://github.com/greg7mdp/parallel-hashmap/blob/f5e1638a912cdb83fde49ed4611acf9832b54586/parallel_hashmap/phmap.h#L230
class PHBitMask {
  static constexpr int kShift = 3;

 public:
  explicit PHBitMask(uint64_t mask) : mask_(mask) {}

  PHBitMask& operator++() { // ++iterator
    mask_ &= (mask_ - 1); // clear the least significant bit set
    return *this;
  }

  explicit operator bool() const {
    return mask_ != 0;
  }
  uint32_t operator*() const {
    return LowestBitSet();
  }

  uint32_t LowestBitSet() const {
    return __builtin_ctzll(mask_) >> kShift;
  }

  PHBitMask begin() const {
    return *this;
  }
  PHBitMask end() const {
    return PHBitMask(0);
  }

  static inline PHBitMask MatchTag(uint64_t tagVal, uint8_t tagHash) {
    constexpr uint64_t kMsbs = 0x8080808080808080ULL;
    constexpr uint64_t kLsbs = 0x0101010101010101ULL;
    auto x = tagVal ^ (kLsbs * tagHash);
    return PHBitMask((x - kLsbs) & ~x & kMsbs);
  }

  static inline PHBitMask MatchEmpty(
      uint64_t tagVal,
      uint64_t msbs = 0x8080808080808080ULL) {
    return PHBitMask((tagVal & (~tagVal << 7)) & msbs);
  }

 private:
  friend bool operator==(const PHBitMask& a, const PHBitMask& b) {
    return a.mask_ == b.mask_;
  }
  friend bool operator!=(const PHBitMask& a, const PHBitMask& b) {
    return a.mask_ != b.mask_;
  }

  uint64_t mask_;
};

template <uint8_t Count, uint8_t Step>
static constexpr std::array<uint8_t, Count> GenByteSeq() {
  std::array<uint8_t, Count> result{};
  for (uint8_t i = 0; i < Count; ++i) {
    result[i] = i * Step;
  }
  return result;
}

} // namespace taper

class TaperHashTableChunk {
 public:
  uint8_t* TagsBuf() {
    return buf();
  }

  uint8_t* buf() {
    return u_.buf_;
  }
  const uint8_t* buf() const {
    return u_.buf_;
  }

  uint64_t GetU64Tags() {
    // TODO 对于小端服务器这里需要提供一个加载小端的版本
    return *reinterpret_cast<uint64_t*>(u_.buf_);
  }

 public:
  static constexpr uint8_t kPointerSignificantBits = 48;
  static constexpr uint64_t kPointerMask =
      ((uint64_t{1} << kPointerSignificantBits) - 1);
  static constexpr uint8_t kChunkSize = 128;

 private:

  union {
    uint8_t buf_[kChunkSize];
  } u_;
};

class TaperContainer {
 public:
  virtual size_t AllocatedBytes() const = 0;
  virtual size_t Size() const = 0;
  virtual void PrintStats() = 0;
  virtual void Clear() = 0;
};

template <typename Key, bool KeyScattered, typename Memory, typename KeyOps>
class TaperHashTableBase : public TaperContainer {
 public:
  using Value = taper::FixedBuf;
  using Chunk = TaperHashTableChunk;
  using ChunkPtr = TaperHashTableChunk*;
  using ChunkPos = uint32_t;

  enum class Operation : int {
    kInsert,
    kRehash,
    kSearch,
  };

  TaperHashTableBase(
      Memory memory,
      KeyOps keyOps,
      uint32_t keySize,
      uint32_t valueSize)
      : memory_(std::move(memory)),
        hashCalculator(std::move(keyOps)),
        keySize_(keySize),
        valueSize_(valueSize),
        rowSize_(keySize + valueSize) {}

  TaperHashTableBase(const TaperHashTableBase& other) = delete;
  TaperHashTableBase(TaperHashTableBase&&) noexcept = delete;
  TaperHashTableBase& operator=(const TaperHashTableBase&) = delete;
  TaperHashTableBase& operator=(TaperHashTableBase&&) noexcept = delete;
  virtual ~TaperHashTableBase() {
    FreeChunks();
  }

  size_t Size() const override {
    return size_;
  }

  uint32_t RowSize() const {
    return rowSize_;
  }

  size_t Capacity() const {
    return GetChunksCapacity() * elemNumInChunk_;
  }

  void Reserve(size_t numElements) {
    OMNI_SUBOP_TAPER_CHECK(size_ == 0 && tombstones_ == 0);
    auto needed = detail::DivRoundUp(numElements, static_cast<size_t>(elemNumInChunk_));
    auto cap = detail::NextPowerOfTwo(needed);
    auto total = cap * elemNumInChunk_;
    if (numElements * 4 > total * 3) cap <<= 1;  // join threshold: 0.75
    if (cap <= GetChunksCapacity()) return;
    FreeChunks();
    Init(static_cast<uint32_t>(cap - 1));
  }

  void Clear() override {
    FreeChunks();
    Init(0);
  }

  OMNI_SUBOP_TAPER_INLINE
  size_t Hash(const Key& x) const {
    if constexpr (detail::HasHashValue<KeyOps, Key>::value) {
      return hashCalculator.HashValue(x);
    } else if constexpr (KeyScattered) {
      return x;
    } else {
      return hashCalculator(x);
    }
  }

  size_t AllocatedBytes() const override { return memory_.AllocatedBytes(); }

  size_t ScratchBytes() const {
    return operateContext_.AllocatedBytes() + rehashContext_.AllocatedBytes();
  }
  uint32_t Tombstones() const { return tombstones_; }
  uint64_t NumRehashes() const { return numRehashes_; }
  size_t ExpandThreshold() const { return expandThreshold_; }

  // Reuse a populated allocation when partial aggregation flushes its groups.
  void Reset() {
    memset(chunks_, kEmptyTag, GetChunksCapacity() * sizeof(Chunk));
    size_ = 0;
    tombstones_ = 0;
  }

  size_t EstimateBytes(size_t count) const {
    size_t chunks = 1;
    while (count >= chunks * elemNumInChunk_ - (chunks * elemNumInChunk_) / 10) {
      if (chunks > (std::numeric_limits<uint32_t>::max() >> 1)) {
        throw std::length_error("Taper capacity exceeds chunk index range");
      }
      chunks *= 2;
    }
    return chunks * sizeof(Chunk);
  }

  // Compatibility hook. Operator statistics are reported by the engine adapter.
  void PrintStats() override {}

  Memory& MemoryResource() { return memory_; }

  struct RawKeySource {
    const Key* data;
    TaperHashTableBase* table;
    const Key& operator()(uint32_t row) const { return table->KeyAt(data, row); }
  };

  virtual std::string DbgDump(const std::string& fnPart) = 0;

 protected:
  ChunkPos GetChunkPos(size_t hashVal) {
    return hashVal & lastChunkIdx_;
  }

  ChunkPos GetRehashPos(size_t collisionBatch, ChunkPos curPos) {
    return (curPos + collisionBatch) & lastChunkIdx_;
  }

  bool ShouldExpand() {
    return static_cast<uint64_t>(size_) + tombstones_ >= expandThreshold_;
  }

  void OMNI_SUBOP_TAPER_INLINE prefetch(ChunkPos pos) {
    auto* chunk = chunks_ + pos;
    __builtin_prefetch(chunk);
    __builtin_prefetch(reinterpret_cast<char*>(chunk) + 64);
    static_assert(sizeof(TaperHashTableChunk) == 128);
  }

  void OMNI_SUBOP_TAPER_INLINE
  prefetchIdx(const std::vector<ChunkPos>& indices, size_t idx, size_t idxEnd) {
#if (!defined(OMNI_SUBOP_TAPER_DISABLE_PREFETCH))
    auto pi = idx + kHashMapPrefetchDist;
    if (OMNI_SUBOP_TAPER_LIKELY(pi < idxEnd)) {
      prefetch(indices[pi]);
    }
#endif
  }

  void OMNI_SUBOP_TAPER_INLINE
  prefetchIdx(const std::vector<ChunkPos>& indices, size_t idx) {
    prefetchIdx(indices, idx, indices.size());
  }

  void HwpPrefetch(const std::vector<ChunkPos>& indices) {
    HwpPrefetch(indices, indices.size());
  }

  void HwpPrefetch(const std::vector<ChunkPos>& indices, size_t size) {
#if (defined(OMNI_SUBOP_TAPER_HWP_PREFETCH) && !defined(OMNI_SUBOP_TAPER_DISABLE_PREFETCH))
    SetupLinkHWP(chunks_, sizeof(TaperHashTableChunk), indices.data(), size);
#endif
  }

  void
  HwpPrefetch(const std::vector<ChunkPos>& indices, size_t begin, size_t end) {
#if (defined(OMNI_SUBOP_TAPER_HWP_PREFETCH) && !defined(OMNI_SUBOP_TAPER_DISABLE_PREFETCH))
    SetupLinkHWP(
        chunks_,
        sizeof(TaperHashTableChunk),
        indices.data() + begin,
        end - begin);
#endif
  }

  void HwpPrefetchTerminate() {
#if (defined(OMNI_SUBOP_TAPER_HWP_PREFETCH) && !defined(OMNI_SUBOP_TAPER_DISABLE_PREFETCH))
    TerminateLinkRprfm();
#endif
  }

  static inline bool IsValidCapacity(size_t n) {
    return n > 0 && ((n - 1) & n) == 0;
  }

 protected:
  constexpr static uint8_t kEmptyTag = 0x80;
  constexpr static uint8_t kDeletedTag = 0xff;

  union VisitorPos {
    using ChunkIdx = uint16_t;

    struct {
      ChunkIdx chunk;
      uint16_t tag;
    } chunkPos;
    uint32_t pos;
    VisitorPos() : pos(0) {}
    VisitorPos(uint16_t chunk, uint16_t tag) : chunkPos{chunk, tag} {}
    explicit VisitorPos(uint32_t val) : pos{val} {}
  };

  struct BatchContext {
    std::vector<uint64_t> hashVals;
    std::vector<ChunkPos> chunkPositions;
    std::vector<VisitorPos> collisionIndices{};

    size_t AllocatedBytes() const {
      return hashVals.capacity() * sizeof(size_t) +
          chunkPositions.capacity() * sizeof(ChunkPos) +
          collisionIndices.capacity() * sizeof(VisitorPos);
    }
    void Resize(uint32_t size) {
      hashVals.resize(size);
      chunkPositions.resize(size);
      collisionIndices.resize(size);
    }
  };



 private:
  Memory memory_;
  KeyOps hashCalculator;

  ChunkPtr chunks_ = nullptr;
  BatchContext operateContext_;
  BatchContext rehashContext_;

  static constexpr int32_t kStringPrefetchDist = 16;

  uint32_t size_ = 0;
  uint32_t tombstones_ = 0;
  uint64_t numRehashes_ = 0;
  uint32_t lastChunkIdx_ = 0;
  uint32_t expandThreshold_ = 0;

  uint32_t keySize_ = 0;
  uint32_t valueSize_ = 0;
  uint32_t rowSize_ = 0;
  uint8_t elemNumInChunk_ = 0;

  bool rehashing_ = false;

 protected:
  ChunkPtr Chunks() const {
    return chunks_;
  }
  uint32_t KeySize() const {
    return keySize_;
  }
  uint32_t ValueSize() const {
    return valueSize_;
  }
  uint8_t ElemNumInChunk() const {
    return elemNumInChunk_;
  }
  void SetElemNumInChunk(uint8_t val) {
    elemNumInChunk_ = val;
  }
  void MarkDeleted(Chunk& chunk, uint8_t slot) {
    chunk.TagsBuf()[slot] = kDeletedTag;
    --size_;
    ++tombstones_;
  }

  void IncSize(uint32_t delta = 1) {
    size_ += delta;
  }

  void FreeChunks() {
    FreeChunkMemory(chunks_, lastChunkIdx_);
    chunks_ = nullptr;
  }

  void FreeChunkMemory(ChunkPtr chunks, uint32_t lastChunkIdx) {
    if (chunks != nullptr) {
      auto bytesNum = (lastChunkIdx + 1) * sizeof(TaperHashTableChunk);
      memory_.Free(chunks, bytesNum);
    }
  }

  void Init(uint32_t lastChunkIdx) {
    auto chunkCapacity = lastChunkIdx + 1;
    OMNI_SUBOP_TAPER_CHECK(IsValidCapacity(chunkCapacity));

    auto bytesNum = chunkCapacity * sizeof(TaperHashTableChunk);
    chunks_ = reinterpret_cast<ChunkPtr>(memory_.Allocate(bytesNum));
    memset(chunks_, kEmptyTag, bytesNum);
    lastChunkIdx_ = lastChunkIdx;
    size_ = 0;
    tombstones_ = 0;

    // 9*capacity/10 = 0.9 load factor
    auto capacity = chunkCapacity * elemNumInChunk_;
    expandThreshold_ = capacity - capacity / 10;
  }

  template <
      Operation Op = Operation::kInsert,
      bool StoreValue = true,
      typename FKCmp,
      typename Derived,
      typename FInit,
      typename FUpdate>
  void Operate(
      Derived& derived,
      const Key& key,
      FKCmp&& fKeyCmp,
      FInit&& fInit,
      FUpdate&& fUpdate) {
    auto hashVal = Hash(key);
    auto chunkPos = GetChunkPos(hashVal);
    size_t collisionBatch = 1;
    while (!derived.template TryOperateAtPos<Op, StoreValue>(
        key,
        hashVal,
        chunkPos,
        std::forward<FKCmp>(fKeyCmp),
        std::forward<FInit>(fInit),
        std::forward<FUpdate>(fUpdate))) {
      if constexpr (Op == Operation::kSearch) {
        if (collisionBatch >= GetChunksCapacity()) {
          fUpdate(nullptr, true);
          return;
        }
        chunkPos = GetRehashPos(collisionBatch, chunkPos);
        ++collisionBatch;
      } else {
        if (ShouldExpand()) {
          ExpandCapacityDirectly(derived);
          chunkPos = GetChunkPos(hashVal);
          collisionBatch = 1;
        } else {
          chunkPos = GetRehashPos(collisionBatch, chunkPos);
          ++collisionBatch;
        }
      }
    }
  }

  template <typename Derived>
  void ExpandCapacityDirectly(Derived& derived) {
    ++numRehashes_;
    auto vOld = derived.GetResultVisitor();
    auto oldChunks = chunks_;
    auto oldLastChunkIdx = lastChunkIdx_;
    Init(ExpandLastChunkIdx());
    detail::ChunkGuard<Memory> oldGuard(memory_, oldChunks, (static_cast<size_t>(oldLastChunkIdx) + 1) * sizeof(Chunk));
    OMNI_SUBOP_TAPER_CHECK(!rehashing_);
    rehashing_ = true;
    while (!vOld.Finished()) {
      derived.RehashEmplace(vOld);
      vOld.Next();
    }
    rehashing_ = false;
    // oldGuard releases the old block after migration.
  }

  template <
      Operation Op = Operation::kInsert,
      bool StoreValue,
      typename Derived,
      typename KeySource,
      typename Filter,
      typename FKCmp,
      typename FInit,
      typename FUpdate
      >
  void OperateBatch(
      Derived& derived,
      KeySource&& keys,
      uint32_t numRows,
      Filter&& filter,
      FKCmp&& fKeyCmp,
      FInit&& fInit,
      FUpdate&& fUpdate) {
    if constexpr (Op == Operation::kInsert) {
      if (Capacity() < numRows) {
        // 容量小于插入行数时，有可能在扩容过程中再次触发扩容，目前还没有处理该逻辑
        EmplaceBatchDirectly<StoreValue>(
            derived,
            keys,
            numRows,
            std::forward<Filter>(filter),
            std::forward<FKCmp>(fKeyCmp),
            std::forward<FInit>(fInit),
            std::forward<FUpdate>(fUpdate));
      return;
    }
    }

    ResetOperateContext(keys, numRows);
    uint32_t collisionBatch = 1;
    int32_t collisionCount = 0;

    auto resetPositions = [&](size_t begin, size_t end) {
      for (auto i = begin; i != end; i++) {
        operateContext_.chunkPositions[i] =
            GetChunkPos(operateContext_.hashVals[i]);
      }
    };

    auto tryEmplaceIdx = [&](uint32_t rowIdx, int32_t hashIdx, auto&& resizeProc) {
      auto succeed = derived.template TryOperateAtPos<Op, StoreValue>(
          keys(rowIdx),
          operateContext_.hashVals[hashIdx],
          operateContext_.chunkPositions[hashIdx],
          [&](const Key& key, Chunk& chunk, uint8_t slot) {
            return fKeyCmp(rowIdx, key, chunk, slot);
          },
          [&](auto data) { fInit(rowIdx, data); },
          [&](auto data, bool initFlag) {
            fUpdate(rowIdx, data, initFlag);
          });
      if (!succeed) {
        operateContext_.collisionIndices[collisionCount].pos = rowIdx;
        operateContext_.hashVals[collisionCount] =
            operateContext_.hashVals[hashIdx];
        operateContext_.chunkPositions[collisionCount] = GetRehashPos(
            collisionBatch, operateContext_.chunkPositions[hashIdx]);
        collisionCount++;
        if constexpr (Op == Operation::kInsert) {
          if (ShouldExpand()) {
            ExpandCapacityIteratively(derived);

            resizeProc();
          }
        }
      }
    };
    auto tryEmplaceRehashedCollisions = [&] {
      resetPositions(0, collisionCount);
      auto curCount = collisionCount;
      collisionCount = 0;
      HwpPrefetch(operateContext_.chunkPositions, curCount);
      for (int32_t idx = 0; idx < curCount; idx++) {
        prefetchIdx(operateContext_.chunkPositions, idx, curCount);
        // 这里需要保证只rehash一次（hash表容量超过num_rows才使用该模式），不然这里再次处理rehash的话，逻辑就复杂了
        tryEmplaceIdx(operateContext_.collisionIndices[idx].pos, idx, [&] {
          OMNI_SUBOP_TAPER_CHECK(false);
        });
      }
    };

    auto resizeProc = [&](size_t remainIdxFrom, size_t remainIdxTo) {
      // 插入过程中遇到扩容，对于剩余没插入的两批元素处理方法为：
      // 1.
      // 对于由于冲突搁置的元素，统一重新插入一次，以确保当前循环结束后由于冲突未插入元素的冲突批次都是1
      // 2. 对于还未循环到的元素，要重新计算目标chunk位置
      collisionBatch = 1;
      tryEmplaceRehashedCollisions();
      resetPositions(remainIdxFrom, remainIdxTo);
      HwpPrefetch(operateContext_.chunkPositions, remainIdxFrom, remainIdxTo);
    };

    HwpPrefetch(operateContext_.chunkPositions);
    // 第一遍尝试插入所有元素，并且将冲突的元素记下来等后续处理
    for (uint32_t i = 0; i < numRows; ++i) {
      if (filter(i)) {
        continue;
      }
      prefetchIdx(operateContext_.chunkPositions, i, numRows);
      tryEmplaceIdx(i, i, [&] { resizeProc(i + 1, numRows); });
    }

    // 迭代式处理插入冲突，随着迭代次数的增加，冲突元素逐步减少
    while (collisionCount > 0) {
      auto curCount = collisionCount;
      collisionCount = 0;
      collisionBatch++;
      if constexpr (Op == Operation::kSearch) {
        if (collisionBatch > GetChunksCapacity()) {
          for (int32_t idx = 0; idx < curCount; ++idx) {
            fUpdate(operateContext_.collisionIndices[idx].pos, nullptr, true);
          }
          return;
        }
      }
      HwpPrefetch(operateContext_.chunkPositions, curCount);
      for (int32_t idx = 0; idx < curCount; idx++) {
        prefetchIdx(operateContext_.chunkPositions, idx, curCount);
        tryEmplaceIdx(operateContext_.collisionIndices[idx].pos, idx, [&] {
          resizeProc(idx + 1, curCount);
        });
      }
    }
  }

  template <
      bool StoreValue,
      typename Derived,
      typename KeySource,
      typename Filter,
      typename FKCmp,
      typename FInit,
      typename FUpdate>
  void EmplaceBatchDirectly(
      Derived& derived,
      KeySource&& keys,
      uint32_t numRows,
      Filter&& filter,
      FKCmp&& fKeyCmp,
      FInit&& fInit,
      FUpdate&& fUpdate) {
    for (uint32_t i = 0; i < numRows; ++i) {
      if (filter(i)) {
        continue;
      }
      derived.template Operate<Operation::kInsert, StoreValue>(
          derived,
          keys(i),
          [&](const Key& key, Chunk& chunk, uint8_t slot) {
            return fKeyCmp(i, key, chunk, slot);
          },
          [&](auto data) { fInit(i, data); },
          [&](auto data, bool initFlag) { fUpdate(i, data, initFlag); });
    }
  }

  template <typename Derived>
  void ExpandCapacityIteratively(Derived& derived) {
    ++numRehashes_;
    auto oldChunksNum = GetChunksCapacity();
    auto* oldChunks = Chunks();
    HwpPrefetchTerminate();
    Init(ExpandLastChunkIdx());

    detail::ChunkGuard<Memory> oldGuard(memory_, oldChunks, oldChunksNum * sizeof(Chunk));
    derived.RehashChunksIteratively(oldChunks, oldChunksNum);
    // oldGuard releases the old block after migration.
  }

  template <typename Derived, typename Visitor>
  void RehashBatch(Derived& derived, Visitor visitor) {
    OMNI_SUBOP_TAPER_CHECK(!rehashing_);
    rehashing_ = true;
    // 第一遍处理的时候，顺序访问所有旧的元素，同时生成hash值以及目标chunk位置
    // 第二遍处理的时候，src_collision_positions里记录所有冲突元素的位置（chunk位置以及tag位置），并更新hash值以及目标chunk位置
    // 所以src_hash_values和dst_chunk_positions数组里的值始终和当前要访问的src元素顺序是match的
    ResetRehashContext(visitor);
    uint32_t collisionBatch = 1;
    uint32_t collisionCount = 0;
    // 只在指定位置（dst_chunk_positions[srcItemIdx]）尝试插入一个元素，插入失败就记下来等下一轮处理
    auto tryEmplace =
        [&](VisitorPos vPos, size_t srcItemIdx, auto recorder) {
          auto succeed = derived.TryRehashAtPos(
              visitor,
              vPos,
              rehashContext_.hashVals[srcItemIdx],
              rehashContext_.chunkPositions[srcItemIdx]);
          if (!succeed) {
            recorder();
            rehashContext_.hashVals[collisionCount] =
                rehashContext_.hashVals[srcItemIdx];
            rehashContext_.chunkPositions[collisionCount] = GetRehashPos(
                collisionBatch, rehashContext_.chunkPositions[srcItemIdx]);
            collisionCount++;
          }
        };

    HwpPrefetch(rehashContext_.chunkPositions);
    // 第一遍尝试插入所有元素，并且将冲突的元素记下来等后续处理
    for (size_t srcItemIdx = 0; !visitor.Finished(); srcItemIdx++) {
      prefetchIdx(rehashContext_.chunkPositions, srcItemIdx);
      auto visitorPos = visitor.CurPos();
      tryEmplace(visitorPos, srcItemIdx, [&] {
        rehashContext_.collisionIndices[collisionCount] = visitorPos;
      });
      visitor.Next();
    }

    // 迭代式处理插入冲突，随着迭代次数的增加，冲突元素逐步减少
    while (collisionCount > 0) {
      auto curCount = collisionCount;
      collisionCount = 0;
      OMNI_SUBOP_TAPER_CHECK(collisionBatch < GetChunksCapacity());
      collisionBatch++;
      HwpPrefetch(rehashContext_.chunkPositions, curCount);
      for (size_t srcItemIdx = 0; srcItemIdx < curCount; srcItemIdx++) {
        prefetchIdx(rehashContext_.chunkPositions, srcItemIdx, curCount);
        tryEmplace(
            rehashContext_.collisionIndices[srcItemIdx], srcItemIdx, [&] {
              rehashContext_.collisionIndices[collisionCount] =
                  rehashContext_.collisionIndices[srcItemIdx];
            });
      }
    }
    rehashing_ = false;
  }

  size_t GetChunksCapacity() const {
    return lastChunkIdx_ + 1;
  }

  uint32_t ExpandLastChunkIdx() {
    if (lastChunkIdx_ >= (std::numeric_limits<uint32_t>::max() >> 1)) {
      throw std::length_error("Taper capacity exceeds chunk index range");
    }
    return 2 * lastChunkIdx_ + 1;
  }

  OMNI_SUBOP_TAPER_INLINE
  bool KeyEquals(const Key& l, const Key& r) {
    return l == r;
  }

  const Key& KeyAt(const Key* keys, size_t idx) {
    if constexpr (
        std::is_same_v<Key, taper::FixedBuf>) {
      return *reinterpret_cast<const Key*>(
          reinterpret_cast<const uint8_t*>(keys) + idx * keySize_);
        } else {
          return keys[idx];
        }
  }

  const Key& KeyAt(char** rows, size_t idx) {
    return *reinterpret_cast<const Key*>(rows[idx]);
  }

  template <typename KeySource>
  void ResetOperateContext(KeySource&& keys, uint32_t numRows) {
    operateContext_.Resize(numRows);
    if constexpr (detail::HasHashBatch<KeyOps, std::decay_t<KeySource>>::value) {
      if (hashCalculator.HashBatch(keys, numRows, operateContext_.hashVals.data())) {
        for (uint32_t i = 0; i < numRows; ++i) {
          operateContext_.chunkPositions[i] = GetChunkPos(operateContext_.hashVals[i]);
        }
        return;
      }
    }
    for (uint32_t i = 0; i < numRows; i++) {
      auto val = Hash(keys(i));
      operateContext_.hashVals[i] = val;
      operateContext_.chunkPositions[i] = GetChunkPos(val);
    }
  }

  template <typename Visitor>
  void ResetRehashContext(Visitor v) {
    rehashContext_.Resize(v.MaxElems());

    for (uint32_t i = 0; !v.Finished(); i++) {
      auto val = Hash(v.CurKey());
      rehashContext_.hashVals[i] = val;
      rehashContext_.chunkPositions[i] = GetChunkPos(val);
      v.Next();
    }
  }

  static void SetupLinkHWP(
      const void* elementBaseAddr,
      uint8_t elemSize,
      const uint32_t* indexBaseAddr,
      uint32_t idxSize) {
#if defined(__aarch64__)
    constexpr uint32_t LAZY_STEP = 64;
    if (OMNI_SUBOP_TAPER_LIKELY(idxSize > LAZY_STEP)) {
      indexBaseAddr += LAZY_STEP;
      idxSize -= LAZY_STEP;
    }

    uint64_t elementSize = elemSize;
    uint64_t indexSize = (idxSize << 2);
    // build data for HWP_LINK_RPRFM_EL0
    uint64_t msrParam = 0;
    msrParam |= reinterpret_cast<uint64_t>(elementBaseAddr) & 0x1ffffffffffff;
    msrParam |= (elementSize & 0xff) << 49;
    msrParam |= (1ULL) << 63;
    asm volatile("msr S3_3_c15_c2_0, %0" : : "r"(msrParam));
    asm volatile("isb");

    register uint64_t x3 asm("x3") = indexSize;
    register uint64_t x6 asm("x6") = (uint64_t)indexBaseAddr;
    __asm__ __volatile__(".inst 0xF8A348D8" : : "r"(x3), "r"(x6) : "memory");
#else
    (void)elementBaseAddr; (void)elemSize; (void)indexBaseAddr; (void)idxSize;
#endif
  }

  static void TerminateLinkRprfm() {
    // Hardware link-prefetch termination is also ARM-only.
#if defined(__aarch64__)
    uint64_t msrParam = 0;
    asm volatile("msr S3_3_c15_c2_0, %0" : : "r"(msrParam));
#endif
  }

  template <typename ChunkDumper>
  std::string DbgDumpImpl(
      const std::string& fileNamePart,
      ChunkDumper cDumper) {
    std::ostringstream oss;
    oss << "/tmp/hash-result-" << fileNamePart << "-"
        << reinterpret_cast<void*>(this);
    std::ofstream outfile(oss.str());
    auto endChunk = Chunks() + GetChunksCapacity();
    for (auto chunk = Chunks(); chunk != endChunk; chunk++) {
      int cnt = 0;
      for (int tagPos = 0; tagPos < ElemNumInChunk(); tagPos++) {
        if ((chunk->TagsBuf()[tagPos] & kEmptyTag) == 0) {
          cDumper(chunk, tagPos, outfile);
          cnt++;
        }
      }
      outfile << "------- " << cnt << "\n";
    }
    outfile.close();
    return oss.str();
  }
};

template <typename Key, bool KeyScattered, typename Memory, typename KeyOps>
class TaperFlatHashTable : public TaperHashTableBase<Key, KeyScattered, Memory, KeyOps> {
  using Base = TaperHashTableBase<Key, KeyScattered, Memory, KeyOps>;
  using Chunk = TaperHashTableChunk;
  using ChunkPtr = TaperHashTableChunk*;
  using ChunkPos = typename Base::ChunkPos;
  using VisitorPos = typename Base::VisitorPos;
  using Value = typename Base::Value;
  using PHBitMask = typename taper::PHBitMask;
  using Operation = typename Base::Operation;

  friend class TaperHashTableBase<Key, KeyScattered, Memory, KeyOps>;

  // TODO: read config from system
  constexpr static size_t kL1DataSize = 64 * 1024;

 public:
  class Visitor {
    friend class TaperFlatHashTable<Key, KeyScattered, Memory, KeyOps>;

   public:
    void Next() {
      do {
        tagPos_++;
        if (tagPos_ >= table_.ElemNumInChunk()) {
          tagPos_ = 0;
          ++curChunk_;
        }
      } while (curChunk_ != endChunk_ &&
               (curChunk_->TagsBuf()[tagPos_] & Base::kEmptyTag) != 0);
    }

    bool Finished() const {
      return curChunk_ >= endChunk_;
    }

    uint32_t MaxElems() const {
      return (endChunk_ - fromChunk_) * table_.ElemNumInChunk();
    }

    const Key& CurKey() const {
      return table_.GetChunkKey(*curChunk_, tagPos_);
    }

    const Value& CurVal() const {
      return table_.GetChunkValue(*curChunk_, tagPos_);
    }

    template <typename Fn>
    void SavePos(Fn&& fn) {
      fn(curChunk_, tagPos_);
    }

    uint8_t RowSize() {
      return table_.RowSize();
    }

   protected:
    TaperFlatHashTable& table_;
    ChunkPtr curChunk_;
    ChunkPtr fromChunk_;
    ChunkPtr endChunk_;
    uint16_t tagPos_;

    // friend class TaperHashTable;

    explicit Visitor(
        TaperFlatHashTable& table,
        ChunkPtr fromChunk = nullptr,
        ChunkPtr endChunk = nullptr,
        uint16_t tagPos = 0)
        : table_(table),
          curChunk_{fromChunk},
          fromChunk_{fromChunk},
          endChunk_{endChunk},
          tagPos_{tagPos} {
      if (curChunk_ < endChunk_ &&
          (curChunk_->TagsBuf()[tagPos_] & Base::kEmptyTag) != 0) {
        Next();
      }
    }

    ChunkPtr GetChunk(uint32_t offset) const {
      return fromChunk_ + offset;
    }
  };

  class ShortVisitor : public Visitor {
    using ChunkIdx = typename VisitorPos::ChunkIdx;

   public:
    explicit ShortVisitor(
        TaperFlatHashTable& table,
        ChunkPtr fromChunk = nullptr,
        ChunkPtr endChunk = nullptr,
        uint16_t tagPos = 0)
        : Visitor{table, fromChunk, endChunk, tagPos} {
      OMNI_SUBOP_TAPER_CHECK(Visitor::MaxElems() < std::numeric_limits<ChunkIdx>::max());
    }

    VisitorPos CurPos() const {
      auto c = static_cast<ChunkIdx>(Visitor::curChunk_ - Visitor::fromChunk_);
      return VisitorPos{c, Visitor::tagPos_};
    }
  };

  using ChunkType = TaperHashTableChunk;
  static size_t EstimateTableBytes(uint8_t keyHint, uint8_t valueBytes, size_t count) {
    const size_t keyBytes = GetKeySize(keyHint);
    size_t slots = sizeof(Chunk) / (1 + keyBytes + valueBytes);
    while (slots > 0) {
      const size_t keyOffset = (slots + 7) & ~size_t{7};
      const size_t valueOffset = (keyOffset + slots * keyBytes + 15) & ~size_t{15};
      if (valueOffset + slots * valueBytes <= sizeof(Chunk)) break;
      --slots;
    }
    OMNI_SUBOP_TAPER_CHECK(slots > 0);
    slots = std::min<size_t>(slots, 8);
    size_t chunks = 1;
    while (count >= chunks * slots - (chunks * slots) / 10) {
      if (chunks > (std::numeric_limits<uint32_t>::max() >> 1)) {
        throw std::length_error("Taper capacity exceeds chunk index range");
      }
      chunks *= 2;
    }
    return chunks * sizeof(Chunk);
  }

  TaperFlatHashTable(
      Memory memory,
      KeyOps keyOps,
      uint8_t keySize,
      uint8_t valueSize)
      : Base(std::move(memory), std::move(keyOps), GetKeySize(keySize), valueSize) {
    constexpr size_t kTagByte = 1;
    auto estimateElemSize = kTagByte + Base::KeySize() + Base::ValueSize();
    OMNI_SUBOP_TAPER_CHECK(estimateElemSize < sizeof(TaperHashTableChunk));
    uint8_t elemNum = sizeof(TaperHashTableChunk) / estimateElemSize;
    while (elemNum > 0 && !InitChunkOffsets(elemNum)) {
      elemNum--;
    }
    OMNI_SUBOP_TAPER_CHECK(elemNum > 0);
    elemNum = std::min<uint8_t>(elemNum, 8);
    Base::SetElemNumInChunk(elemNum);
    emptyTags_ = taper::BroadcastByte(Base::kEmptyTag, elemNum);
    Base::Init(0);
  }

  template <typename Filter, typename FInit, typename FUpdate>
  void EmplaceBatch(
      const Key* keys,
      uint32_t numRows,
      Filter&& filter,
      FInit&& fInit,
      FUpdate&& fUpdate) {
    Base::template OperateBatch<Operation::kInsert, true>(
        *this,
        typename Base::RawKeySource{keys, this},
        numRows,
        std::forward<Filter>(filter),
        [&](uint32_t, const Key& key, Chunk& chunk, uint8_t slot) {
          return Base::KeyEquals(key, GetChunkKey(chunk, slot));
        },
        std::forward<FInit>(fInit),
        std::forward<FUpdate>(fUpdate));
  }

  // Selection indexes address the caller's original input arrays.
  template <typename Index, typename Filter, typename FInit, typename FUpdate>
  void EmplaceBatch(const Key* keys, const Index* indices, uint32_t size,
      Filter&& filter, FInit&& init, FUpdate&& update) {
    Base::template OperateBatch<Operation::kInsert, true>(*this,
        [&](uint32_t i) -> const Key& { return Base::KeyAt(keys, indices[i]); }, size,
        [&](uint32_t i) { return filter(indices[i]); },
        [&](uint32_t, const Key& key, Chunk& chunk, uint8_t slot) {
          return Base::KeyEquals(key, GetChunkKey(chunk, slot));
        },
        [&](uint32_t i, char* data) { init(indices[i], data); },
        [&](uint32_t i, char* data, bool isNew) { update(indices[i], data, isNew); });
  }

  // No deleted slot is reused before rehash: a later equal key must stay reachable.
  template <typename Match>
  bool Erase(const Key& key, Match&& match) {
    const auto hash = Base::Hash(key);
    auto pos = Base::GetChunkPos(hash);
    for (size_t step = 1; step <= Base::GetChunksCapacity(); ++step) {
      auto& chunk = Base::Chunks()[pos];
      const auto tags = chunk.GetU64Tags();
      for (auto slot : PHBitMask::MatchTag(tags, (hash >> 16) & 0x7f)) {
        if (Base::KeyEquals(key, GetChunkKey(chunk, slot)) &&
            match(reinterpret_cast<char*>(&GetChunkValue(chunk, slot)))) {
          Base::MarkDeleted(chunk, slot);
          return true;
        }
      }
      if (PHBitMask::MatchEmpty(tags, emptyTags_)) return false;
      pos = Base::GetRehashPos(step, pos);
    }
    return false;
  }

  // Probe counterpart of EmplaceBatch (read-only)
  template <typename Filter, typename FInit, typename FUpdate>
  void ProbeBatch(
      const Key* keys,
      uint32_t numKeys,
      Filter&& filter,
      FInit&& fInit,
      FUpdate&& fUpdate) {
    Base::template OperateBatch<Operation::kSearch, true>(*this, typename Base::RawKeySource{keys, this}, numKeys,
        std::forward<Filter>(filter),
        [&](uint32_t, const Key& key, Chunk& chunk, uint8_t slot) {
          return Base::KeyEquals(key, GetChunkKey(chunk, slot));
        },
        [](uint32_t, char*) {},
        [&](uint32_t row, char* data, bool missing) {
          if (missing) fInit(row, data);
          else fUpdate(row, data, false);
        });
  }

  // Selection indices and callbacks address the original input arrays.
  template <typename Index, typename Filter, typename FInit, typename FUpdate>
  void ProbeBatch(const Key* keys, const Index* indices, uint32_t size,
      Filter&& filter, FInit&& missing, FUpdate&& found) {
    Base::template OperateBatch<Operation::kSearch, true>(*this,
        [&](uint32_t i) -> const Key& { return Base::KeyAt(keys, indices[i]); }, size,
        [&](uint32_t i) { return filter(indices[i]); },
        [&](uint32_t, const Key& key, Chunk& chunk, uint8_t slot) {
          return Base::KeyEquals(key, GetChunkKey(chunk, slot));
        },
        [](uint32_t, char*) {},
        [&](uint32_t i, char* data, bool isMissing) {
          if (isMissing) missing(indices[i], data);
          else found(indices[i], data, false);
        });
  }

  template <typename Filter>
  void EmplaceKeyBatch(
      const Key* keys,
      uint32_t numRows,
      Filter&& filter) {
    Base::template OperateBatch<Operation::kInsert, false>(
        *this,
        typename Base::RawKeySource{keys, this},
        numRows,
        std::forward<Filter>(filter),
        [&](uint32_t, const Key& key, Chunk& chunk, uint8_t slot) {
          return Base::KeyEquals(key, GetChunkKey(chunk, slot));
        },
        [](uint32_t, char*) {},
        [](uint32_t, char*, bool) {});
  }

  template <typename FKCmp, typename FInit, typename FUpdate>
  void
  Emplace(const Key& key, FKCmp&& fKeyCmp, FInit&& fInit, FUpdate&& fUpdate) {
    Base::template Operate<Operation::kInsert>(*this, key, fKeyCmp, fInit, fUpdate);
  }

  template <typename FInit, typename FUpdate>
 void
  Emplace(const Key& key, FInit&& fInit, FUpdate&& fUpdate) {
    Base::template Operate<Operation::kInsert>(*this, key, [](auto, auto, auto) { return false; }, fInit, fUpdate);
  }

  template <typename FKCmp, typename FInit, typename FUpdate>
  void Probe(const Key& key, FKCmp&& fKeyCmp, FInit&& fInit, FUpdate&& fUpdate) {
    Base::template Operate<Operation::kSearch>(*this, key,
        std::forward<FKCmp>(fKeyCmp), [](char*) {},
        [&](char* data, bool missing) {
          if (missing) fInit(data);
          else fUpdate(data, false);
        });
  }

  Visitor GetResultVisitor() {
    auto end = Base::Chunks() + Base::GetChunksCapacity();
    return Visitor(*this, Base::Chunks(), end);
  }

  Visitor GetResultVisitor(char* from, uint16_t tagPos) {
    return Visitor(
        *this,
        reinterpret_cast<ChunkPtr>(from),
        Base::Chunks() + Base::GetChunksCapacity(),
        tagPos);
  }

  Value& GetChunkValue(TaperHashTableChunk& chunk, uint32_t idx) {
    return *reinterpret_cast<Value*>(
        chunk.buf() + valOffsetInChunk_ + idx * Base::ValueSize());
  }

  std::string DbgDump(const std::string& fnPart) override {
    return Base::DbgDumpImpl(fnPart, [&](auto chunk, auto tagPos, auto& os) {
      auto key = *reinterpret_cast<const int*>(&GetChunkKey(*chunk, tagPos));
      // auto val = *reinterpret_cast<double*>(&GetChunkValue(*chunk, tagPos));
      os << key << "\n";
    });
  }

 private:
  uint64_t emptyTags_ = 0;
  uint8_t keyOffsetInChunk_ = 0;
  uint8_t valOffsetInChunk_ = 0;

  bool InitChunkOffsets(uint8_t elemNum) {
    keyOffsetInChunk_ = (elemNum + 7) & 0xF8;
    valOffsetInChunk_ =
        (keyOffsetInChunk_ + elemNum * Base::KeySize() + 15) & 0xF0;
    return valOffsetInChunk_ + elemNum * Base::ValueSize() <=
        sizeof(TaperHashTableChunk);
  }

  const Key& GetChunkKey(const TaperHashTableChunk& chunk, uint32_t idx) {
    if constexpr (std::is_arithmetic_v<Key>) {
      return (
          reinterpret_cast<const Key*>(chunk.buf() + keyOffsetInChunk_))[idx];
    } else {
      return *reinterpret_cast<const Key*>(
          chunk.buf() + keyOffsetInChunk_ + idx * Base::KeySize());
    }
  }

  void SetChunkKey(TaperHashTableChunk& chunk, uint32_t idx, const Key& key) {
    if constexpr (
        std::is_same_v<Key, taper::FixedBuf>) {
      auto dst = chunk.buf() + keyOffsetInChunk_ + idx * Base::KeySize();
      memcpy(dst, &key, Base::KeySize());
    } else {
      (reinterpret_cast<Key*>(chunk.buf() + keyOffsetInChunk_))[idx] = key;
    }
  }

  void CopyValue(char* dst, const Value& src) {
    memcpy(dst, &src, Base::ValueSize());
  }

  template <
      Operation Op,
      bool StoreValue = true,
      typename FKCmp,
      typename FInit,
      typename FUpdate>
  bool TryOperateAtPos(
      const Key& key,
      size_t hashVal,
      ChunkPos chunkPos,
      FKCmp&& fKeyCmp,
      FInit&& fInit,
      FUpdate&& fUpdate) {
    auto curChunk = Base::Chunks() + chunkPos;
    uint8_t tagHash = (hashVal >> 16) & 0x7F;

    auto tags = curChunk->GetU64Tags();
    if constexpr (Op != Operation::kRehash) {
      for (auto i : PHBitMask::MatchTag(tags, tagHash)) {
        if (fKeyCmp(key, *curChunk, i)) {
          if constexpr (StoreValue) {
            fUpdate(reinterpret_cast<char*>(&GetChunkValue(*curChunk, i)), false);
          }
          return true;
        }
      }
    }
    for (auto i : PHBitMask::MatchEmpty(tags, emptyTags_)) {
      if constexpr (Op == Operation::kSearch) {
        fUpdate(reinterpret_cast<char*>(&GetChunkValue(*curChunk, i)), true);
        return true;
      }
      Base::IncSize();
      curChunk->TagsBuf()[i] = tagHash;
      SetChunkKey(*curChunk, i, key);
      if constexpr (StoreValue) {
        auto& val = GetChunkValue(*curChunk, i);
        fInit(val.buf);
        fUpdate(val.buf, true);
      }
      return true;
    }
    return false;
  }

  bool TryRehashAtPos(
      const Visitor& visitor,
      VisitorPos visitorPos,
      size_t hashVal,
      ChunkPos chunkPos) {
    auto chunk = visitor.GetChunk(visitorPos.chunkPos.chunk);
    if (Base::ValueSize() == 0) {
      return TryOperateAtPos<Operation::kInsert, false>(
          GetChunkKey(*chunk, visitorPos.chunkPos.tag),
          hashVal,
          chunkPos,
          [](auto, auto, auto) { return false; },
          [](char*) {},
          [](char*, bool) {});
    }
    return TryOperateAtPos<Operation::kRehash, true>(
        GetChunkKey(*chunk, visitorPos.chunkPos.tag),
        hashVal,
        chunkPos,
        [](auto, auto, auto) { return false; },
        [&](char* dstVal) {
          CopyValue(dstVal, GetChunkValue(*chunk, visitorPos.chunkPos.tag));
        },
        [](auto, bool) {});
  }

  void RehashEmplace(const Visitor& visitor) {
    if (Base::ValueSize() == 0) {
      Base::template Operate<Operation::kRehash, false>(
          *this,
          visitor.CurKey(),
          [](auto, auto, auto) { return false; },
          [](char*) {},
          [](char*, bool) {});
      return;
    }
    Base::template Operate<Operation::kRehash, true>(
        *this,
        visitor.CurKey(),
        [](auto, auto, auto) { return false; },
        [&](char* dstVal) { CopyValue(dstVal, visitor.CurVal()); },
        [](auto, bool) {});
  }

  void RehashChunksIteratively(ChunkPtr chunks, size_t chunksNum) {
    constexpr size_t kStep = kL1DataSize / sizeof(TaperHashTableChunk) * 3 / 4;
    for (size_t chunkEndIdx = 0; chunkEndIdx < chunksNum;) {
      auto* fromChunk = chunks + chunkEndIdx;
      chunkEndIdx = std::min(chunkEndIdx + kStep, chunksNum);
      auto* endChunk = chunks + chunkEndIdx;
      Base::RehashBatch(*this, ShortVisitor{*this, fromChunk, endChunk});
    }
  }

  static uint8_t GetKeySize(uint8_t keySizeHint) {
    if constexpr (std::is_arithmetic_v<Key>) {
      return sizeof(Key);
    } else {
      return keySizeHint;
    }
  }
};

} // namespace omni::subop::taper
#undef OMNI_SUBOP_TAPER_INLINE
#undef OMNI_SUBOP_TAPER_LIKELY
#undef OMNI_SUBOP_TAPER_CHECK
