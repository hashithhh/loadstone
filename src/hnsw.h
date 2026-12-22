// HnswGraph: Hierarchical Navigable Small World graph over the slots of one
// SlotStore (phase 3.1 / 3.2).
//
// Built from the paper, not from hnswlib's source (ADR-001):
//   Malkov & Yashunin, "Efficient and robust approximate nearest neighbor
//   search using Hierarchical Navigable Small World graphs", arXiv:1603.09320.
// Checked against the paper on 2026-12-13 (docs/adr/016-hnsw-parameters.md):
//   - level l = floor(-ln(unif(0..1)) * mL), mL = 1/ln(M)       (Alg. 1 line 4, §4.1)
//   - Mmax = M on layers >= 1, Mmax0 = 2M on layer 0             (§4.1)
//   - INSERT: greedy (ef = 1) down to layer l+1, then SEARCH-LAYER with
//     efConstruction on min(L, l)..0, connect to SELECT-NEIGHBORS(q, W, M),
//     shrink any neighbour that now has more than Mmax(0) links with the same
//     selection, carry all of W down as the next layer's entry points (Alg. 1)
//   - SEARCH-LAYER: candidate min-queue C, result max-queue W of size ef,
//     stop when the nearest candidate is farther than the farthest result (Alg. 2)
//   - SELECT-NEIGHBORS-HEURISTIC with extendCandidates = false (the paper's
//     default) and keepPrunedConnections = false (Alg. 4); the simple
//     closest-M selection (Alg. 3) is kept behind HnswParams::heuristic
//   - K-NN-SEARCH: greedy to layer 1, SEARCH-LAYER(ef) on layer 0, take K (Alg. 5)
//
// Two deliberate departures, both stated in ADR-016:
//   1. Alg. 4 keeps a candidate e only if it is "closer to q than to any
//      already selected r". Read strictly (keep iff d(e,q) < d(e,r) for all r),
//      an exact duplicate of q (an upsert with the same bytes) gets selected
//      first at distance 0 and then prunes every other candidate, because
//      d(e,q) == d(e,dup) for all e: the two copies end up linked only to each
//      other. We prune e only if some r is strictly closer to it than q is.
//   2. The paper has no deletes. Dead slots (deleted or replaced, ADR-013) stay
//      in the graph as routing points; the layer-0 search walks through them
//      but only live slots enter the result list W (and so the ef bound).
//      Compaction drops them and repairs the lists that pointed at them
//      (Consolidate below).
//
// Concurrency (ADR-015, option 3): one writer, readers that never wait.
//   Every neighbour list has a fixed capacity (Mmax or Mmax0) of
//   std::atomic<uint32_t> entries plus an atomic count, in chunks that never
//   move. The writer rewrites a list in place: entries first, count last, all
//   with release stores. A reader loads the count and the entries with acquire.
//   A reader can see a list halfway through a rewrite, i.e. a mix of old and
//   new neighbours; every entry it can see is still the id of a node whose
//   vector, level and own lists were written before that id was first stored
//   anywhere (release/acquire on the entry orders them). So a concurrent rewrite
//   can change the route a search takes, never what a result's bytes are.
//   Whether a node may be *returned* is decided by the caller's snapshot
//   (birth <= V < death), not by the graph.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <queue>
#include <random>
#include <utility>
#include <vector>

#include "graph_image.h"
#include "lodestone/exact_index.h"
#include "lodestone/store.h"
#include "slot_store.h"

namespace lodestone {

struct HnswParams {
  uint32_t m = 0;  // 0 = no graph
  uint32_t ef_construction = 0;
  uint64_t seed = 0x4c6f6465ull;  // level draws; fixed so single-threaded builds repeat
  bool heuristic = true;          // Alg. 4 (true) or Alg. 3 (false)
};

class HnswGraph {
 public:
  using Cand = std::pair<float, uint32_t>;  // (distance, node)
  static constexpr uint32_t kNone = UINT32_MAX;
  static constexpr int kMaxLevel = 31;

