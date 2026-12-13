// Deterministic payloads: every vector and meta blob is a pure function of
// (seed, id), so a checker can recompute the exact bytes a write carried
// without storing them. Used by the kill test (D1) and, in phase 2, by
// readers that re-check every result for torn reads (D3).
#pragma once

#include <cstdint>
#include <vector>

namespace lodestone::testing {

inline uint64_t SplitMix64(uint64_t& s) {
  uint64_t z = (s += 0x9E3779B97F4A7C15ull);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

struct Payload {
  std::vector<float> vec;
  std::vector<uint8_t> meta;
};

// Floats are in [-1, 1) and always finite. Meta is 0..max_meta bytes.
inline Payload MakePayload(uint64_t seed, uint64_t id, uint32_t dim, uint32_t max_meta = 32) {
  uint64_t s = seed ^ (id * 0xD1B54A32D192ED03ull);
  Payload p;
  p.vec.resize(dim);
  for (auto& f : p.vec) f = static_cast<float>(SplitMix64(s) >> 40) / static_cast<float>(1ull << 23) - 1.0f;
  size_t meta_len = max_meta ? SplitMix64(s) % (max_meta + 1) : 0;
  p.meta.resize(meta_len);
  for (auto& b : p.meta) b = static_cast<uint8_t>(SplitMix64(s));
  return p;
}

}  // namespace lodestone::testing
