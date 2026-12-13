#include "lodestone/exact_index.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <vector>

#include "payload.h"

namespace lodestone {
namespace {

struct VecView {
  uint32_t dim;
  std::vector<uint64_t> ids;
  std::vector<float> data;
  std::vector<bool> alive;
  size_t rows() const { return ids.size(); }
  bool live(size_t s) const { return alive[s]; }
  uint64_t id(size_t s) const { return ids[s]; }
  const float* vec(size_t s) const { return data.data() + s * dim; }
};

VecView MakeView(size_t n, uint32_t dim, uint64_t seed, double dead_fraction = 0) {
  VecView v{dim, {}, {}, {}};
  std::mt19937_64 rng(seed);
  std::bernoulli_distribution dead(dead_fraction);
  for (size_t i = 0; i < n; ++i) {
    uint64_t id = 1000 + i * 3;
    auto p = testing::MakePayload(seed, id, dim, 0);
    v.ids.push_back(id);
    v.data.insert(v.data.end(), p.vec.begin(), p.vec.end());
    v.alive.push_back(!dead(rng));
  }
  return v;
}

std::vector<Hit> NaiveTopK(const VecView& v, std::span<const float> q, uint32_t k, Metric m) {
  std::vector<Hit> all;
  for (size_t s = 0; s < v.rows(); ++s)
    if (v.live(s)) all.push_back({v.id(s), Distance(m, q.data(), v.vec(s), v.dim)});
  std::sort(all.begin(), all.end(), detail::Better);
  if (all.size() > k) all.resize(k);
  return all;
}

class ExactTopKTest : public ::testing::TestWithParam<Metric> {};

TEST_P(ExactTopKTest, MatchesFullSort) {
  const Metric m = GetParam();
  for (uint32_t dim : {1u, 3u, 16u, 128u}) {
    VecView v = MakeView(500, dim, 7 + dim, 0.2);
    for (uint64_t qi = 0; qi < 20; ++qi) {
      auto q = testing::MakePayload(99, qi, dim, 0).vec;
      for (uint32_t k : {1u, 10u, 100u}) {
        ASSERT_EQ(ExactTopK(v, q, k, m), NaiveTopK(v, q, k, m)) << "dim=" << dim << " k=" << k;
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Metrics, ExactTopKTest, ::testing::Values(Metric::kL2, Metric::kInnerProduct));

TEST(ExactTopK, KLargerThanLiveCountReturnsAllLiveSorted) {
  VecView v = MakeView(10, 4, 1, 0.5);
  auto q = testing::MakePayload(5, 5, 4, 0).vec;
  auto hits = ExactTopK(v, q, 100, Metric::kL2);
  EXPECT_EQ(hits.size(), static_cast<size_t>(std::count(v.alive.begin(), v.alive.end(), true)));
  EXPECT_TRUE(std::is_sorted(hits.begin(), hits.end(), detail::Better));
}

TEST(ExactTopK, NeverReturnsDeadSlots) {
  VecView v = MakeView(200, 8, 3, 0.9);
  auto q = testing::MakePayload(5, 5, 8, 0).vec;
  for (const Hit& h : ExactTopK(v, q, 200, Metric::kL2)) {
    size_t s = (h.id - 1000) / 3;
    EXPECT_TRUE(v.alive[s]) << h.id;
  }
}

TEST(ExactTopK, EmptyAndZeroK) {
  VecView v = MakeView(0, 4, 1);
  std::vector<float> q(4, 0.f);
  EXPECT_TRUE(ExactTopK(v, q, 5, Metric::kL2).empty());
  VecView w = MakeView(5, 4, 1);
  EXPECT_TRUE(ExactTopK(w, q, 0, Metric::kL2).empty());
}

TEST(ExactTopK, ExactMatchIsNearestUnderL2) {
  VecView v = MakeView(300, 32, 11);
  std::vector<float> q(v.vec(123), v.vec(123) + 32);
  auto hits = ExactTopK(v, q, 1, Metric::kL2);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, v.id(123));
  EXPECT_EQ(hits[0].distance, 0.f);
}

TEST(ExactTopK, TiesBrokenBySmallerId) {
  VecView v{2, {9, 4, 7}, {1, 0, 1, 0, 1, 0}, {true, true, true}};
  std::vector<float> q{1, 0};
  auto hits = ExactTopK(v, q, 2, Metric::kL2);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, 4u);
  EXPECT_EQ(hits[1].id, 7u);
}

}  // namespace
}  // namespace lodestone