  HnswGraph(const SlotStore* slots, Metric metric, const HnswParams& p)
      : slots_(slots),
        metric_(metric),
        p_(p),
        m_(p.m),
        m0_(2 * p.m),
        ml_(1.0 / std::log(static_cast<double>(std::max<uint32_t>(p.m, 2)))),
        rng_(p.seed) {}
  ~HnswGraph() {
    for (auto& c : chunks_) delete c.load(std::memory_order_relaxed);
  }
  HnswGraph(const HnswGraph&) = delete;
  HnswGraph& operator=(const HnswGraph&) = delete;

  const HnswParams& params() const { return p_; }
  uint32_t m() const { return m_; }
  uint32_t m0() const { return m0_; }
  // Nodes inserted so far (writer's count; readers use it as a size hint only).
  uint32_t size() const { return size_.load(std::memory_order_relaxed); }

  // ---- writer ---------------------------------------------------------------

  // Alg. 1. `node` is a slot whose vector is already written; nodes are
  // inserted in increasing order with no gaps (node == size()).
  void Insert(uint32_t node) {
    Chunk* c = EnsureChunk(node);
    size_t off = Off(node);
    const int l = RandomLevel();
    c->level[off] = static_cast<uint8_t>(l);
    if (l > 0) c->upper[off].reset(new std::atomic<uint32_t>[size_t(l) * (1 + m_)]());
    size_.store(node + 1, std::memory_order_relaxed);

    const uint64_t top = top_.load(std::memory_order_relaxed);
    if (top == kEmpty) {
      top_.store(Pack(node, l), std::memory_order_release);
      return;
    }
    const float* q = Vec(node);
    uint32_t ep = TopEntry(top);
    const int L = TopLevel(top);
    float dep = Dist(q, ep);
    for (int lc = L; lc > l; --lc) Greedy(q, lc, &ep, &dep);

    std::vector<Cand> eps{{dep, ep}};
    std::vector<Cand> w;
    std::vector<uint32_t> nbrs;
    for (int lc = std::min(L, l); lc >= 0; --lc) {
      // Dead nodes are candidates like any other (departure 2): the paper's
      // INSERT knows no deletes, and compaction repairs lists later.
      SearchLayer(q, eps, p_.ef_construction, lc, [](uint32_t) { return true; }, &w);
      Select(q, w, m_, &nbrs);  // w is sorted nearest first
      // Own list first: a reader that reaches `node` through a link below sees it.
      SetList(node, lc, nbrs);
      for (uint32_t e : nbrs) Link(e, node, lc);
      eps = w;
    }
    if (l > L) top_.store(Pack(node, l), std::memory_order_release);
  }

  // Loads a graph image into this (empty) graph. The slots 0..img.size()-1
  // must already hold the vectors the image was built over. Returns false,
  // leaving the graph empty, if the image does not fit these parameters or is
  // inconsistent (a neighbour id out of range, a count over capacity).
  bool Load(const GraphImage& img) {
    if (size() != 0 || img.m != m_ || img.m0 != m0_) return false;
    const size_t n = img.size();
    if (n >= kNone || img.l0.size() != n * (1 + m0_) || img.upper_off.size() != n + 1) return false;
    if (n == 0) return img.max_level < 0;
    if (img.max_level < 0 || img.max_level > kMaxLevel || img.entry >= n || img.level[img.entry] != img.max_level)
      return false;
    for (uint32_t v = 0; v < n; ++v) {
      const int lv = img.level[v];
      if (lv > img.max_level || img.upper_off[v + 1] - img.upper_off[v] != size_t(lv) * (1 + m_)) return false;
      for (int lc = 0; lc <= lv; ++lc) {
        const uint32_t* lst = img.List(v, lc);
        if (lst[0] > Cap(lc)) return false;
        for (uint32_t i = 1; i <= lst[0]; ++i)
          if (lst[i] >= n || img.level[lst[i]] < lc) return false;
      }
    }
    if (img.upper_off[n] != img.upper.size()) return false;
    for (uint32_t v = 0; v < n; ++v) {
      Chunk* c = EnsureChunk(v);
      const size_t off = Off(v);
      const int lv = img.level[v];
      c->level[off] = static_cast<uint8_t>(lv);
      if (lv > 0) c->upper[off].reset(new std::atomic<uint32_t>[size_t(lv) * (1 + m_)]());
      for (int lc = 0; lc <= lv; ++lc) {
        const uint32_t* lst = img.List(v, lc);
        SetList(v, lc, {lst + 1, lst + 1 + lst[0]});
      }
    }
    size_.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
    top_.store(Pack(img.entry, img.max_level), std::memory_order_release);
    return true;
  }

