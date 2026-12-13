// VectorTable: the in-memory source of truth. Slots are append-only; an
// upsert tombstones the old slot and appends a new one, a delete tombstones.
// Tombstoned slots are dropped when a snapshot is written and reloaded
// (compaction proper is phase 2.2).
//
// It is also the "row view" ExactTopK scans: rows(), live(), id(), vec().
// Not thread-safe; the Store serialises access (phase 2 replaces this with
// published chunks, see "Concurrency model" in the design).
#pragma once

#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

namespace lodestone {

class VectorTable {
 public:
  explicit VectorTable(uint32_t dim) : dim_(dim) {}

  uint32_t dim() const { return dim_; }
  size_t size() const { return slot_of_.size(); }  // live entries
  bool Contains(uint64_t id) const { return slot_of_.count(id) != 0; }

  void Upsert(uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta) {
    if (auto it = slot_of_.find(id); it != slot_of_.end()) Kill(it->second);
    const size_t slot = ids_.size();
    ids_.push_back(id);
    live_.push_back(1);
    vecs_.insert(vecs_.end(), vec.begin(), vec.end());
    meta_.emplace_back(meta.begin(), meta.end());
    slot_of_[id] = slot;
  }

  bool Remove(uint64_t id) {
    auto it = slot_of_.find(id);
    if (it == slot_of_.end()) return false;
    Kill(it->second);
    slot_of_.erase(it);
    return true;
  }

  bool Get(uint64_t id, std::vector<float>* vec, std::vector<uint8_t>* meta) const {
    auto it = slot_of_.find(id);
    if (it == slot_of_.end()) return false;
    const size_t s = it->second;
    if (vec) vec->assign(this->vec(s), this->vec(s) + dim_);
    if (meta) *meta = meta_[s];
    return true;
  }

  // Row view (exact_index.h).
  size_t rows() const { return ids_.size(); }
  bool live(size_t slot) const { return live_[slot] != 0; }
  uint64_t id(size_t slot) const { return ids_[slot]; }
  const float* vec(size_t slot) const { return vecs_.data() + slot * dim_; }
  std::span<const uint8_t> meta(size_t slot) const { return meta_[slot]; }

 private:
  void Kill(size_t slot) {
    live_[slot] = 0;
    std::vector<uint8_t>().swap(meta_[slot]);
  }

  uint32_t dim_;
  std::vector<float> vecs_;  // slot * dim_
  std::vector<uint64_t> ids_;
  std::vector<uint8_t> live_;
  std::vector<std::vector<uint8_t>> meta_;
  std::unordered_map<uint64_t, size_t> slot_of_;
};

}  // namespace lodestone
