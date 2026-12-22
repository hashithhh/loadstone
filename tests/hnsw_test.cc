// HNSW (phase 3): the graph on its own, and through the Store (index file,
// rebuild, compaction). Recall here is a smoke test on small synthetic data;
// the measured numbers (D4) come from tools/bench/hnsw_bench on SIFT1M.
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "hnsw.h"
#include "lodestone/distance.h"
#include "lodestone/exact_index.h"
#include "lodestone/store.h"
#include "payload.h"
#include "vector_table.h"

namespace fs = std::filesystem;

namespace lodestone {
namespace {

constexpr uint32_t kDim = 16;

// Clustered data: 20 centres, Gaussian noise around each. Closer to real
// embeddings than uniform noise, and hard for a broken graph.
std::vector<float> Clustered(uint64_t seed, uint64_t id) {
  std::mt19937_64 c(seed ^ (id % 20) * 0x9E37), r(seed * 31 + id);
  std::uniform_real_distribution<float> u(-10, 10);
  std::normal_distribution<float> g(0, 1);
  std::vector<float> v(kDim);
  for (auto& f : v) f = u(c);
  for (auto& f : v) f += g(r);
  return v;
}

double RecallAt10(const std::vector<Hit>& got, const std::vector<Hit>& want) {
  std::set<uint64_t> w;
  for (auto& h : want) w.insert(h.id);
  size_t n = 0;
  for (auto& h : got) n += w.count(h.id);
  return want.empty() ? 1.0 : double(n) / double(want.size());
}

double StoreRecall(const Store& st, uint32_t ef, uint64_t qseed = 777, int queries = 100) {
  double sum = 0;
  for (int i = 0; i < queries; ++i) {
    auto q = Clustered(qseed, static_cast<uint64_t>(i));
    std::vector<Hit> got, want;
    EXPECT_TRUE(st.Search(q, 10, {.ef = ef}, &got).ok());
    EXPECT_TRUE(st.Search(q, 10, {.ef = ef, .exact = true}, &want).ok());
    sum += RecallAt10(got, want);
  }
  return sum / queries;
}

TEST(HnswGraphTest, RepeatedLinksKeepFirstEncounterOrder) {
  // A reader can see duplicate links during a rewrite. The two fresh
  // neighbours tie, so with ef=1 only the first one should be admitted.
  VectorTable t(1, Metric::kL2, HnswParams{.m = 2, .ef_construction = 4});
  for (uint32_t i = 0; i < 3; ++i) {
    float value = i == 0 ? 9.f : 1.f;
    t.Upsert(i + 1, i, {&value, 1}, {}, false);
  }
  GraphImage img;
  img.m = 2;
  img.m0 = 4;
  img.max_level = 0;
  img.level.resize(3);
  img.upper_off.resize(4);
  img.l0 = {4, 0, 2, 2, 1};
  img.l0.resize(15);
  ASSERT_TRUE(t.LoadGraph(img));
  float q = 0.f;
  const auto hits = HnswTopK(t.Read(), {&q, 1}, 1, 1);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits.front().id, 2u);
  EXPECT_EQ(hits.front().distance, 1.f);
}

TEST(HnswGraphTest, LivePrefixStopsAtSnapshotAndResetsOnCompaction) {
  VectorTable t(1, Metric::kL2, HnswParams{.m = 4, .ef_construction = 8});
  float far = 3.f, near = 0.f;
  t.Upsert(1, 10, {&far, 1}, {});
  auto before = t.Read();
  t.Upsert(2, 20, {&near, 1}, {});
  ASSERT_TRUE(before.AllRowsLive());
  auto hits = HnswTopK(before, {&near, 1}, 2, 8);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits.front().id, 10u);
  t.Upsert(3, 20, {&far, 1}, {});
  EXPECT_FALSE(t.Read().AllRowsLive());
  // Force a map growth. The replacement version still shares dead slots.
  for (uint64_t i = 100; i < 620; ++i) t.Upsert(i, i, {&far, 1}, {});
  EXPECT_FALSE(t.Read().AllRowsLive());
  hits = HnswTopK(t.Read(), {&near, 1}, 1, 8);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits.front().distance, 9.f);
  t.Compact();
  EXPECT_TRUE(t.Read().AllRowsLive());
  ASSERT_TRUE(t.Remove(620, 10));
  EXPECT_FALSE(t.Read().AllRowsLive());
}

