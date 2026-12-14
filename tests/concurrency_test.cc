// Phase 2 concurrency tests (2.1, 2.3a, D3): one writer, many readers.
//
// What these can show: no reader ever saw a torn vector, a duplicate id, or a
// state that did not exist at some LSN, over the interleavings that happened
// in this run; and (under the tsan preset) no data race on the paths the run
// exercised. What they cannot show: that no interleaving anywhere is wrong.
// The memory-ordering argument for that is in src/vector_table.h.
//
// LODESTONE_STRESS_MS (default 1500) sets how long the stress test runs.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "lodestone/exact_index.h"
#include "lodestone/store.h"
#include "lodestone/test_point.h"
#include "payload.h"

namespace fs = std::filesystem;

namespace lodestone {
namespace {

constexpr uint64_t kSeed = 0xC0FFEE;

fs::path TestDir(const char* tag) {
  // tmpfs when there is one: fsync is free there, so the writer runs fast and
  // the readers race against many more writes. Durability is not tested here.
  fs::path base = fs::exists("/dev/shm") ? fs::path("/dev/shm") : fs::temp_directory_path();
  return base / ("lodestone-conc-" + std::string(tag) + "-" + std::to_string(::getpid()));
}

int StressMs() {
  const char* e = std::getenv("LODESTONE_STRESS_MS");
  return e ? std::atoi(e) : 1500;
}

// Collects reader failures from any thread; the test asserts on them at the end.
struct Violations {
  std::atomic<uint64_t> count{0};
  std::mutex mu;
  std::vector<std::string> first;
  void Add(std::string what) {
    if (count.fetch_add(1) < 5) {
      std::lock_guard<std::mutex> lk(mu);
      first.push_back(std::move(what));
    }
  }
  std::string Report() {
    std::lock_guard<std::mutex> lk(mu);
    std::string s = std::to_string(count.load()) + " violations";
    for (auto& f : first) s += "\n  " + f;
    return s;
  }
};

// The ids a reader sees must be exactly [lo, hi) for some lo < hi: the writer
// keeps that true at every LSN, so anything else is a state that never existed.
bool IsInterval(std::vector<uint64_t> ids, std::string* why) {
  if (ids.empty()) {
    *why = "empty";
    return false;
  }
  std::sort(ids.begin(), ids.end());
  for (size_t i = 1; i < ids.size(); ++i) {
    if (ids[i] == ids[i - 1]) {
      *why = "duplicate id " + std::to_string(ids[i]);
      return false;
    }
    if (ids[i] != ids[i - 1] + 1) {
      *why = "gap between " + std::to_string(ids[i - 1]) + " and " + std::to_string(ids[i]);
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Deterministic: a writer stalled inside a write (after its fsync, holding the
// writer mutex, before publishing) does not stop readers, and they do not see
// the write it has not published yet.
// ---------------------------------------------------------------------------
#ifdef LODESTONE_TEST_POINTS
std::atomic<int> g_stall_state{0};  // 0 off, 1 armed, 2 a thread is stalled, 3 release
std::atomic<const char*> g_stall_at{"wal.after_fsync"};
void StallAt(const char* name) {
  if (std::string(name) != g_stall_at.load()) return;
  int armed = 1;
  if (!g_stall_state.compare_exchange_strong(armed, 2)) return;
  while (g_stall_state.load() != 3) std::this_thread::yield();
}
#endif

TEST(ConcurrencyTest, ReadsDoNotWaitForAStalledWriter) {
#ifndef LODESTONE_TEST_POINTS
  GTEST_SKIP() << "needs LODESTONE_TEST_POINTS (debug, asan, tsan presets)";
#else
  const fs::path dir = TestDir("stall");
  fs::remove_all(dir);
  Options o;
  o.dim = 8;
  std::unique_ptr<Store> st;
  ASSERT_TRUE(Store::Open(dir.string(), o, &st).ok());
  auto p1 = testing::MakePayload(kSeed, 1, o.dim), p2 = testing::MakePayload(kSeed, 2, o.dim);
  ASSERT_TRUE(st->Insert(1, p1.vec, p1.meta).ok());

  g_stall_at = "wal.after_fsync";
  testpoint::SetHook(&StallAt);
  g_stall_state = 1;
  std::thread writer([&] { EXPECT_TRUE(st->Insert(2, p2.vec, p2.meta).ok()); });
  while (g_stall_state.load() != 2) std::this_thread::yield();

  // The writer holds the writer mutex and its record is durable but not
  // published. Every read below would deadlock if it took that mutex.
  std::vector<Hit> hits;
  ASSERT_TRUE(st->Search(p1.vec, 10, {}, &hits).ok());
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, 1u);
  EXPECT_TRUE(st->Get(1, nullptr, nullptr).ok());
  EXPECT_EQ(st->Get(2, nullptr, nullptr).code(), Status::Code::kNotFound);  // durable, not yet visible
  EXPECT_EQ(st->Size(), 1u);

  g_stall_state = 3;
  writer.join();
  testpoint::SetHook(nullptr);
  g_stall_state = 0;
  EXPECT_TRUE(st->Get(2, nullptr, nullptr).ok());
  EXPECT_EQ(st->Size(), 2u);
  st.reset();
  fs::remove_all(dir);
#endif
}

// A checkpoint stalled after writing its snapshot (2.2b, ADR-011) holds up
// neither writes nor reads: only the WAL roll is done under the writer mutex.
TEST(ConcurrencyTest, CheckpointDoesNotStallWrites) {
#ifndef LODESTONE_TEST_POINTS
  GTEST_SKIP() << "needs LODESTONE_TEST_POINTS (debug, asan, tsan presets)";
#else
  const fs::path dir = TestDir("ckpt");
  fs::remove_all(dir);
  Options o;
  o.dim = 8;
  o.checkpoint_wal_bytes = 0;
  std::unique_ptr<Store> st;
  ASSERT_TRUE(Store::Open(dir.string(), o, &st).ok());
  for (uint64_t id = 0; id < 50; ++id) {
    auto p = testing::MakePayload(kSeed, id, o.dim);
    ASSERT_TRUE(st->Insert(id, p.vec, p.meta).ok());
  }
  g_stall_at = "ckpt.after_snapshot_fsync";
  testpoint::SetHook(&StallAt);
  g_stall_state = 1;
  std::thread ckpt([&] { EXPECT_TRUE(st->Checkpoint().ok()); });
  while (g_stall_state.load() != 2) std::this_thread::yield();

  for (uint64_t id = 50; id < 60; ++id) {  // would deadlock if the checkpoint held the writer mutex
    auto p = testing::MakePayload(kSeed, id, o.dim);
    ASSERT_TRUE(st->Insert(id, p.vec, p.meta).ok());
  }
  ASSERT_TRUE(st->Remove(3).ok());
  EXPECT_EQ(st->Size(), 59u);

  g_stall_state = 3;
  ckpt.join();
  testpoint::SetHook(nullptr);
  g_stall_state = 0;
  ASSERT_TRUE(st->Close().ok());
  st.reset();
  ASSERT_TRUE(Store::Open(dir.string(), o, &st).ok());  // snapshot at LSN 50 + the 11 writes after it
  EXPECT_EQ(st->Size(), 59u);
  EXPECT_EQ(st->Get(3, nullptr, nullptr).code(), Status::Code::kNotFound);
  EXPECT_TRUE(st->Get(59, nullptr, nullptr).ok());
  st.reset();
  fs::remove_all(dir);
#endif
}

// ---------------------------------------------------------------------------
// Stress (D3 in-process): one writer keeps the live set an interval [lo, hi)
// at every LSN: insert hi, remove lo, or re-insert (upsert) an id inside it,
// which moves that id to a new slot. Readers check, on every result:
//   - each returned vector/meta is byte-identical to MakePayload(seed, id)
//     (a torn or half-written vector fails this),
//   - each hit's distance equals the distance recomputed from the payload,
//   - no id appears twice in one result,
//   - a full scan (ForEachId, Search with k > live) returns an interval:
//     a reader that saw an upsert's old slot dead but not its new slot, or
//     both, would see a gap or a duplicate. Only snapshot reads pass this.
// ---------------------------------------------------------------------------
struct StressConfig {
  uint32_t dim = 64;
  int readers = 4;
  bool compact = false;
};

struct StressResult {
  uint64_t writes = 0, checkpoints = 0, compactions = 0;
  uint64_t reads = 0, hits_checked = 0, scans_checked = 0;
};

StressResult RunStress(const StressConfig& cfg, Violations* bad) {
  const fs::path dir = TestDir(cfg.compact ? "stress-compact" : "stress");
  fs::remove_all(dir);
  Options o;
  o.dim = cfg.dim;
  o.checkpoint_wal_bytes = 1 << 20;  // automatic checkpoints happen during the run too
  if (cfg.compact) o.compact_min_dead = 256;  // and automatic compactions
  std::unique_ptr<Store> st;
  Status s = Store::Open(dir.string(), o, &st);
  EXPECT_TRUE(s.ok()) << s.ToString();
  if (!s.ok()) return {};

  constexpr uint64_t kMinLive = 64, kMaxLive = 1500;
  std::atomic<uint64_t> hi_hint{0};
  std::atomic<bool> stop{false};
  StressResult r;

  // Seed the interval before readers start, so they never see it empty.
  uint64_t lo = 0, hi = 0;
  for (; hi < kMinLive; ++hi) {
    auto p = testing::MakePayload(kSeed, hi, cfg.dim);
    EXPECT_TRUE(st->Insert(hi, p.vec, p.meta).ok());
  }
  hi_hint = hi;

  std::thread writer([&] {
    std::mt19937_64 rng(1);
    while (!stop.load(std::memory_order_relaxed)) {
      const uint64_t live = hi - lo;
      const double u = std::uniform_real_distribution<>(0, 1)(rng);
      Status ws;
      if (cfg.compact && r.writes % 50 == 49) {
        // Every 50th op, not a coin flip: at p = 0.003 per op, a slow run
        // (ASan on a CI runner: 337 ops in 1.5 s, 2026-12-14) made no
        // explicit compaction 36% of the time and the test failed.
        ws = st->Compact();
        ++r.compactions;
      } else if (live < kMinLive || (live < kMaxLive && u < 0.40)) {
        auto p = testing::MakePayload(kSeed, hi, cfg.dim);
        ws = st->Insert(hi, p.vec, p.meta);
        hi_hint.store(++hi, std::memory_order_relaxed);
      } else if (u < 0.70) {
        ws = st->Remove(lo++);
      } else if (u < 0.995) {
        const uint64_t id = lo + rng() % live;  // upsert: same bytes, new slot
        auto p = testing::MakePayload(kSeed, id, cfg.dim);
        ws = st->Insert(id, p.vec, p.meta);
      } else {
        ws = st->Checkpoint();
        ++r.checkpoints;
      }
      if (!ws.ok()) {
        bad->Add("writer: " + ws.ToString());
        return;
      }
      ++r.writes;
    }
  });

  std::vector<std::thread> readers;
  std::atomic<uint64_t> reads{0}, hits{0}, scans{0};
  for (int t = 0; t < cfg.readers; ++t) {
    readers.emplace_back([&, t] {
      std::mt19937_64 rng(100 + t);
      std::vector<Hit> out;
      std::vector<float> v;
      std::vector<uint8_t> m;
      auto check_hits = [&](const std::vector<float>& q, const std::vector<Hit>& hs) {
        for (size_t i = 0; i < hs.size(); ++i) {
          auto p = testing::MakePayload(kSeed, hs[i].id, cfg.dim);
          const float want = Distance(Metric::kL2, q.data(), p.vec.data(), cfg.dim);
          if (hs[i].distance != want)
            bad->Add("hit id " + std::to_string(hs[i].id) + " distance " + std::to_string(hs[i].distance) +
                     ", payload says " + std::to_string(want) + " (torn vector?)");
          if (i && detail::Better(hs[i], hs[i - 1])) bad->Add("hits out of order");
        }
        hits.fetch_add(hs.size(), std::memory_order_relaxed);
      };
      while (!stop.load(std::memory_order_relaxed)) {
        const int what = static_cast<int>(rng() % 8);
        auto q = testing::MakePayload(kSeed ^ 0xABCD, rng(), cfg.dim).vec;
        if (what < 4) {  // top-10
          if (!st->Search(q, 10, {}, &out).ok()) bad->Add("search failed");
          check_hits(q, out);
          std::vector<uint64_t> ids;
          for (auto& h : out) ids.push_back(h.id);
          std::sort(ids.begin(), ids.end());
          if (std::adjacent_find(ids.begin(), ids.end()) != ids.end()) bad->Add("duplicate id in top-10");
        } else if (what == 4) {  // everything, via the exact scan (HNSW need not reach every node)
          if (!st->Search(q, kMaxLive + 16, {.ef = 64, .exact = true}, &out).ok()) bad->Add("search failed");
          check_hits(q, out);
          std::vector<uint64_t> ids;
          for (auto& h : out) ids.push_back(h.id);
          std::string why;
          if (!IsInterval(ids, &why)) bad->Add("full search is not a state that existed: " + why);
          scans.fetch_add(1, std::memory_order_relaxed);
        } else if (what == 5) {  // everything, via ForEachId
          std::vector<uint64_t> ids;
          if (!st->ForEachId([&](uint64_t id) { ids.push_back(id); }).ok()) bad->Add("for_each failed");
          std::string why;
          if (!IsInterval(ids, &why)) bad->Add("ForEachId is not a state that existed: " + why);
          scans.fetch_add(1, std::memory_order_relaxed);
        } else {  // point lookups
          const uint64_t h = hi_hint.load(std::memory_order_relaxed);
          const uint64_t id = h ? rng() % (h + 8) : 0;
          Status g = st->Get(id, &v, &m);
          if (g.ok()) {
            auto p = testing::MakePayload(kSeed, id, cfg.dim);
            if (v != p.vec || m != p.meta) bad->Add("Get(" + std::to_string(id) + ") bytes differ from payload");
          } else if (g.code() != Status::Code::kNotFound) {
            bad->Add("Get: " + g.ToString());
          }
        }
        reads.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(StressMs()));
  stop = true;
  writer.join();
  for (auto& t : readers) t.join();

  r.reads = reads;
  r.hits_checked = hits;
  r.scans_checked = scans;
  EXPECT_TRUE(st->Close().ok());
  st.reset();

  // Whatever the readers saw, the store on disk must still be the interval.
  s = Store::Open(dir.string(), o, &st);
  EXPECT_TRUE(s.ok()) << s.ToString();
  if (s.ok()) {
    std::vector<uint64_t> ids;
    EXPECT_TRUE(st->ForEachId([&](uint64_t id) { ids.push_back(id); }).ok());
    EXPECT_EQ(ids.size(), hi - lo);
    std::string why;
    EXPECT_TRUE(IsInterval(ids, &why)) << why;
    st.reset();
  }
  fs::remove_all(dir);
  return r;
}

void Print(const char* name, const StressResult& r) {
  std::printf("[ %s ] writes=%llu checkpoints=%llu compactions=%llu reads=%llu hits_checked=%llu scans=%llu\n", name,
              (unsigned long long)r.writes, (unsigned long long)r.checkpoints, (unsigned long long)r.compactions,
              (unsigned long long)r.reads, (unsigned long long)r.hits_checked, (unsigned long long)r.scans_checked);
}

TEST(ConcurrencyTest, SnapshotReadsUnderConcurrentWrites) {
  Violations bad;
  StressResult r = RunStress({}, &bad);
  Print("stress", r);
  EXPECT_EQ(bad.count.load(), 0u) << bad.Report();
  EXPECT_GT(r.writes, 100u);
  EXPECT_GT(r.scans_checked, 10u);
}

// Same, with explicit compactions and a low automatic threshold, so readers
// keep reading old tables while the writer swaps in new ones (2.2a).
TEST(ConcurrencyTest, SnapshotReadsWhileCompacting) {
  Violations bad;
  StressConfig cfg;
  cfg.compact = true;
  StressResult r = RunStress(cfg, &bad);
  Print("stress+compact", r);
  EXPECT_EQ(bad.count.load(), 0u) << bad.Report();
  EXPECT_GT(r.compactions, 0u);
}

}  // namespace
}  // namespace lodestone
