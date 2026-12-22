// VectorTable: the in-memory source of truth, built for one writer and many
// readers that never wait for it (phase 2.1, design note "Concurrency model").
//
// Layout
//   Slots live in chunks that never move: chunk k holds 2^k * 1024 slots, so a
//   fixed array of chunk pointers covers every slot a process can address. A
//   slot is written once, by the writer, before it is published, and is never
//   rewritten. The only thing that changes in a published slot is its `death`
//   LSN, which is an atomic.
//
//   slot fields   id, birth (LSN that created it), death (LSN that killed it,
//                 kAlive while live), prev (older slot of the same id, or
//                 kNoSlot), vector, metadata.
//
// Visibility (snapshot reads)
//   A Version holds the chunks, an id -> newest-slot hash map, and the atomic
//   `visible` LSN. The writer fills a slot, kills the old one, points the map at
//   the new one, and only then stores `visible = L` with release. A reader loads
//   `visible` once with acquire and calls that V. A slot is live for the reader
//   iff birth <= V < death. Everything the writer did for LSNs <= V
//   happens-before the reader's load, so the reader sees exactly the table as
//   of LSN V: never a half-written vector, never an upsert's old and new slot
//   both live, never neither.
//
//   The Store publishes LSN L only after the WAL record for L is durable, so a
//   reader cannot see a write that a crash could still undo.
//
// Versions and reclamation
//   When the id map fills up (and on compaction, phase 2.2) the writer builds a
//   new Version aside and swaps the published shared_ptr. A reader keeps the
//   Version it loaded alive until it drops its Snapshot; the old Version's
//   `visible` is frozen at the swap, so the old map stays complete for it.
//
// Thread rules
//   Writer methods (Upsert, Remove, Contains, Compact, ...) must be serialised
//   by the caller (the Store's writer mutex). Read() and everything on a
//   Snapshot may be called from any thread at any time, concurrently with the
//   writer.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

#include "hnsw.h"
#include "lodestone/mutants.h"
#include "slot_store.h"

namespace lodestone {

// ---------------------------------------------------------------------------
// IdMap: id -> newest slot. Open addressing, linear probing, one writer.
// Keys are never removed (a removed id keeps pointing at its dead slot); the
// map is rebuilt on growth and on compaction.
// ---------------------------------------------------------------------------
class IdMap {
 public:
  explicit IdMap(size_t capacity_pow2) : e_(new Entry[capacity_pow2]), mask_(capacity_pow2 - 1) {}

  size_t capacity() const { return mask_ + 1; }
  size_t used() const { return used_; }
  // Writer: would inserting one new key push the load factor past 1/2?
  bool FullFor(size_t new_keys) const { return 2 * (used_ + new_keys) > capacity(); }

  // Any thread. Returns the newest slot of `id`, or kNoSlot.
  uint64_t Find(uint64_t id) const {
    for (size_t i = Hash(id) & mask_;; i = (i + 1) & mask_) {
      // Acquire pairs with the release in Set(): if we see the slot, we see the key.
      const uint64_t s1 = e_[i].slot1.load(std::memory_order_acquire);
      if (s1 == 0) return kNoSlot;
      if (e_[i].id.load(std::memory_order_relaxed) == id) return s1 - 1;
    }
  }

  // Writer only. Caller checked FullFor(1) when the key may be new.
  void Set(uint64_t id, uint64_t slot) {
    for (size_t i = Hash(id) & mask_;; i = (i + 1) & mask_) {
      const uint64_t s1 = e_[i].slot1.load(std::memory_order_relaxed);
      if (s1 == 0) {
        e_[i].id.store(id, std::memory_order_relaxed);
        e_[i].slot1.store(slot + 1, std::memory_order_release);  // publishes the key too
        ++used_;
        return;
      }
      if (e_[i].id.load(std::memory_order_relaxed) == id) {
        e_[i].slot1.store(slot + 1, std::memory_order_release);
        return;
      }
    }
  }

