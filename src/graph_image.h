// GraphImage: an HNSW graph as plain arrays, with nodes numbered 0..n-1.
//
// It is the one shape a graph takes outside a live HnswGraph:
//   - compaction builds one from the old graph (dead nodes dropped, neighbour
//     lists repaired) and loads it into the new graph;
//   - a checkpoint builds one the same way and writes it to index/<lsn>.hnsw;
//   - recovery reads that file back into one and loads it.
// Node i of an image is the i-th live slot in slot order, which is also the
// slot it lands in when a snapshot is loaded or a table is compacted.
#pragma once

#include <cstdint>
#include <vector>

namespace lodestone {

struct GraphImage {
  uint32_t m = 0;                // max neighbours on layers >= 1 (Mmax)
  uint32_t m0 = 0;               // max neighbours on layer 0 (Mmax0)
  uint32_t ef_construction = 0;  // recorded so a loaded graph is not mixed with other settings
  uint32_t entry = 0;            // entry point; meaningless when max_level < 0
  int32_t max_level = -1;        // level of the entry point; -1 = empty graph

  std::vector<uint8_t> level;       // per node
  std::vector<uint32_t> l0;         // per node: [count, m0 entries]
  std::vector<uint64_t> upper_off;  // per node + 1: start of the node's upper lists in `upper`
  std::vector<uint32_t> upper;      // per node, layers 1..level: [count, m entries] each

  size_t size() const { return level.size(); }
  uint32_t* L0(uint32_t node) { return l0.data() + size_t{node} * (1 + m0); }
  const uint32_t* L0(uint32_t node) const { return l0.data() + size_t{node} * (1 + m0); }
  // Layer lc >= 1 of `node` (lc <= level[node]).
  uint32_t* Upper(uint32_t node, int lc) { return upper.data() + upper_off[node] + size_t(lc - 1) * (1 + m); }
  const uint32_t* Upper(uint32_t node, int lc) const {
    return upper.data() + upper_off[node] + size_t(lc - 1) * (1 + m);
  }
  const uint32_t* List(uint32_t node, int lc) const { return lc == 0 ? L0(node) : Upper(node, lc); }
};

}  // namespace lodestone
