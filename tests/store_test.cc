// Store behaviour beyond the black-box recovery tests: upsert/remove
// semantics, checkpoint, segment roll, and recovery from the files a crashed
// checkpoint leaves behind.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "lodestone/exact_index.h"
#include "lodestone/store.h"
#include "payload.h"

namespace fs = std::filesystem;

namespace lodestone {
namespace {

constexpr uint32_t kDim = 8;
constexpr uint64_t kSeed = 0x5EED;

std::vector<std::string> Files(const fs::path& dir) {
  std::vector<std::string> out;
  if (!fs::exists(dir)) return out;
  for (const auto& e : fs::directory_iterator(dir)) out.push_back(e.path().filename().string());
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<char> ReadAll(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

class StoreTest : public ::testing::Test {
 protected:
  fs::path dir_;
  Options opts_;

  void SetUp() override {
    dir_ = fs::temp_directory_path() /
           ("lodestone-store-" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
    fs::remove_all(dir_);
    opts_.dim = kDim;
  }
  void TearDown() override { fs::remove_all(dir_); }

  std::unique_ptr<Store> Open() {
    std::unique_ptr<Store> st;
    Status s = Store::Open(dir_.string(), opts_, &st);
    EXPECT_TRUE(s.ok()) << s.ToString();
    return st;
  }

  static void Put(Store& st, uint64_t id, uint64_t seed = kSeed) {
    auto p = testing::MakePayload(seed, id, kDim);
    Status s = st.Insert(id, p.vec, p.meta);
    ASSERT_TRUE(s.ok()) << s.ToString();
  }

  // Exactly `ids` are live, each with the payload of its seed.
  static void Expect(const Store& st, const std::map<uint64_t, uint64_t>& ids) {
    EXPECT_EQ(st.Size(), ids.size());
    std::set<uint64_t> seen;
    ASSERT_TRUE(st.ForEachId([&](uint64_t id) { seen.insert(id); }).ok());
    std::set<uint64_t> want;
    for (auto& [id, seed] : ids) want.insert(id);
    EXPECT_EQ(seen, want);
    for (auto& [id, seed] : ids) {
      std::vector<float> v;
      std::vector<uint8_t> m;
      ASSERT_TRUE(st.Get(id, &v, &m).ok()) << id;
      auto p = testing::MakePayload(seed, id, kDim);
      EXPECT_EQ(v, p.vec) << id;
      EXPECT_EQ(m, p.meta) << id;
    }
  }
};

TEST_F(StoreTest, InsertOfLiveIdReplacesIt) {
  {
    auto st = Open();
    Put(*st, 7);
    Put(*st, 7, kSeed + 1);
    Expect(*st, {{7, kSeed + 1}});
  }
  Expect(*Open(), {{7, kSeed + 1}});
}

TEST_F(StoreTest, RemoveOfAbsentIdIsNotFoundAndWritesNothing) {
  auto st = Open();
  Put(*st, 1);
  const auto wal = dir_ / "wal" / "000001.log";
  const auto before = ReadAll(wal);
  EXPECT_EQ(st->Remove(2).code(), Status::Code::kNotFound);
  EXPECT_EQ(ReadAll(wal), before);
}

TEST_F(StoreTest, RemoveSurvivesReopen) {
  {
    auto st = Open();
    for (uint64_t id = 1; id <= 5; ++id) Put(*st, id);
    ASSERT_TRUE(st->Remove(3).ok());
    Put(*st, 3, kSeed + 9);  // re-insert after delete
    ASSERT_TRUE(st->Remove(5).ok());
  }
  Expect(*Open(), {{1, kSeed}, {2, kSeed}, {3, kSeed + 9}, {4, kSeed}});
}

TEST_F(StoreTest, CheckpointThenMoreWritesRecover) {
  std::map<uint64_t, uint64_t> want;
  {
    auto st = Open();
    for (uint64_t id = 1; id <= 50; ++id) Put(*st, id), want[id] = kSeed;
    for (uint64_t id = 1; id <= 10; ++id) {
      ASSERT_TRUE(st->Remove(id).ok());
      want.erase(id);
    }
    ASSERT_TRUE(st->Checkpoint().ok());
    EXPECT_EQ(Files(dir_ / "wal").size(), 1u) << "segments before the checkpoint should be gone";
    EXPECT_EQ(Files(dir_ / "snap").size(), 1u);
    for (uint64_t id = 51; id <= 55; ++id) Put(*st, id), want[id] = kSeed;
    ASSERT_TRUE(st->Remove(20).ok());  // lives in the snapshot
    want.erase(20);
    Put(*st, 30, kSeed + 3);  // upsert of a snapshot entry
    want[30] = kSeed + 3;
  }
  Expect(*Open(), want);
  {
    auto st = Open();
    ASSERT_TRUE(st->Checkpoint().ok());  // second checkpoint replaces the first snapshot
    EXPECT_EQ(Files(dir_ / "snap").size(), 1u);
  }
  Expect(*Open(), want);
}

TEST_F(StoreTest, CheckpointWithNothingNewIsANoOp) {
  auto st = Open();
  EXPECT_TRUE(st->Checkpoint().ok());
  EXPECT_TRUE(Files(dir_ / "snap").empty());
  Put(*st, 1);
  ASSERT_TRUE(st->Checkpoint().ok());
  auto snaps = Files(dir_ / "snap");
  ASSERT_TRUE(st->Checkpoint().ok());
  EXPECT_EQ(Files(dir_ / "snap"), snaps);
}

TEST_F(StoreTest, SegmentsRollAndReplayInOrder) {
  opts_.wal_segment_bytes = 512;
  std::map<uint64_t, uint64_t> want;
  {
    auto st = Open();
    for (uint64_t id = 1; id <= 100; ++id) Put(*st, id), want[id] = kSeed;
    for (uint64_t id = 1; id <= 100; id += 7) {
      ASSERT_TRUE(st->Remove(id).ok());
      want.erase(id);
    }
  }
  EXPECT_GT(Files(dir_ / "wal").size(), 5u);
  Expect(*Open(), want);
  {
    auto st = Open();
    ASSERT_TRUE(st->Checkpoint().ok());
    EXPECT_EQ(Files(dir_ / "wal").size(), 1u);
  }
  Expect(*Open(), want);
}

TEST_F(StoreTest, MissingMiddleSegmentIsCorruption) {
  opts_.wal_segment_bytes = 512;
  {
    auto st = Open();
    for (uint64_t id = 1; id <= 100; ++id) Put(*st, id);
  }
  fs::remove(dir_ / "wal" / "000002.log");
  std::unique_ptr<Store> st;
  EXPECT_EQ(Store::Open(dir_.string(), opts_, &st).code(), Status::Code::kCorruption);
}

// What a checkpoint that crashed at various steps leaves behind, all at once:
// an unrenamed temp file, an orphan snapshot the MANIFEST never named, and a
// WAL segment older than the MANIFEST's first live one.
TEST_F(StoreTest, LeftoversOfACrashedCheckpointAreRemoved) {
  std::map<uint64_t, uint64_t> want;
  {
    auto st = Open();
    for (uint64_t id = 1; id <= 20; ++id) Put(*st, id), want[id] = kSeed;
    ASSERT_TRUE(st->Checkpoint().ok());
    Put(*st, 21), want[21] = kSeed;
  }
  std::ofstream(dir_ / "MANIFEST.tmp") << "half-written";
  std::ofstream(dir_ / "snap" / "00000000000000009999.vec") << "orphan";
  std::ofstream(dir_ / "wal" / "000001.log") << "deleted-too-late garbage";
  Expect(*Open(), want);
  for (const auto& f : Files(dir_)) EXPECT_EQ(f.find(".tmp"), std::string::npos) << f;
  EXPECT_EQ(Files(dir_ / "snap").size(), 1u);
  EXPECT_EQ(Files(dir_ / "wal"), std::vector<std::string>{"000002.log"});
}

TEST_F(StoreTest, MissingManifestWithRecordsIsCorruption) {
  {
    auto st = Open();
    Put(*st, 1);
  }
  fs::remove(dir_ / "MANIFEST");
  std::unique_ptr<Store> st;
  EXPECT_EQ(Store::Open(dir_.string(), opts_, &st).code(), Status::Code::kCorruption);
}

// Creation writes the first segment, then the MANIFEST. A crash in between
// leaves a header-only segment, which is safe to start over from.
TEST_F(StoreTest, MissingManifestWithEmptyLogStartsFresh) {
  { Open(); }
  fs::remove(dir_ / "MANIFEST");
  auto st = Open();
  ASSERT_TRUE(st);
  Put(*st, 1);
  st.reset();
  Expect(*Open(), {{1, kSeed}});
}

TEST_F(StoreTest, DamagedManifestIsCorruption) {
  { Open(); }
  {
    std::fstream f(dir_ / "MANIFEST", std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(20);
    f.put('\x7f');
  }
  std::unique_ptr<Store> st;
  EXPECT_EQ(Store::Open(dir_.string(), opts_, &st).code(), Status::Code::kCorruption);
}

TEST_F(StoreTest, ReopenWithDifferentMetricIsRejected) {
  { Open(); }
  opts_.metric = Metric::kInnerProduct;
  std::unique_ptr<Store> st;
  EXPECT_EQ(Store::Open(dir_.string(), opts_, &st).code(), Status::Code::kInvalidArgument);
}

TEST_F(StoreTest, CloseReleasesTheLock) {
  auto a = Open();
  ASSERT_TRUE(a->Close().ok());
  auto b = Open();
  EXPECT_TRUE(b);
}

TEST_F(StoreTest, SearchMatchesBruteForceAndSkipsDeleted) {
  auto st = Open();
  for (uint64_t id = 1; id <= 200; ++id) Put(*st, id);
  for (uint64_t id = 1; id <= 200; id += 3) ASSERT_TRUE(st->Remove(id).ok());
  auto q = testing::MakePayload(kSeed + 100, 1, kDim).vec;

  std::vector<Hit> want;
  for (uint64_t id = 1; id <= 200; ++id) {
    if (id % 3 == 1) continue;
    auto v = testing::MakePayload(kSeed, id, kDim).vec;
    want.push_back({id, Distance(Metric::kL2, q.data(), v.data(), kDim)});
  }
  std::sort(want.begin(), want.end(), detail::Better);
  want.resize(10);

  std::vector<Hit> got;
  ASSERT_TRUE(st->Search(q, 10, {.ef = 64, .exact = true}, &got).ok());
  EXPECT_EQ(got, want);
  // 133 live vectors and ef = 64: HNSW should find the same ten here.
  ASSERT_TRUE(st->Search(q, 10, {}, &got).ok());
  EXPECT_EQ(got, want);

  std::vector<float> bad(kDim - 1);
  EXPECT_EQ(st->Search(bad, 10, {}, &got).code(), Status::Code::kInvalidArgument);
}

TEST_F(StoreTest, AutomaticCheckpointBoundsTheWal) {
  opts_.checkpoint_wal_bytes = 4096;  // a few dozen records at dim 8
  {
    auto st = Open();
    for (uint64_t id = 1; id <= 500; ++id) Put(*st, id);
    for (uint64_t id = 1; id <= 500; id += 3) ASSERT_TRUE(st->Remove(id).ok());
  }
  uint64_t wal_bytes = 0;
  for (const auto& e : fs::directory_iterator(dir_ / "wal")) wal_bytes += fs::file_size(e.path());
  EXPECT_LT(wal_bytes, 3 * 4096u) << "the WAL kept growing; automatic checkpoints did not run";
  EXPECT_FALSE(Files(dir_ / "snap").empty());

  auto st = Open();
  EXPECT_EQ(st->Size(), 500u - 167u);
  for (uint64_t id = 1; id <= 500; ++id) {
    std::vector<float> v;
    std::vector<uint8_t> m;
    Status s = st->Get(id, &v, &m);
    if ((id - 1) % 3 == 0) {
      EXPECT_EQ(s.code(), Status::Code::kNotFound) << id;
    } else {
      ASSERT_TRUE(s.ok()) << id;
      EXPECT_EQ(v, testing::MakePayload(kSeed, id, kDim).vec) << id;
    }
  }
}

TEST_F(StoreTest, ZeroThresholdNeverCheckpointsOnItsOwn) {
  opts_.checkpoint_wal_bytes = 0;
  auto st = Open();
  for (uint64_t id = 1; id <= 300; ++id) Put(*st, id);
  EXPECT_TRUE(Files(dir_ / "snap").empty());
}

}  // namespace
}  // namespace lodestone