  // ---- any thread -------------------------------------------------------------

  // Mean out-degree on layer lc over nodes that reach it (diagnostics, 3.4a).
  double MeanDegree(int lc) const {
    uint64_t sum = 0, cnt = 0;
    std::vector<uint32_t> list;
    for (uint32_t v = 0; v < size(); ++v) {
      if (Level(v) < lc) continue;
      ReadList(v, lc, &list);
      sum += list.size();
      ++cnt;
    }
    return cnt ? double(sum) / double(cnt) : 0.0;
  }

  // Alg. 5. Returns up to k (distance, node) pairs for which live(node) holds,
  // nearest first. ef is raised to k if smaller.
  template <class Live>
  void Search(const float* q, uint32_t k, uint32_t ef, const Live& live, std::vector<Cand>* out) const {
    out->clear();
    const uint64_t top = top_.load(std::memory_order_acquire);
    if (top == kEmpty || k == 0) return;
    uint32_t ep = TopEntry(top);
    float dep = Dist(q, ep);
    for (int lc = TopLevel(top); lc > 0; --lc) Greedy(q, lc, &ep, &dep);
    SearchLayer(q, {{dep, ep}}, std::max(ef, k), 0, live, out);
    if (out->size() > k) out->resize(k);
  }

  // Builds an image of this graph restricted to the nodes for which
  // remap[node] != kNone, renumbered to remap[node] (0..n_new-1).
  //
  // A kept node whose list named a dropped node gets its list rebuilt: the
  // candidates are its kept neighbours plus the kept neighbours of each dropped
  // one (one hop of repair, as FreshDiskANN's delete consolidation does), cut to
  // the efConstruction nearest, then SELECT-NEIGHBORS. Lists that lost nothing
  // are copied unchanged. The entry point is a kept node of the highest level.
  //
  // Safe to run while the writer inserts (the checkpoint does): it only reads
  // lists through atomics, and any node id it finds there is fully written.
  // Nodes at or past remap.size() (inserted after the caller's view) count as
  // dropped.
  GraphImage Consolidate(const std::vector<uint32_t>& remap, uint32_t n_new) const {
    GraphImage img;
    img.m = m_;
    img.m0 = m0_;
    img.ef_construction = p_.ef_construction;
    img.level.assign(n_new, 0);
    img.l0.assign(size_t{n_new} * (1 + m0_), 0);
    img.upper_off.assign(size_t{n_new} + 1, 0);
    auto kept = [&](uint32_t v) { return v < remap.size() && remap[v] != kNone; };

    for (uint32_t v = 0; v < remap.size(); ++v)
      if (kept(v)) img.level[remap[v]] = static_cast<uint8_t>(Level(v));
    for (uint32_t i = 0; i < n_new; ++i) img.upper_off[i + 1] = img.upper_off[i] + size_t(img.level[i]) * (1 + m_);
    img.upper.assign(img.upper_off[n_new], 0);

    std::vector<uint32_t> list, extra, chosen;
    std::vector<Cand> cand;
    for (uint32_t v = 0; v < remap.size(); ++v) {
      if (!kept(v)) continue;
      const uint32_t nv = remap[v];
      const int lv = img.level[nv];
      if (img.max_level < lv) {
        img.max_level = lv;
        img.entry = nv;
      }
      for (int lc = 0; lc <= lv; ++lc) {
        ReadList(v, lc, &list);
        bool lost = false;
        extra.clear();
        for (uint32_t u : list) {
          if (kept(u)) continue;
          lost = true;
          std::vector<uint32_t> second;
          ReadList(u, lc, &second);
          for (uint32_t w : second)
            if (w != v && kept(w)) extra.push_back(w);
        }
        uint32_t* dst = lc == 0 ? img.L0(nv) : img.Upper(nv, lc);
        if (!lost) {
          dst[0] = static_cast<uint32_t>(list.size());
          for (size_t i = 0; i < list.size(); ++i) dst[1 + i] = remap[list[i]];
          continue;
        }
        // Keep every surviving neighbour: each was accepted once (by SELECT or
        // as a back-link) and is still a valid edge. Re-running SELECT over
        // the whole list here re-prunes the back-links that a build adds on
        // top of SELECT's choices, and with 10% deleted ~88% of layer-0 lists
        // lose something, so the graph thins out (3.4a: mean layer-0 degree
        // 20.3 -> 14.7, recall@10 at ef 64 0.985 -> 0.971 on 200k).
        // Only the freed places are refilled, from the dropped nodes' kept
        // neighbours: first by the same heuristic, seeded with the survivors,
        // then nearest-first up to the list's old length.
        chosen.clear();
        for (uint32_t u : list)
          if (kept(u)) chosen.push_back(u);
        const uint32_t want = std::min<uint32_t>(static_cast<uint32_t>(list.size()), Cap(lc));
        cand.clear();
        const float* qv = Vec(v);
        std::sort(extra.begin(), extra.end());
        extra.erase(std::unique(extra.begin(), extra.end()), extra.end());
        for (uint32_t w : extra)
          if (std::find(chosen.begin(), chosen.end(), w) == chosen.end()) cand.push_back({Dist(qv, w), w});
        std::sort(cand.begin(), cand.end());
        if (cand.size() > p_.ef_construction) cand.resize(p_.ef_construction);
        Fill(cand, want, &chosen);
        dst[0] = static_cast<uint32_t>(chosen.size());
        for (size_t i = 0; i < chosen.size(); ++i) dst[1 + i] = remap[chosen[i]];
      }
    }
    return img;
  }

