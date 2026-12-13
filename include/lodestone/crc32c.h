// CRC32C (Castagnoli, reflected polynomial 0x82F63B78), as used by iSCSI,
// ext4 and LevelDB. Implemented in-repo to honour ADR-001.
#pragma once

#include <cstddef>
#include <cstdint>

namespace lodestone::crc32c {

// Continues a CRC over more bytes. Start with crc = 0:
//   Extend(Extend(0, a, n), b, m) == Value(a ++ b)
uint32_t Extend(uint32_t crc, const void* data, size_t n);

inline uint32_t Value(const void* data, size_t n) { return Extend(0, data, n); }

}  // namespace lodestone::crc32c