  // Writer only: visit every (id, newest slot).
  template <class F>
  void ForEach(F&& f) const {
    for (size_t i = 0; i <= mask_; ++i) {
      const uint64_t s1 = e_[i].slot1.load(std::memory_order_relaxed);
      if (s1) f(e_[i].id.load(std::memory_order_relaxed), s1 - 1);
    }
  }

 private:
  struct Entry {
    std::atomic<uint64_t> id{0};
    std::atomic<uint64_t> slot1{0};  // slot + 1; 0 = empty
  };
  static uint64_t Hash(uint64_t x) {  // splitmix64 finaliser
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
  }

  std::unique_ptr<Entry[]> e_;
  size_t mask_;
  size_t used_ = 0;  // writer only
};

// ---------------------------------------------------------------------------
// Version: what a reader pins. `rows`, `live` and `visible` are frozen once a
// newer Version is published.
// ---------------------------------------------------------------------------
struct Version {
  Version(std::shared_ptr<SlotStore> s, size_t map_capacity) : slots(std::move(s)), map(map_capacity) {}
  std::shared_ptr<SlotStore> slots;
  std::shared_ptr<HnswGraph> graph;  // over `slots`; null when HNSW is off. Shared like `slots`.
  IdMap map;
  std::atomic<uint64_t> rows{0};     // slots [0, rows) are fully written
  std::atomic<uint64_t> live{0};     // live ids as of `visible`
  std::atomic<bool> has_deaths{false};
  std::atomic<uint64_t> visible{0};  // the LSN readers may see
};

// ---------------------------------------------------------------------------
// Snapshot: a reader's consistent view as of one LSN. Also the "row view"
// ExactTopK scans (rows/live/id/vec).
// ---------------------------------------------------------------------------
class Snapshot {
 public:
  explicit Snapshot(std::shared_ptr<const Version> v)
      : v_(std::move(v)),
        // Order matters: `visible` first (acquire), then `rows`. Every slot
        // with birth <= lsn_ was counted in `rows` before `visible` was stored.
        lsn_(v_->visible.load(std::memory_order_acquire)),
        rows_(v_->rows.load(std::memory_order_acquire)),
        live_(v_->live.load(std::memory_order_relaxed)),
        slots_(v_->slots.get()) {}

  uint64_t lsn() const { return lsn_; }
  size_t size() const { return live_; }
  const HnswGraph* graph() const { return v_->graph.get(); }
  uint32_t dim() const { return slots_->dim(); }

  size_t rows() const { return rows_; }
  // Any death at or before lsn_ precedes our acquire of visible. Later
  // deaths do not matter. Births are nondecreasing, but rows_ may include
  // an unpublished insert, so check the last birth as well.
  bool AllRowsLive() const {
    if (v_->has_deaths.load(std::memory_order_relaxed) || !rows_) return false;
    size_t off;
    const auto* c = At(rows_ - 1, &off);
    return c->birth[off] <= lsn_;
  }

  bool live(size_t slot) const {
    size_t k, o;
    SlotStore::Locate(slot, &k, &o);
    const SlotStore::Chunk* c = slots_->chunk(k);
    // Relaxed is enough for `death`: if it was set at an LSN <= lsn_, that
    // store happens-before our acquire of `visible`, so we cannot miss it.
    return c->birth[o] <= lsn_ && c->death[o].load(std::memory_order_relaxed) > lsn_;
  }
  uint64_t id(size_t slot) const {
    size_t o;
    return At(slot, &o)->ids[o];
  }
  const float* vec(size_t slot) const {
    size_t o;
    return At(slot, &o)->vecs.get() + o * dim();
  }
  std::span<const uint8_t> meta(size_t slot) const {
    size_t o;
    return At(slot, &o)->meta[o];
  }