 private:
  static constexpr uint64_t kEmpty = UINT64_MAX;
  static uint64_t Pack(uint32_t node, int level) { return (uint64_t(uint32_t(level)) << 32) | node; }
  static uint32_t TopEntry(uint64_t t) { return static_cast<uint32_t>(t); }
  static int TopLevel(uint64_t t) { return static_cast<int>(t >> 32); }

  // Per node, parallel to the slot chunks: level, the layer-0 list in place,
  // and a pointer to the upper-layer lists (allocated at insert, never moved).
  struct Chunk {
    Chunk(size_t n, uint32_t m0)
        : level(new uint8_t[n]()),
          upper(new std::unique_ptr<std::atomic<uint32_t>[]>[n]),
          l0(new std::atomic<uint32_t>[n * (1 + m0)]()) {}
    std::unique_ptr<uint8_t[]> level;
    std::unique_ptr<std::unique_ptr<std::atomic<uint32_t>[]>[]> upper;
    std::unique_ptr<std::atomic<uint32_t>[]> l0;
  };

  // Generation-stamped visited marks, one array per thread, reused across
  // searches so a query does not allocate O(n).
  struct Visited {
    std::vector<uint32_t> mark;
    uint32_t gen = 0;
    void Reset(size_t n) {
      if (mark.size() < n) mark.resize(n, 0);
      if (++gen == 0) {
        std::fill(mark.begin(), mark.end(), 0);
        gen = 1;
      }
    }
    bool TestAndSet(uint32_t i) {  // true if already visited
      if (i >= mark.size()) mark.resize(std::max<size_t>(size_t{i} + 1, mark.size() * 2), 0);
      if (mark[i] == gen) return true;
      mark[i] = gen;
      return false;
    }
  };
  static Visited& ThreadVisited() {
    thread_local Visited v;
    return v;
  }

