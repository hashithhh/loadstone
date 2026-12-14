// Index file format (phase 3.3): round trip, every truncation and every
// single-byte flip is refused as Corruption, and LoadGraph refuses an image
// whose neighbour ids are out of range.
#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <vector>

#include "format.h"
#include "payload.h"
#include "vector_table.h"

namespace lodestone {
namespace {

constexpr uint32_t kDim = 16;
constexpr HnswParams kParams{.m = 6, .ef_construction = 40};

void Fill(VectorTable& t, bool index) {
  for (uint64_t id = 0; id < 200; ++id) {
    const uint64_t lsn = (1ULL << 32) + id + 1;
    t.Upsert(lsn, id, testing::MakePayload(7, id, kDim, 0).vec, {}, index);
  }
}

class IndexFileTest : public ::testing::Test {
 protected:
  void SetUp() override {
    VectorTable t(kDim, Metric::kL2, kParams);
    Fill(t, /*index=*/true);
    const auto snap = t.Read();
    lsn_ = snap.lsn();
    original_ = VectorTable::GraphImageOf(snap);
    file_ = format::EncodeIndex(kDim, Metric::kL2, lsn_, original_);
  }

  Status Decode(std::span<const uint8_t> file, uint32_t dim = kDim, Metric metric = Metric::kL2) {
    return format::DecodeIndex(file, "index.hnsw", dim, metric, &decoded_lsn_, &img_);
  }

  uint64_t lsn_ = 0, decoded_lsn_ = 0;
  GraphImage original_, img_;
  std::vector<uint8_t> file_;
};

TEST_F(IndexFileTest, RoundTrip) {
  const Status s = Decode(file_);
  ASSERT_TRUE(s.ok()) << s.ToString();
  EXPECT_EQ(decoded_lsn_, lsn_);
  EXPECT_EQ(img_.m, original_.m);
  EXPECT_EQ(img_.m0, original_.m0);
  EXPECT_EQ(img_.ef_construction, original_.ef_construction);
  EXPECT_EQ(img_.entry, original_.entry);
  EXPECT_EQ(img_.max_level, original_.max_level);
  EXPECT_EQ(img_.level, original_.level);
  EXPECT_EQ(img_.l0, original_.l0);
  EXPECT_EQ(img_.upper_off, original_.upper_off);
  EXPECT_EQ(img_.upper, original_.upper);
}

TEST_F(IndexFileTest, RejectsEveryTruncation) {
  for (size_t n = 0; n < file_.size(); ++n) {
    // Give ASan an allocation boundary at the end of each prefix.
    const std::vector<uint8_t> prefix(file_.begin(), file_.begin() + n);
    const Status s = Decode(prefix);
    ASSERT_FALSE(s.ok()) << "prefix length " << n;
    ASSERT_EQ(s.code(), Status::Code::kCorruption) << "prefix length " << n << ": " << s.ToString();
  }
}

TEST_F(IndexFileTest, RejectsEverySingleByteCorruption) {
  for (size_t i = 0; i < file_.size(); ++i) {
    file_[i] ^= 0x41;
    const Status s = Decode(file_);
    file_[i] ^= 0x41;
    ASSERT_EQ(s.code(), Status::Code::kCorruption) << "offset " << i << ": " << s.ToString();
  }
}

TEST_F(IndexFileTest, RejectsWrongDimensionOrMetric) {
  EXPECT_EQ(Decode(file_, kDim + 1).code(), Status::Code::kCorruption);
  EXPECT_EQ(Decode(file_, kDim, Metric::kInnerProduct).code(), Status::Code::kCorruption);
}

TEST_F(IndexFileTest, LoadGraphRejectsOutOfRangeNeighbour) {
  const Status s = Decode(file_);
  ASSERT_TRUE(s.ok()) << s.ToString();
  ASSERT_GT(img_.l0.size(), 1u);
  ASSERT_GT(img_.L0(0)[0], 0u);
  uint32_t& neighbour = img_.L0(0)[1];
  const uint32_t saved = neighbour;
  neighbour = static_cast<uint32_t>(img_.size() + 5);

  VectorTable fresh(kDim, Metric::kL2, kParams);
  Fill(fresh, /*index=*/false);
  EXPECT_FALSE(fresh.LoadGraph(img_));
  neighbour = saved;
  EXPECT_TRUE(fresh.LoadGraph(img_));
}

}  // namespace
}  // namespace lodestone
