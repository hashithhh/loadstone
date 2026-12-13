#include "lodestone/crc32c.h"

#include <gtest/gtest.h>

#include <cstring>
#include <random>
#include <vector>

namespace lodestone::crc32c {
namespace {

// Test vectors from RFC 3720 (iSCSI), appendix B.4, plus the standard check value.
TEST(Crc32c, StandardVectors) {
  EXPECT_EQ(Value("123456789", 9), 0xE3069283u);

  uint8_t buf[32];
  std::memset(buf, 0, sizeof buf);
  EXPECT_EQ(Value(buf, sizeof buf), 0x8A9136AAu);
  std::memset(buf, 0xFF, sizeof buf);
  EXPECT_EQ(Value(buf, sizeof buf), 0x62A8AB43u);
  for (int i = 0; i < 32; ++i) buf[i] = static_cast<uint8_t>(i);
  EXPECT_EQ(Value(buf, sizeof buf), 0x46DD794Eu);
  for (int i = 0; i < 32; ++i) buf[i] = static_cast<uint8_t>(31 - i);
  EXPECT_EQ(Value(buf, sizeof buf), 0x113FDB5Cu);
}

TEST(Crc32c, EmptyIsZero) { EXPECT_EQ(Value("", 0), 0u); }

// Bitwise reference, to check the slicing-by-8 path on every length/alignment.
uint32_t Reference(const uint8_t* p, size_t n) {
  uint32_t c = ~0u;
  for (size_t i = 0; i < n; ++i) {
    c ^= p[i];
    for (int k = 0; k < 8; ++k) c = (c >> 1) ^ ((c & 1u) ? 0x82F63B78u : 0u);
  }
  return ~c;
}

TEST(Crc32c, MatchesBitwiseReferenceAndExtends) {
  std::mt19937_64 rng(42);
  std::vector<uint8_t> data(1000);
  for (auto& b : data) b = static_cast<uint8_t>(rng());
  for (size_t off = 0; off < 8; ++off) {
    for (size_t n = 0; n + off <= 300; n += 7) {
      const uint8_t* p = data.data() + off;
      ASSERT_EQ(Value(p, n), Reference(p, n)) << "off=" << off << " n=" << n;
      size_t cut = n / 3;
      ASSERT_EQ(Extend(Value(p, cut), p + cut, n - cut), Value(p, n));
    }
  }
}

TEST(Crc32c, DetectsEverySingleBitFlip) {
  std::vector<uint8_t> data(64);
  for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 7);
  const uint32_t good = Value(data.data(), data.size());
  for (size_t i = 0; i < data.size() * 8; ++i) {
    data[i / 8] ^= static_cast<uint8_t>(1u << (i % 8));
    ASSERT_NE(Value(data.data(), data.size()), good) << "bit " << i;
    data[i / 8] ^= static_cast<uint8_t>(1u << (i % 8));
  }
}

}  // namespace
}  // namespace lodestone::crc32c