  uint32_t Cap(int lc) const { return lc == 0 ? m0_ : m_; }
  static size_t Off(uint32_t node) {
    size_t k, o;
    SlotStore::Locate(node, &k, &o);
    return o;
  }
  const Chunk* ChunkOf(uint32_t node) const {
    size_t k, o;
    SlotStore::Locate(node, &k, &o);
    return chunks_[k].load(std::memory_order_acquire);
  }
  Chunk* EnsureChunk(uint32_t node) {
    size_t k, o;
    SlotStore::Locate(node, &k, &o);
    Chunk* c = chunks_[k].load(std::memory_order_relaxed);
    if (!c) {
      c = new Chunk(SlotStore::ChunkSlots(k), m0_);
      chunks_[k].store(c, std::memory_order_release);
    }
    return c;
  }
  int Level(uint32_t node) const { return ChunkOf(node)->level[Off(node)]; }
  // [count, entries...] of `node` at layer lc.
  std::atomic<uint32_t>* ListPtr(uint32_t node, int lc) const {
    const Chunk* c = ChunkOf(node);
    const size_t off = Off(node);
    if (lc == 0) return c->l0.get() + off * (1 + m0_);
    return c->upper[off].get() + size_t(lc - 1) * (1 + m_);
  }
  void ReadList(uint32_t node, int lc, std::vector<uint32_t>* out) const {
    std::atomic<uint32_t>* p = ListPtr(node, lc);
    const uint32_t n = std::min(p[0].load(std::memory_order_acquire), Cap(lc));
    out->resize(n);
    for (uint32_t i = 0; i < n; ++i) (*out)[i] = p[1 + i].load(std::memory_order_acquire);
  }
  // Writer: entries first, count last.
  void SetList(uint32_t node, int lc, const std::vector<uint32_t>& v) {
    std::atomic<uint32_t>* p = ListPtr(node, lc);
    for (size_t i = 0; i < v.size(); ++i) p[1 + i].store(v[i], std::memory_order_release);
    p[0].store(static_cast<uint32_t>(v.size()), std::memory_order_release);
  }

  const float* Vec(uint32_t node) const {
    size_t k, o;
    SlotStore::Locate(node, &k, &o);
    return slots_->chunk(k)->vecs.get() + o * slots_->dim();
  }
  float Dist(const float* q, uint32_t node) const { return Distance(metric_, q, Vec(node), slots_->dim()); }

  int RandomLevel() {
    // unif(0..1) excluding 0, so -ln(u) is finite.
    const double u = (static_cast<double>(rng_() >> 11) + 1.0) * 0x1.0p-53;
    const double l = std::floor(-std::log(u) * ml_);
    return static_cast<int>(std::min<double>(l, kMaxLevel));
  }

  // SEARCH-LAYER with ef = 1: move to the nearest neighbour until none is nearer.
  void Greedy(const float* q, int lc, uint32_t* ep, float* dep) const {
    std::vector<uint32_t> list;
    for (bool moved = true; moved;) {
      moved = false;
      ReadList(*ep, lc, &list);
      for (uint32_t e : list) {
        const float d = Dist(q, e);
        if (d < *dep) {
          *dep = d;
          *ep = e;
          moved = true;
        }
      }
    }
  }

  // Alg. 2, with W restricted to nodes for which live() holds. Output sorted
  // nearest first.
  template <class Live>
  void SearchLayer(const float* q, const std::vector<Cand>& eps, uint32_t ef, int lc, const Live& live,
                   std::vector<Cand>* out) const {
    Visited& vis = ThreadVisited();
    vis.Reset(size());
    std::priority_queue<Cand, std::vector<Cand>, std::greater<Cand>> cand;  // nearest on top
    std::priority_queue<Cand> w;                                            // farthest on top
    for (const Cand& e : eps) {
      if (vis.TestAndSet(e.second)) continue;
      cand.push(e);
      if (live(e.second)) w.push(e);
    }
    while (w.size() > ef) w.pop();
    std::vector<uint32_t> list;
    while (!cand.empty()) {
      const Cand c = cand.top();
      if (w.size() >= ef && c.first > w.top().first) break;  // every result is evaluated
      cand.pop();
      ReadList(c.second, lc, &list);
      // Gather fresh neighbours in place. Marking depends only on list
      // order, so we can start fetching vectors before updating either heap.
      size_t fresh = 0;
      for (uint32_t e : list) {
        if (vis.TestAndSet(e)) continue;
        list[fresh++] = e;
#if defined(__GNUC__) || defined(__clang__)
        const float* v = Vec(e);
        for (size_t j = 0; j < std::min<size_t>(slots_->dim(), 128); j += 32)
          __builtin_prefetch(v + j);
#endif
      }
      for (size_t i = 0; i < fresh; ++i) {
        const uint32_t e = list[i];
        const float d = Dist(q, e);
        if (w.size() < ef || d < w.top().first) {
          cand.push({d, e});
          if (live(e)) {
            w.push({d, e});
            if (w.size() > ef) w.pop();
          }
        }
      }
    }
    out->resize(w.size());
    for (size_t i = w.size(); i-- > 0; w.pop()) (*out)[i] = w.top();
  }