TEST(HnswGraphTest, LevelsFollowTheGeometricLaw) {
  // P(level >= 1) = exp(-1/mL) = 1/M with mL = 1/ln(M) (paper §4.1).
  VectorTable t(kDim, Metric::kL2, HnswParams{.m = 8, .ef_construction = 32});
  const int n = 20000;
  std::vector<float> v(kDim, 0.f);
  for (int i = 0; i < n; ++i) {
    v[0] = static_cast<float>(i);
    t.Upsert(static_cast<uint64_t>(i + 1), static_cast<uint64_t>(i), v, {});
  }
  const GraphImage img = VectorTable::GraphImageOf(t.Read());
  int above = 0;
  for (uint8_t l : img.level) above += l >= 1;
  const double frac = double(above) / n;
  EXPECT_NEAR(frac, 1.0 / 8, 0.01) << "fraction of nodes on layer >= 1";
  EXPECT_EQ(img.max_level, *std::max_element(img.level.begin(), img.level.end()));
}

TEST(HnswGraphTest, ListsRespectCapacityAndLevels) {
  VectorTable t(kDim, Metric::kL2, HnswParams{.m = 6, .ef_construction = 40});
  for (uint64_t i = 0; i < 3000; ++i) t.Upsert(i + 1, i, Clustered(1, i), {});
  const GraphImage img = VectorTable::GraphImageOf(t.Read());
  ASSERT_EQ(img.size(), 3000u);
  for (uint32_t v = 0; v < img.size(); ++v)
    for (int lc = 0; lc <= img.level[v]; ++lc) {
      const uint32_t* l = img.List(v, lc);
      ASSERT_LE(l[0], lc == 0 ? 12u : 6u);
      std::set<uint32_t> seen;
      for (uint32_t i = 1; i <= l[0]; ++i) {
        EXPECT_NE(l[i], v) << "self loop";
        EXPECT_GE(img.level[l[i]], lc) << "neighbour not on this layer";
        EXPECT_TRUE(seen.insert(l[i]).second) << "duplicate neighbour";
      }
    }
  VectorTable fresh(kDim, Metric::kL2, HnswParams{.m = 6, .ef_construction = 40});
  for (uint64_t i = 0; i < 3000; ++i) fresh.Upsert(i + 1, i, Clustered(1, i), {}, /*index=*/false);
  EXPECT_TRUE(fresh.LoadGraph(img));
}

// 3.4a regression: compaction's one-hop repair must not thin the graph. The
// first version re-ran SELECT over every list that lost a neighbour, which
// re-pruned the back-links a build keeps; on SIFT 200k with 10% deleted the
// mean layer-0 degree fell from 20.3 to 14.7 and recall@10 at ef 64 from
// 0.985 to 0.971 (a fresh build of the survivors: 0.983).
TEST(HnswGraphTest, CompactionKeepsDegreeAndListInvariants) {
  VectorTable t(kDim, Metric::kL2, HnswParams{.m = 8, .ef_construction = 64});
  const uint64_t n = 4000;
  for (uint64_t i = 0; i < n; ++i) t.Upsert(i + 1, i, Clustered(4, i), {});
  const double before = t.Read().graph()->MeanDegree(0);
  std::mt19937_64 rng(9);
  uint64_t lsn = n;
  for (uint64_t i = 0; i < n; ++i)
    if (rng() % 10 == 0) t.Remove(++lsn, i);
  t.Compact();
  const Snapshot snap = t.Read();
  const double after = snap.graph()->MeanDegree(0);
  EXPECT_GE(after, 0.95 * before) << "mean layer-0 degree " << before << " -> " << after;
  const GraphImage img = VectorTable::GraphImageOf(snap);
  ASSERT_EQ(img.size(), snap.size());
  for (uint32_t v = 0; v < img.size(); ++v)
    for (int lc = 0; lc <= img.level[v]; ++lc) {
      const uint32_t* l = img.List(v, lc);
      ASSERT_LE(l[0], lc == 0 ? 16u : 8u);
      std::set<uint32_t> seen;
      for (uint32_t i = 1; i <= l[0]; ++i) {
        ASSERT_LT(l[i], img.size());
        EXPECT_NE(l[i], v) << "self loop";
        EXPECT_GE(img.level[l[i]], lc) << "neighbour not on this layer";
        EXPECT_TRUE(seen.insert(l[i]).second) << "duplicate neighbour";
      }
    }
}