  // Point lookup as of lsn_: the map names the newest slot; walk back along
  // `prev` to the one that existed at lsn_. Seeing a slot through the map
  // (acquire) means its fields are visible too.
  bool Get(uint64_t id, std::vector<float>* vec, std::vector<uint8_t>* meta) const {
    for (uint64_t s = v_->map.Find(id); s != kNoSlot;) {
      size_t k, o;
      SlotStore::Locate(s, &k, &o);
      const SlotStore::Chunk* c = slots_->chunk(k);
      if (c->birth[o] > lsn_) {  // written after our snapshot
        s = c->prev[o];
        continue;
      }
      if (c->death[o].load(std::memory_order_relaxed) <= lsn_) return false;
      if (vec) vec->assign(c->vecs.get() + o * dim(), c->vecs.get() + (o + 1) * dim());
      if (meta) *meta = c->meta[o];
      return true;
    }
    return false;
  }

 private:

  const SlotStore::Chunk* At(size_t slot, size_t* off) const {
    size_t k;
    SlotStore::Locate(slot, &k, off);
    return slots_->chunk(k);
  }

  std::shared_ptr<const Version> v_;  // keeps the chunks and the map alive
  uint64_t lsn_;
  size_t rows_;
  size_t live_;
  const SlotStore* slots_;
};

// Approximate top-k over a reader's view (phase 3.2). Same contract as
// ExactTopK: only slots live in `snap`, nearest first, ties by smaller id.
// The graph may hold nodes born after snap.lsn() or already dead; they route
// the search but are never returned. Requires snap.graph().
inline std::vector<Hit> HnswTopK(const Snapshot& snap, std::span<const float> query, uint32_t k, uint32_t ef) {
  thread_local std::vector<HnswGraph::Cand> found;
  const bool all_live = snap.AllRowsLive();
  snap.graph()->Search(query.data(), k, ef, [&](uint32_t node) {
    // The graph can grow after we took the snapshot.
    return all_live ? node < snap.rows() : snap.live(node);
  }, &found);
  std::vector<Hit> out;
  out.reserve(found.size());
  for (const auto& c : found) out.push_back({snap.id(c.second), c.first});
  std::sort(out.begin(), out.end(), detail::Better);
  return out;
}

// ---------------------------------------------------------------------------
// VectorTable
// ---------------------------------------------------------------------------
class VectorTable {
 public:
  // hnsw.m == 0: no graph (Search falls back to the exact scan).
  explicit VectorTable(uint32_t dim, Metric metric = Metric::kL2, HnswParams hnsw = {})
      : dim_(dim), metric_(metric), hnsw_(hnsw) {
    cur_ = std::make_shared<Version>(std::make_shared<SlotStore>(dim), kInitialMap);
    if (hnsw_.m) cur_->graph = std::make_shared<HnswGraph>(cur_->slots.get(), metric_, hnsw_);
    published_.store(cur_, std::memory_order_release);
  }

  uint32_t dim() const { return dim_; }
  bool has_graph() const { return hnsw_.m != 0; }
  // Slots not yet in the graph (recovery loads a snapshot with index = false).
  size_t unindexed() const { return cur_->graph ? rows() - cur_->graph->size() : 0; }

  // ---- readers: any thread ----
  Snapshot Read() const { return Snapshot(published_.load(std::memory_order_acquire)); }

  // ---- writer: serialised by the caller ----
  bool Contains(uint64_t id) const { return LiveSlot(id) != kNoSlot; }
  size_t size() const { return cur_->live.load(std::memory_order_relaxed); }
  size_t rows() const { return cur_->rows.load(std::memory_order_relaxed); }
  uint64_t lsn() const { return cur_->visible.load(std::memory_order_relaxed); }

