// 1.4c: outside checks on the author's recovery code.
//
// These tests treat the store as a black box. They never parse the WAL; they
// only assume that one confirmed Insert changes exactly one file on disk (the
// active WAL segment). The bytes that one Insert changed are "the last record".
// We then tear that record at every byte offset, and flip every bit in it, and
// require recovery to land on exactly the state before the insert.
//
// Until Store::Open is implemented, every test here is skipped.
#include <gtest/gtest.h>

#include <filesystem>
#include <limits>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "lodestone/store.h"
#include "payload.h"

namespace fs = std::filesystem;

namespace lodestone {
namespace {

constexpr uint32_t kDim = 8;
constexpr uint64_t kSeed = 0x10De5701;

using Bytes = std::vector<char>;
using DirImage = std::map<std::string, Bytes>;  // relative path -> contents

Bytes ReadFile(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return Bytes(std::istreambuf_iterator<char>(in), {});
}

void WriteFile(const fs::path& p, const Bytes& b) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out.write(b.data(), static_cast<std::streamsize>(b.size()));
}

DirImage Snapshot(const fs::path& dir) {
  DirImage img;
  for (const auto& e : fs::recursive_directory_iterator(dir))
    if (e.is_regular_file()) img[fs::relative(e.path(), dir).string()] = ReadFile(e.path());
  return img;
}

void Materialise(const DirImage& img, const fs::path& dir) {
  fs::remove_all(dir);
  fs::create_directories(dir);
  for (const auto& [rel, bytes] : img) {
    fs::create_directories((dir / rel).parent_path());
    WriteFile(dir / rel, bytes);
  }
}

class RecoveryTest : public ::testing::Test {
 protected:
  fs::path root_;
  Options opts_;