  // Alg. 4 (or Alg. 3). `cand` sorted nearest first.
  void Select(const float* base, const std::vector<Cand>& cand, uint32_t m, std::vector<uint32_t>* out) const {
    out->clear();
    if (!p_.heuristic) {
      for (size_t i = 0; i < cand.size() && out->size() < m; ++i) out->push_back(cand[i].second);
      return;
    }
    (void)base;
    for (const Cand& e : cand) {
      if (out->size() >= m) break;
      const float* ev = Vec(e.second);
      bool good = true;
      for (uint32_t r : *out) {
        // Departure 1 in the header: prune only if r is strictly closer to e than the base is.
        if (Dist(ev, r) < e.first) {
          good = false;
          break;
        }
      }
      if (good) out->push_back(e.second);
    }
  }

  // Repair fill for Consolidate: adds candidates (sorted nearest first, none
  // already in *out) to *out until it holds `want`. Pass 1 is the Alg. 4 test
  // against everything already in *out; pass 2 takes the nearest of the rest
  // (Alg. 4's keepPrunedConnections), so a repaired list keeps its length.
  void Fill(const std::vector<Cand>& cand, uint32_t want, std::vector<uint32_t>* out) const {
    if (out->size() >= want || cand.empty()) return;
    std::vector<bool> taken(cand.size(), false);
    if (p_.heuristic) {
      for (size_t i = 0; i < cand.size() && out->size() < want; ++i) {
        const float* ev = Vec(cand[i].second);
        bool good = true;
        for (uint32_t r : *out)
          if (Dist(ev, r) < cand[i].first) {
            good = false;
            break;
          }
        if (good) {
          out->push_back(cand[i].second);
          taken[i] = true;
        }
      }
    }
    for (size_t i = 0; i < cand.size() && out->size() < want; ++i)
      if (!taken[i]) out->push_back(cand[i].second);
  }

  // Alg. 1 lines 11-16: add `node` to e's list at lc; shrink if over capacity.
  void Link(uint32_t e, uint32_t node, int lc) {
    std::atomic<uint32_t>* p = ListPtr(e, lc);
    const uint32_t n = p[0].load(std::memory_order_relaxed);
    if (n < Cap(lc)) {
      p[1 + n].store(node, std::memory_order_release);
      p[0].store(n + 1, std::memory_order_release);
      return;
    }
    const float* ev = Vec(e);
    std::vector<Cand> cand;
    cand.reserve(n + 1);
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t u = p[1 + i].load(std::memory_order_relaxed);
      cand.push_back({Dist(ev, u), u});
    }
    cand.push_back({Dist(ev, node), node});
    std::vector<uint32_t> keep;
    std::sort(cand.begin(), cand.end());
    Select(ev, cand, Cap(lc), &keep);
    SetList(e, lc, keep);
  }

  const SlotStore* slots_;
  const Metric metric_;
  const HnswParams p_;
  const uint32_t m_, m0_;
  const double ml_;
  std::mt19937_64 rng_;                                    // writer only
  std::atomic<uint32_t> size_{0};                          // written by the writer
  std::atomic<uint64_t> top_{kEmpty};                      // (max level << 32) | entry point
  std::array<std::atomic<Chunk*>, SlotStore::kMaxChunks> chunks_{};
};

}  // namespace lodestone
