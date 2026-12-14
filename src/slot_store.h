// SlotStore: the never-moving chunks that hold every slot's fields and vector
// (phase 2.1). Split out of vector_table.h in phase 3 so the HNSW graph, which
// reads vectors by slot, can include it without the rest of the table.
#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace lodestone {

inline constexpr uint64_t kAlive = UINT64_MAX;   // death LSN of a slot nobody killed
inline constexpr uint64_t kNoSlot = UINT64_MAX;  // "no slot" in prev and in the map

// ---------------------------------------------------------------------------
// SlotStore: the chunks. Shared by every Version until a compaction replaces it.
// ---------------------------------------------------------------------------
class SlotStore {
 public:
  static constexpr unsigned kBaseBits = 10;  // chunk 0 holds 1024 slots
  static constexpr size_t kMaxChunks = 40;   // 1024 * (2^40 - 1) slots: far past any RAM

  struct Chunk {
    Chunk(size_t n, uint32_t dim)
        : ids(new uint64_t[n]),
          birth(new uint64_t[n]),
          prev(new uint64_t[n]),
          death(new std::atomic<uint64_t>[n]),
          meta(new std::vector<uint8_t>[n]),
          vecs(new float[n * dim]()) {}
    std::unique_ptr<uint64_t[]> ids, birth, prev;      // written once, before publication
    std::unique_ptr<std::atomic<uint64_t>[]> death;    // the one field that changes later
    std::unique_ptr<std::vector<uint8_t>[]> meta;      // written once, never freed early
    std::unique_ptr<float[]> vecs;                     // slot * dim
  };

  explicit SlotStore(uint32_t dim) : dim_(dim) {}
  ~SlotStore() {
    for (auto& c : chunks_) delete c.load(std::memory_order_relaxed);
  }
  SlotStore(const SlotStore&) = delete;
  SlotStore& operator=(const SlotStore&) = delete;

  uint32_t dim() const { return dim_; }

  // slot -> (chunk, offset). Chunk k starts at slot 1024 * (2^k - 1).
  static void Locate(uint64_t slot, size_t* chunk, size_t* off) {
    const uint64_t t = (slot >> kBaseBits) + 1;
    const unsigned k = static_cast<unsigned>(std::bit_width(t)) - 1;
    *chunk = k;
    *off = static_cast<size_t>(slot - (((uint64_t{1} << k) - 1) << kBaseBits));
  }
  static size_t ChunkSlots(size_t k) { return size_t{1} << (kBaseBits + k); }

  // Reader side. Acquire pairs with the release in Ensure(), so the chunk's
  // allocation is visible; the slot contents are ordered by `rows`/`visible`.
  const Chunk* chunk(size_t k) const { return chunks_[k].load(std::memory_order_acquire); }

  // Writer side.
  Chunk* mut(size_t k) { return chunks_[k].load(std::memory_order_relaxed); }
  Chunk* Ensure(size_t k) {
    Chunk* c = chunks_[k].load(std::memory_order_relaxed);
    if (!c) {
      c = new Chunk(ChunkSlots(k), dim_);
      chunks_[k].store(c, std::memory_order_release);
    }
    return c;
  }

 private:
  const uint32_t dim_;
  std::array<std::atomic<Chunk*>, kMaxChunks> chunks_{};
};

}  // namespace lodestone
