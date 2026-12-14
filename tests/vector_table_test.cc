// VectorTable snapshot semantics, single-threaded and deterministic: a
// Snapshot taken at LSN V keeps showing the table as of V while the writer
// upserts, removes, grows the id map and compacts. Under the asan preset this
// also checks that an old Snapshot's memory outlives compaction.
#include "vector_table.h"

#include <gtest/gtest.h>

#include <set>
#include <vector>

#include "payload.h"

namespace lodestone {
namespace {

constexpr uint32_t kDim = 4;

std::vector<float> Vec(uint64_t id, uint64_t gen = 0) { return testing::MakePayload(gen, id, kDim).vec; }

std::set<uint64_t> Ids(const Snapshot& s) {
  std::set<uint64_t> out;
  for (size_t i = 0; i < s.rows(); ++i) {
    if (s.live(i)) {
      EXPECT_TRUE(out.insert(s.id(i)).second) << "duplicate " << s.id(i);
    }
  }
  return out;
}

TEST(VectorTableTest, ChunkLocateCoversEverySlotOnce) {
  uint64_t expect_chunk = 0, expect_off = 0;
  for (uint64_t s = 0; s < (1024ull << 6); ++s) {
    size_t k, o;
    SlotStore::Locate(s, &k, &o);
    ASSERT_EQ(k, expect_chunk) << s;
    ASSERT_EQ(o, expect_off) << s;
    if (++expect_off == SlotStore::ChunkSlots(expect_chunk)) ++expect_chunk, expect_off = 0;
  }
}

TEST(VectorTableTest, SnapshotIsFrozenAtItsLsn) {
  VectorTable t(kDim);
  uint64_t lsn = 0;
  for (uint64_t id = 1; id <= 3; ++id) t.Upsert(++lsn, id, Vec(id), {});
  const Snapshot old = t.Read();
  ASSERT_EQ(old.lsn(), 3u);

  t.Upsert(++lsn, 2, Vec(2, /*gen=*/7), {});  // replace 2
  ASSERT_TRUE(t.Remove(++lsn, 1));            // delete 1
  t.Upsert(++lsn, 4, Vec(4), {});             // add 4

  EXPECT_EQ(Ids(old), (std::set<uint64_t>{1, 2, 3}));
  std::vector<float> v;
  ASSERT_TRUE(old.Get(2, &v, nullptr));
  EXPECT_EQ(v, Vec(2));  // the old bytes, through the prev chain
  EXPECT_TRUE(old.Get(1, nullptr, nullptr));
  EXPECT_FALSE(old.Get(4, nullptr, nullptr));

  const Snapshot now = t.Read();
  EXPECT_EQ(Ids(now), (std::set<uint64_t>{2, 3, 4}));
  ASSERT_TRUE(now.Get(2, &v, nullptr));
  EXPECT_EQ(v, Vec(2, 7));
  EXPECT_FALSE(now.Get(1, nullptr, nullptr));
  EXPECT_EQ(now.size(), 3u);
}

TEST(VectorTableTest, RemovedThenReinsertedIdWalksPastTheDeadSlot) {
  VectorTable t(kDim);
  t.Upsert(1, 9, Vec(9), {});
  ASSERT_TRUE(t.Remove(2, 9));
  const Snapshot gone = t.Read();
  t.Upsert(3, 9, Vec(9, 1), {});
  EXPECT_FALSE(gone.Get(9, nullptr, nullptr));
  std::vector<float> v;
  ASSERT_TRUE(t.Read().Get(9, &v, nullptr));
  EXPECT_EQ(v, Vec(9, 1));
}

TEST(VectorTableTest, OldSnapshotSurvivesMapGrowthAndCompaction) {
  VectorTable t(kDim);
  uint64_t lsn = 0;
  for (uint64_t id = 0; id < 100; ++id) t.Upsert(++lsn, id, Vec(id), {});
  const Snapshot old = t.Read();
  const uint64_t versions_before = t.versions();

  for (uint64_t id = 100; id < 5000; ++id) t.Upsert(++lsn, id, Vec(id), {});  // grows the map
  for (uint64_t id = 0; id < 4000; ++id) ASSERT_TRUE(t.Remove(++lsn, id));
  EXPECT_GT(t.versions(), versions_before);
  EXPECT_EQ(t.dead(), 4000u);
  t.Compact();
  EXPECT_EQ(t.dead(), 0u);
  EXPECT_EQ(t.rows(), 1000u);

  // The old snapshot still reads its own (now unpublished) chunks.
  std::set<uint64_t> want;
  for (uint64_t id = 0; id < 100; ++id) want.insert(id);
  EXPECT_EQ(Ids(old), want);
  std::vector<float> v;
  ASSERT_TRUE(old.Get(42, &v, nullptr));
  EXPECT_EQ(v, Vec(42));

  const Snapshot now = t.Read();
  EXPECT_EQ(now.lsn(), lsn);
  EXPECT_EQ(now.size(), 1000u);
  for (uint64_t id = 4000; id < 5000; ++id) {
    ASSERT_TRUE(now.Get(id, &v, nullptr)) << id;
    ASSERT_EQ(v, Vec(id));
  }
  EXPECT_FALSE(now.Get(1, nullptr, nullptr));
  // Writes continue on the compacted table.
  t.Upsert(++lsn, 4500, Vec(4500, 3), {});
  ASSERT_TRUE(t.Read().Get(4500, &v, nullptr));
  EXPECT_EQ(v, Vec(4500, 3));
}

}  // namespace
}  // namespace lodestone