  void SetUp() override {
    root_ = fs::temp_directory_path() /
            ("lodestone-recovery-" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "-" +
             ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(root_);
    fs::create_directories(root_);
    opts_.dim = kDim;
    std::unique_ptr<Store> probe;
    Status s = Store::Open((root_ / "probe").string(), opts_, &probe);
    if (s.code() == Status::Code::kNotImplemented) GTEST_SKIP() << "Store::Open not implemented yet";
    ASSERT_TRUE(s.ok()) << s.ToString();
    ASSERT_TRUE(probe->Close().ok());
  }

  void TearDown() override { fs::remove_all(root_); }

  static void InsertId(Store& st, uint64_t id) {
    auto p = testing::MakePayload(kSeed, id, kDim);
    Status s = st.Insert(id, p.vec, p.meta);
    ASSERT_TRUE(s.ok()) << "insert " << id << ": " << s.ToString();
  }

  // Exactly ids [1, n] are present, byte-identical, and nothing else.
  static void ExpectExactly(const Store& st, uint64_t n) {
    EXPECT_EQ(st.Size(), n);
    for (uint64_t id = 1; id <= n; ++id) {
      std::vector<float> v;
      std::vector<uint8_t> m;
      Status s = st.Get(id, &v, &m);
      ASSERT_TRUE(s.ok()) << "id " << id << " lost: " << s.ToString();
      auto p = testing::MakePayload(kSeed, id, kDim);
      ASSERT_EQ(v, p.vec) << "id " << id << " vector differs";
      ASSERT_EQ(m, p.meta) << "id " << id << " meta differs";
    }
    std::vector<uint64_t> seen;
    ASSERT_TRUE(st.ForEachId([&](uint64_t id) { seen.push_back(id); }).ok());
    for (uint64_t id : seen) EXPECT_TRUE(id >= 1 && id <= n) << "invented id " << id;
  }

  // Builds images of the data dir after n and after n+1 confirmed inserts,
  // copying the files while the store is still open (as a crash would leave them).
  void BuildImages(uint64_t n, DirImage* before, DirImage* after) {
    fs::path live = root_ / "live";
    std::unique_ptr<Store> st;
    ASSERT_TRUE(Store::Open(live.string(), opts_, &st).ok());
    for (uint64_t id = 1; id <= n; ++id) InsertId(*st, id);
    *before = Snapshot(live);
    InsertId(*st, n + 1);
    *after = Snapshot(live);
    // No Close(): the images are what a crash right after the ack would leave.
  }

  struct Region {
    std::string file;
    size_t lo, hi;  // bytes [lo, hi) of `file` changed
  };

  static Region ChangedRegion(const DirImage& a, const DirImage& b) {
    std::vector<Region> changed;
    for (const auto& [rel, nb] : b) {
      auto it = a.find(rel);
      const Bytes empty;
      const Bytes& ob = it == a.end() ? empty : it->second;
      if (ob == nb) continue;
      size_t lo = 0;
      while (lo < ob.size() && lo < nb.size() && ob[lo] == nb[lo]) ++lo;
      size_t hi = std::max(ob.size(), nb.size());
      while (hi > lo && hi <= ob.size() && hi <= nb.size() && ob[hi - 1] == nb[hi - 1]) --hi;
      changed.push_back({rel, lo, hi});
    }
    EXPECT_EQ(changed.size(), 1u) << "one Insert should change exactly one file (the WAL); "
                                     "if your design changes more, adjust this test";
    return changed.empty() ? Region{} : changed.front();
  }

  // `after`, with bytes from lo+cut onward of the changed file reverted to
  // what `before` had there (truncation if the file grew, the old bytes, e.g.
  // zeros, if it was preallocated).
  static DirImage Torn(const DirImage& before, const DirImage& after, const Region& r, size_t cut) {
    DirImage img = after;
    Bytes& f = img[r.file];
    auto it = before.find(r.file);
    const Bytes empty;
    const Bytes& old = it == before.end() ? empty : it->second;
    size_t keep = r.lo + cut;
    Bytes out(f.begin(), f.begin() + static_cast<std::ptrdiff_t>(std::min(keep, f.size())));
    if (old.size() > keep) out.insert(out.end(), old.begin() + static_cast<std::ptrdiff_t>(keep), old.end());
    f = std::move(out);
    return img;
  }

  void ExpectRecoversTo(const DirImage& img, uint64_t n, const std::string& what) {
    SCOPED_TRACE(what);
    fs::path dir = root_ / "case";
    Materialise(img, dir);
    {
      std::unique_ptr<Store> st;
      Status s = Store::Open(dir.string(), opts_, &st);
      ASSERT_TRUE(s.ok()) << s.ToString();
      ExpectExactly(*st, n);
      // The store must accept writes after recovery, and those must survive too.
      InsertId(*st, 1000);
    }
    std::unique_ptr<Store> st;
    Status s = Store::Open(dir.string(), opts_, &st);
    ASSERT_TRUE(s.ok()) << "second open: " << s.ToString();
    std::vector<float> v;
    std::vector<uint8_t> m;
    EXPECT_TRUE(st->Get(1000, &v, &m).ok()) << "write after recovery was lost";
    EXPECT_EQ(st->Size(), n + 1);
  }
};

TEST_F(RecoveryTest, CleanReopenKeepsEverything) {
  DirImage before, after;
  BuildImages(20, &before, &after);
  ExpectRecoversTo(after, 21, "untouched");
}

TEST_F(RecoveryTest, TornLastRecordAtEveryByteOffset) {
  DirImage before, after;
  BuildImages(20, &before, &after);
  Region r = ChangedRegion(before, after);
  ASSERT_GT(r.hi, r.lo);
  for (size_t cut = 0; cut < r.hi - r.lo; ++cut) {
    ExpectRecoversTo(Torn(before, after, r, cut), 20, "cut at byte " + std::to_string(cut));
    if (HasFatalFailure()) return;
  }
}

TEST_F(RecoveryTest, BitFlipInLastRecordDropsOnlyThatRecord) {
  DirImage before, after;
  BuildImages(20, &before, &after);
  Region r = ChangedRegion(before, after);
  for (size_t byte = r.lo; byte < r.hi; ++byte) {
    for (int bit = 0; bit < 8; ++bit) {
      DirImage img = after;
      img[r.file][byte] = static_cast<char>(img[r.file][byte] ^ (1 << bit));
      ExpectRecoversTo(img, 20, "flip byte " + std::to_string(byte - r.lo) + " bit " + std::to_string(bit));
      if (HasFatalFailure()) return;
    }
  }
}

// OD-10 (accepted 2026-12-13): a bad record followed by valid ones is not a
// torn tail. Dropping the rest would lose confirmed writes, so refuse to start.
TEST_F(RecoveryTest, MidLogCorruptionRefusesToStart) {
  fs::path live = root_ / "live";
  DirImage a, b;
  {
    std::unique_ptr<Store> st;
    ASSERT_TRUE(Store::Open(live.string(), opts_, &st).ok());
    for (uint64_t id = 1; id <= 20; ++id) InsertId(*st, id);
    a = Snapshot(live);
    InsertId(*st, 21);
    b = Snapshot(live);
    InsertId(*st, 22);  // a valid record after the one we corrupt
  }
  DirImage c = Snapshot(live);
  Region r = ChangedRegion(a, b);
  size_t mid = r.lo + (r.hi - r.lo) / 2;
  c[r.file][mid] = static_cast<char>(c[r.file][mid] ^ 0x10);
  fs::path dir = root_ / "case";
  Materialise(c, dir);
  std::unique_ptr<Store> st;
  Status s = Store::Open(dir.string(), opts_, &st);
  EXPECT_EQ(s.code(), Status::Code::kCorruption) << s.ToString();
}

TEST_F(RecoveryTest, ReopenWithDifferentDimIsRejected) {
  fs::path dir = root_ / "dim";
  {
    std::unique_ptr<Store> st;
    ASSERT_TRUE(Store::Open(dir.string(), opts_, &st).ok());
    InsertId(*st, 1);
    ASSERT_TRUE(st->Close().ok());
  }
  Options other = opts_;
  other.dim = kDim + 1;
  std::unique_ptr<Store> st;
  EXPECT_EQ(Store::Open(dir.string(), other, &st).code(), Status::Code::kInvalidArgument);
}

TEST_F(RecoveryTest, SecondOpenOfSameDirIsBusy) {
  fs::path dir = root_ / "lock";
  std::unique_ptr<Store> first, second;
  ASSERT_TRUE(Store::Open(dir.string(), opts_, &first).ok());
  EXPECT_EQ(Store::Open(dir.string(), opts_, &second).code(), Status::Code::kBusy);
}

TEST_F(RecoveryTest, RejectsNonFiniteVectors) {
  std::unique_ptr<Store> st;
  ASSERT_TRUE(Store::Open((root_ / "nan").string(), opts_, &st).ok());
  std::vector<float> v(kDim, 0.f);
  v[3] = std::numeric_limits<float>::quiet_NaN();
  EXPECT_EQ(st->Insert(1, v, {}).code(), Status::Code::kInvalidArgument);
  v[3] = std::numeric_limits<float>::infinity();
  EXPECT_EQ(st->Insert(1, v, {}).code(), Status::Code::kInvalidArgument);
  std::vector<float> short_v(kDim - 1, 0.f);
  EXPECT_EQ(st->Insert(1, short_v, {}).code(), Status::Code::kInvalidArgument);
  EXPECT_EQ(st->Size(), 0u);
}

}  // namespace
}  // namespace lodestone
