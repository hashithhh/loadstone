// Brute-force (exact) top-k search: phase 1.5, and the ground truth that HNSW
// recall is measured against in phase 3 (ADR-002).
//
// It does not own data. It scans any "row view" the caller provides, so it
// works over the author's VectorTable without depending on its layout:
//
//   struct MyView {
//     size_t rows() const;                 // slots to scan (e.g. published count)
//     bool live(size_t slot) const;        // false for tombstones / empty slots
//     uint64_t id(size_t slot) const;
//     const float* vec(size_t slot) const; // dim() floats
//   };
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "lodestone/store.h"

namespace lodestone {

float Distance(Metric m, const float* a, const float* b, size_t dim);

namespace detail {
// "Better" = smaller distance; ties broken by smaller id so results are
// deterministic and comparable across indexes.
inline bool Better(const Hit& a, const Hit& b) {
  return a.distance < b.distance || (a.distance == b.distance && a.id < b.id);
}
}  // namespace detail

template <class View>
std::vector<Hit> ExactTopK(const View& view, std::span<const float> query, uint32_t k, Metric metric) {
  std::vector<Hit> heap;  // max-heap on Better: front() is the worst kept hit
  if (k == 0) return heap;
  heap.reserve(k);
  const size_t dim = query.size();
  const size_t n = view.rows();
  for (size_t s = 0; s < n; ++s) {
    if (!view.live(s)) continue;
    Hit h{view.id(s), Distance(metric, query.data(), view.vec(s), dim)};
    if (heap.size() < k) {
      heap.push_back(h);
      std::push_heap(heap.begin(), heap.end(), detail::Better);
    } else if (detail::Better(h, heap.front())) {
      std::pop_heap(heap.begin(), heap.end(), detail::Better);
      heap.back() = h;
      std::push_heap(heap.begin(), heap.end(), detail::Better);
    }
  }
  std::sort_heap(heap.begin(), heap.end(), detail::Better);  // nearest first
  return heap;
}

}  // namespace lodestone