  // LSNs passed to Upsert/Remove must increase. Each call publishes `lsn`.
  // index = false leaves the slot out of the graph; only recovery does that,
  // and it then calls LoadGraph() or IndexRemaining() before any indexed write.
  void Upsert(uint64_t lsn, uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta,
              bool index = true) {
    const uint64_t old = cur_->map.Find(id);
    if (old == kNoSlot && cur_->map.FullFor(1)) Grow();
    Version& v = *cur_;
    const uint64_t old_live = LiveSlot(id);

    const uint64_t s = v.rows.load(std::memory_order_relaxed);
    size_t k, o;
    SlotStore::Locate(s, &k, &o);
    SlotStore::Chunk* c = v.slots->Ensure(k);
    c->ids[o] = id;
    c->birth[o] = lsn;
    c->prev[o] = old;
    c->death[o].store(kAlive, std::memory_order_relaxed);
    c->meta[o].assign(meta.begin(), meta.end());
    if constexpr (!mutants::kPublishBeforeWrite) std::memcpy(c->vecs.get() + o * dim_, vec.data(), dim_ * sizeof(float));
    v.rows.store(s + 1, std::memory_order_release);

    if (old_live != kNoSlot) {
      v.has_deaths.store(true, std::memory_order_relaxed);
      Death(old_live).store(lsn, std::memory_order_relaxed);
    } else {
      v.live.store(v.live.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    // Into the graph before `visible` moves, so a reader at this LSN can find it.
    if (index && v.graph) v.graph->Insert(static_cast<uint32_t>(s));
    v.map.Set(id, s);
    v.visible.store(lsn, std::memory_order_release);  // the publication point
    if constexpr (mutants::kPublishBeforeWrite) {
      // Mutant (D3 mutation check): the vector lands after readers may see it.
      std::memcpy(c->vecs.get() + o * dim_, vec.data(), dim_ * sizeof(float));
    }
  }

  bool Remove(uint64_t lsn, uint64_t id) {
    const uint64_t s = LiveSlot(id);
    if (s == kNoSlot) return false;
    Version& v = *cur_;
    v.has_deaths.store(true, std::memory_order_relaxed);
    Death(s).store(lsn, std::memory_order_relaxed);
    v.live.store(v.live.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
    v.visible.store(lsn, std::memory_order_release);
    return true;
  }

  // Writer: inserts the slots that Upsert(index = false) left out, in order.
  void IndexRemaining() {
    if (!cur_->graph) return;
    for (size_t s = cur_->graph->size(); s < rows(); ++s) cur_->graph->Insert(static_cast<uint32_t>(s));
  }
  // Writer: replaces the graph with an image built over slots 0..rows()-1.
  // False (graph left empty) if the image does not fit; the caller rebuilds.
  bool LoadGraph(const GraphImage& img) {
    if (!cur_->graph || cur_->graph->size() != 0 || img.size() != rows()) return false;
    return cur_->graph->Load(img);
  }
  // Any thread, on a reader's view: the graph restricted to the slots live in
  // `snap`, numbered as a snapshot of `snap` would number them (the i-th live
  // slot is node i). What a checkpoint writes to index/<lsn>.hnsw.
  static GraphImage GraphImageOf(const Snapshot& snap) {
    std::vector<uint32_t> remap(snap.rows(), HnswGraph::kNone);
    uint32_t n = 0;
    for (size_t s = 0; s < snap.rows(); ++s)
      if (snap.live(s)) remap[s] = n++;
    return snap.graph()->Consolidate(remap, n);
  }

  // Publishes `lsn` without a change (end of recovery). Must not go backwards.
  void PublishLsn(uint64_t lsn) { cur_->visible.store(lsn, std::memory_order_release); }

  // Dead slots (tombstoned or replaced) still holding memory.
  size_t dead() const { return rows() - size(); }

  // Rebuilds the table from its live slots into fresh chunks and a fresh map,
  // and publishes it. Readers still on the old Version keep it (and its
  // memory) until they drop their Snapshot. Phase 2.2a.
  void Compact() {
    const Snapshot snap(cur_);  // writer's own view: everything published
    size_t cap = kInitialMap;
    while (2 * snap.size() > cap) cap *= 2;
    auto nv = std::make_shared<Version>(std::make_shared<SlotStore>(dim_), cap);
    uint64_t n = 0;
    for (size_t s = 0; s < snap.rows(); ++s) {
      if (!snap.live(s)) continue;
      size_t k, o;
      SlotStore::Locate(n, &k, &o);
      SlotStore::Chunk* c = nv->slots->Ensure(k);
      const uint64_t id = snap.id(s);
      c->ids[o] = id;
      c->birth[o] = BirthOf(s);
      c->prev[o] = kNoSlot;
      c->death[o].store(kAlive, std::memory_order_relaxed);
      auto m = snap.meta(s);
      c->meta[o].assign(m.begin(), m.end());
      std::memcpy(c->vecs.get() + o * dim_, snap.vec(s), dim_ * sizeof(float));
      nv->map.Set(id, n);
      ++n;
    }
    nv->rows.store(n, std::memory_order_relaxed);
    nv->live.store(n, std::memory_order_relaxed);
    nv->visible.store(snap.lsn(), std::memory_order_relaxed);
    if (cur_->graph) {
      // Same numbering as the copy above (i-th live slot -> slot i), so the
      // repaired image drops straight onto the new chunks.
      nv->graph = std::make_shared<HnswGraph>(nv->slots.get(), metric_, hnsw_);
      if (cur_->graph->size() == snap.rows()) {
        const bool ok = nv->graph->Load(GraphImageOf(snap));
        (void)ok;  // built from our own graph: cannot fail; a failure would leave it empty, and we reindex
      }
      for (size_t s = nv->graph->size(); s < n; ++s) nv->graph->Insert(static_cast<uint32_t>(s));
    }
    Publish(std::move(nv));
  }

  // Number of Versions published so far (map growths + compactions). Tests.
  uint64_t versions() const { return versions_; }

 private:
  static constexpr size_t kInitialMap = 1024;

  std::atomic<uint64_t>& Death(uint64_t s) {
    size_t k, o;
    SlotStore::Locate(s, &k, &o);
    return cur_->slots->mut(k)->death[o];
  }
  uint64_t BirthOf(uint64_t s) const {
    size_t k, o;
    SlotStore::Locate(s, &k, &o);
    return cur_->slots->chunk(k)->birth[o];
  }
  // Writer: the newest slot of `id` if it is live now, else kNoSlot.
  uint64_t LiveSlot(uint64_t id) const {
    const uint64_t s = cur_->map.Find(id);
    if (s == kNoSlot) return kNoSlot;
    size_t k, o;
    SlotStore::Locate(s, &k, &o);
    return cur_->slots->chunk(k)->death[o].load(std::memory_order_relaxed) == kAlive ? s : kNoSlot;
  }

  // The map is at half load: new Version, same chunks, map twice the size.
  void Grow() {
    auto nv = std::make_shared<Version>(cur_->slots, cur_->map.capacity() * 2);
    nv->graph = cur_->graph;
    cur_->map.ForEach([&](uint64_t id, uint64_t s) { nv->map.Set(id, s); });
    nv->rows.store(cur_->rows.load(std::memory_order_relaxed), std::memory_order_relaxed);
    nv->live.store(cur_->live.load(std::memory_order_relaxed), std::memory_order_relaxed);
    nv->has_deaths.store(cur_->has_deaths.load(std::memory_order_relaxed), std::memory_order_relaxed);
    nv->visible.store(cur_->visible.load(std::memory_order_relaxed), std::memory_order_relaxed);
    Publish(std::move(nv));
  }

  void Publish(std::shared_ptr<Version> nv) {
    cur_ = std::move(nv);
    // Release: a reader that loads this pointer sees the Version fully built.
    published_.store(cur_, std::memory_order_release);
    ++versions_;
  }

  const uint32_t dim_;
  const Metric metric_;
  const HnswParams hnsw_;
  std::shared_ptr<Version> cur_;                         // writer's handle
  std::atomic<std::shared_ptr<const Version>> published_;  // readers' handle
  uint64_t versions_ = 0;
};

}  // namespace lodestone