class HnswStoreTest : public ::testing::Test {
 protected:
  fs::path dir_;
  Options opts_;
  void SetUp() override {
    dir_ = fs::temp_directory_path() /
           ("lodestone-hnsw-" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
    fs::remove_all(dir_);
    opts_.dim = kDim;
    opts_.hnsw_m = 12;
    opts_.hnsw_ef_construction = 100;
    opts_.checkpoint_wal_bytes = 0;  // checkpoints only when a test asks
  }
  void TearDown() override { fs::remove_all(dir_); }
  std::unique_ptr<Store> Open() {
    std::unique_ptr<Store> st;
    Status s = Store::Open(dir_.string(), opts_, &st);
    EXPECT_TRUE(s.ok()) << s.ToString();
    return st;
  }
  void Fill(Store& st, uint64_t n) {
    for (uint64_t i = 0; i < n; ++i) ASSERT_TRUE(st.Insert(i, Clustered(5, i), {}).ok());
  }
  fs::path IndexFile() {
    for (auto& e : fs::directory_iterator(dir_ / "index"))
      if (e.path().extension() == ".hnsw") return e.path();
    return {};
  }
};

TEST_F(HnswStoreTest, RecallOnClusteredData) {
  auto st = Open();
  Fill(*st, 3000);
  EXPECT_GE(StoreRecall(*st, 64), 0.95);
}

TEST_F(HnswStoreTest, UpsertsWithSameBytesKeepLiveNodesReachable) {
  // Exact duplicates are where the paper's strict reading of Alg. 4 isolates
  // nodes (departure 1 in hnsw.h).
  auto st = Open();
  Fill(*st, 1500);
  for (int round = 0; round < 4; ++round)
    for (uint64_t i = 0; i < 1500; i += 2) ASSERT_TRUE(st->Insert(i, Clustered(5, i), {}).ok());
  EXPECT_GE(StoreRecall(*st, 64), 0.95);
}

TEST_F(HnswStoreTest, RecallHoldsUnderChurn) {
  // The phase-2 concurrency workload, single-threaded: a sliding window of
  // live ids (insert at the top, remove at the bottom) plus upserts of
  // identical bytes, with compaction off so dead nodes pile up in the graph.
  opts_.compact_dead_fraction = 0;  // keep every dead node in the graph
  auto st = Open();
  std::mt19937_64 rng(3);
  uint64_t lo = 0, hi = 0;
  for (; hi < 400; ++hi) ASSERT_TRUE(st->Insert(hi, Clustered(5, hi), {}).ok());
  for (int op = 0; op < 12000; ++op) {
    const uint64_t u = rng() % 10;
    if (u < 3 || hi - lo < 300) {
      ASSERT_TRUE(st->Insert(hi, Clustered(5, hi), {}).ok());
      ++hi;
    } else if (u < 6) {
      ASSERT_TRUE(st->Remove(lo++).ok());
    } else {
      const uint64_t id = lo + rng() % (hi - lo);
      ASSERT_TRUE(st->Insert(id, Clustered(5, id), {}).ok());
    }
  }
  const double r = StoreRecall(*st, 64);
  std::printf("[ churn ] live=%llu recall@10(ef=64)=%.3f\n", static_cast<unsigned long long>(st->Size()), r);
  EXPECT_GE(r, 0.99);  // the strict reading of Alg. 4 scores 0.960 here (ADR-016)
}

TEST_F(HnswStoreTest, CheckpointWritesAnIndexThatReopenLoads) {
  std::vector<std::vector<Hit>> before;
  {
    auto st = Open();
    Fill(*st, 2000);
    for (uint64_t i = 0; i < 2000; i += 5) ASSERT_TRUE(st->Remove(i).ok());
    ASSERT_TRUE(st->Checkpoint().ok());
    for (uint64_t i = 2000; i < 2100; ++i) ASSERT_TRUE(st->Insert(i, Clustered(5, i), {}).ok());  // WAL tail
    ASSERT_TRUE(st->Close().ok());
  }
  ASSERT_FALSE(IndexFile().empty());
  auto st = Open();
  const IndexStats is = st->OpenIndexStats();
  EXPECT_TRUE(is.loaded_from_file) << is.rejected;
  EXPECT_EQ(is.nodes_rebuilt, 0u);
  EXPECT_EQ(is.nodes_replayed, 100u);
  EXPECT_EQ(st->Size(), 2000u - 400u + 100u);
  EXPECT_GE(StoreRecall(*st, 64), 0.95);
}

TEST_F(HnswStoreTest, DamagedOrMissingIndexIsRebuiltNotFatal) {
  {
    auto st = Open();
    Fill(*st, 1000);
    ASSERT_TRUE(st->Checkpoint().ok());
    ASSERT_TRUE(st->Close().ok());
  }
  const fs::path f = IndexFile();
  ASSERT_FALSE(f.empty());
  {  // flip a byte in the middle
    std::fstream io(f, std::ios::in | std::ios::out | std::ios::binary);
    io.seekp(static_cast<std::streamoff>(fs::file_size(f) / 2));
    io.put('\x5a');
  }
  {
    auto st = Open();
    const IndexStats is = st->OpenIndexStats();
    EXPECT_FALSE(is.loaded_from_file);
    EXPECT_NE(is.rejected.find("checksum"), std::string::npos) << is.rejected;
    EXPECT_EQ(is.nodes_rebuilt, 1000u);
    EXPECT_GE(StoreRecall(*st, 64), 0.95);
    ASSERT_TRUE(st->Close().ok());
  }
  fs::remove(f);
  auto st = Open();
  EXPECT_FALSE(st->OpenIndexStats().loaded_from_file);
  EXPECT_TRUE(st->OpenIndexStats().rejected.empty());
  EXPECT_EQ(st->OpenIndexStats().nodes_rebuilt, 1000u);
}

TEST_F(HnswStoreTest, IndexBuiltWithOtherParametersIsRebuilt) {
  {
    auto st = Open();
    Fill(*st, 500);
    ASSERT_TRUE(st->Checkpoint().ok());
    ASSERT_TRUE(st->Close().ok());
  }
  opts_.hnsw_m = 8;
  auto st = Open();
  EXPECT_FALSE(st->OpenIndexStats().loaded_from_file);
  EXPECT_NE(st->OpenIndexStats().rejected.find("options differ"), std::string::npos);
  EXPECT_EQ(st->OpenIndexStats().nodes_rebuilt, 500u);
}

TEST_F(HnswStoreTest, CompactionKeepsRecall) {
  auto st = Open();
  Fill(*st, 3000);
  for (uint64_t i = 0; i < 3000; i += 2) ASSERT_TRUE(st->Remove(i).ok());
  const double before = StoreRecall(*st, 64);
  ASSERT_TRUE(st->Compact().ok());
  const double after = StoreRecall(*st, 64);
  EXPECT_GE(after, 0.95);
  EXPECT_GE(after, before - 0.02);
}

TEST_F(HnswStoreTest, GraphOffFallsBackToExact) {
  opts_.hnsw_m = 0;
  auto st = Open();
  Fill(*st, 300);
  EXPECT_EQ(StoreRecall(*st, 10), 1.0);
  EXPECT_FALSE(fs::exists(IndexFile()));
}

TEST(DistanceKernelTest, Avx2AgreesWithScalarWithinRounding) {
  const DistanceKernel was = ActiveDistanceKernel();
  if (!SetDistanceKernel(DistanceKernel::kAvx2)) GTEST_SKIP() << "no AVX2 on this CPU";
  for (uint32_t dim : {1u, 7u, 8u, 15u, 16u, 17u, 128u, 960u}) {
    auto a = testing::MakePayload(1, dim, dim).vec, b = testing::MakePayload(2, dim, dim).vec;
    SetDistanceKernel(DistanceKernel::kAvx2);
    const float l2v = Distance(Metric::kL2, a.data(), b.data(), dim), ipv = Distance(Metric::kInnerProduct, a.data(), b.data(), dim);
    SetDistanceKernel(DistanceKernel::kScalar);
    const float l2s = Distance(Metric::kL2, a.data(), b.data(), dim), ips = Distance(Metric::kInnerProduct, a.data(), b.data(), dim);
    EXPECT_NEAR(l2v, l2s, 1e-4f * std::max(1.f, std::abs(l2s))) << dim;
    EXPECT_NEAR(ipv, ips, 1e-4f * std::max(1.f, std::abs(ips))) << dim;
  }
  SetDistanceKernel(was);
}

}  // namespace
}  // namespace lodestone
