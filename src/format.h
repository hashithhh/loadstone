// On-disk formats: the common file header, WAL segment header, WAL record,
// MANIFEST and snapshot. All integers little-endian. Each layout is spelled
// out next to its encoder below.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "graph_image.h"
#include "lodestone/store.h"

namespace lodestone::format {

static_assert(std::endian::native == std::endian::little,
              "the on-disk format is little-endian and written with memcpy; add byte swaps for big-endian hosts");

inline constexpr uint8_t kFormatVersion = 1;

enum class FileKind : uint8_t { kWalSegment = 1, kManifest = 2, kSnapshot = 3, kHnswIndex = 4 };

// ---- byte helpers ------------------------------------------------------------
inline void PutU8(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }
inline void PutBytes(std::vector<uint8_t>& b, const void* p, size_t n) {
  const auto* c = static_cast<const uint8_t*>(p);
  b.insert(b.end(), c, c + n);
}
inline void PutU32(std::vector<uint8_t>& b, uint32_t v) { PutBytes(b, &v, sizeof v); }
inline void PutU64(std::vector<uint8_t>& b, uint64_t v) { PutBytes(b, &v, sizeof v); }
inline uint32_t LoadU32(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, sizeof v);
  return v;
}
inline uint64_t LoadU64(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, sizeof v);
  return v;
}

// Bounds-checked cursor. After the first overrun ok() stays false and every
// read returns 0 / nullptr, so callers check once at the end.
class Reader {
 public:
  explicit Reader(std::span<const uint8_t> b) : b_(b) {}
  bool ok() const { return ok_; }
  size_t remaining() const { return b_.size() - pos_; }
  const uint8_t* Bytes(size_t n) {
    if (!ok_ || n > remaining()) {
      ok_ = false;
      return nullptr;
    }
    const uint8_t* p = b_.data() + pos_;
    pos_ += n;
    return p;
  }
  uint8_t U8() {
    const uint8_t* p = Bytes(1);
    return p ? *p : 0;
  }
  uint32_t U32() {
    const uint8_t* p = Bytes(4);
    return p ? LoadU32(p) : 0;
  }
  uint64_t U64() {
    const uint8_t* p = Bytes(8);
    return p ? LoadU64(p) : 0;
  }

 private:
  std::span<const uint8_t> b_;
  size_t pos_ = 0;
  bool ok_ = true;
};

// ---- common file header (16 bytes) -------------------------------------------
//   [0,4)   magic "LDST"
//   [4]     FileKind
//   [5]     format version
//   [6]     metric
//   [7]     reserved (0)
//   [8,12)  dim
//   [12,16) reserved (0)
inline constexpr size_t kFileHeaderSize = 16;

struct FileHeader {
  FileKind kind;
  uint32_t dim;
  Metric metric;
};

void PutFileHeader(std::vector<uint8_t>& b, const FileHeader& h);
// Checks magic, kind and version. dim and metric are returned for the caller
// to compare, because whether a mismatch is the caller's mistake
// (InvalidArgument) or damage (Corruption) depends on which file it is.
Status ParseFileHeader(std::span<const uint8_t> b, FileKind want, const std::string& what, FileHeader* h);

// ---- WAL segment header (32 bytes) -------------------------------------------
//   [0,16)  file header
//   [16,24) base_lsn: the LSN the first record in this segment must carry
//   [24,28) crc32c over [0,24)
//   [28,32) reserved (0)
inline constexpr size_t kSegmentHeaderSize = 32;

void EncodeSegmentHeader(uint32_t dim, Metric metric, uint64_t base_lsn, std::vector<uint8_t>& out);
Status ParseSegmentHeader(std::span<const uint8_t> file, const std::string& what, FileHeader* h, uint64_t* base_lsn);

// ---- WAL record --------------------------------------------------------------
//   u32 len        bytes after this field
//   u32 crc32c     over every byte after this field (lsn .. end)
//   u64 lsn        strictly increasing, never reused
//   u8  type       1 = INSERT, 2 = DELETE
//   u64 id
//   --- INSERT only ---
//   f32[dim] vector
//   u32 meta_len
//   u8[meta_len] meta
enum class RecordType : uint8_t { kInsert = 1, kDelete = 2 };

inline constexpr size_t kRecordLenField = 4;
inline constexpr size_t kRecordMinLen = 4 + 8 + 1 + 8;  // crc + lsn + type + id: a DELETE
inline constexpr size_t kRecordMinSize = kRecordLenField + kRecordMinLen;
inline constexpr size_t kMaxMetaBytes = 16u << 20;

void EncodeInsert(uint64_t lsn, uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta,
                  std::vector<uint8_t>& out);
void EncodeDelete(uint64_t lsn, uint64_t id, std::vector<uint8_t>& out);

struct Record {
  uint64_t lsn = 0;
  RecordType type = RecordType::kInsert;
  uint64_t id = 0;
  std::vector<float> vec;
  std::vector<uint8_t> meta;
};

enum class Decoded : uint8_t {
  kOk,
  kBad,        // too short, length out of range, or checksum mismatch: what a torn write looks like
  kMalformed,  // checksum matches but the contents are inconsistent: never a torn write
};

// Decodes the record starting at buf[off]. On kOk, *size is its total size.
Decoded DecodeRecord(std::span<const uint8_t> buf, size_t off, uint32_t dim, Record* rec, size_t* size);

// True if buf[off] starts a record with a sane length, an LSN in
// [min_lsn, max_lsn] and a matching checksum. Used to tell a torn tail from
// a bad record with valid records after it (ADR-008).
bool LooksLikeRecord(std::span<const uint8_t> buf, size_t off, uint64_t min_lsn, uint64_t max_lsn);

// ---- MANIFEST (40 bytes) -----------------------------------------------------
//   [0,16)  file header (dim, metric of the store)
//   [16,24) snapshot_lsn: 0 = no snapshot, else snap/<snapshot_lsn>.vec
//   [24,32) first_live_segment: the oldest WAL segment recovery replays
//   [32]    index_present (0 in phase 1)
//   [33,36) reserved (0)
//   [36,40) crc32c over [0,36)
inline constexpr size_t kManifestSize = 40;

struct Manifest {
  uint32_t dim = 0;
  Metric metric = Metric::kL2;
  uint64_t snapshot_lsn = 0;
  uint64_t first_live_segment = 1;
};

std::vector<uint8_t> EncodeManifest(const Manifest& m);
Status DecodeManifest(std::span<const uint8_t> b, const std::string& what, Manifest* m);

// ---- snapshot ----------------------------------------------------------------
//   file header
//   u64 lsn        every record <= lsn is reflected, none after
//   u64 count
//   count x { u64 id, f32[dim] vector, u32 meta_len, u8[meta_len] meta }
//   u32 crc32c     over everything before it
void BeginSnapshot(uint32_t dim, Metric metric, uint64_t lsn, uint64_t count, std::vector<uint8_t>& out);
void PutSnapshotEntry(uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta, std::vector<uint8_t>& out);
void EndSnapshot(std::vector<uint8_t>& out);

using SnapshotEntryFn = std::function<Status(uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta)>;
Status DecodeSnapshot(std::span<const uint8_t> file, const std::string& what, uint32_t dim, Metric metric,
                      uint64_t lsn, const SnapshotEntryFn& fn);


// ---- HNSW index file: index/<lsn>.hnsw (phase 3.3) ----------------------------
// Derived data: always rebuildable from the snapshot. Written like a snapshot
// (temp, fsync, rename, fsync dir) before the MANIFEST that names that
// snapshot; recovery uses it only if its LSN and node count match the snapshot
// and its parameters match the options, else rebuilds (ADR-017).
//   [0,16)  file header (kind 4)
//   u64 lsn           the snapshot LSN this graph is over
//   u64 nodes         = live entries in that snapshot; node i = snapshot entry i
//   u32 m, u32 m0, u32 ef_construction
//   u32 entry, i32 max_level (-1 = empty)
//   u8[nodes]         level of each node
//   u32[nodes * (1 + m0)]  layer-0 lists: count, then m0 slots
//   u64 upper_words, u32[upper_words]  layers 1..level per node, [count, m slots] each
//   u32 crc32c over every byte before it
std::vector<uint8_t> EncodeIndex(uint32_t dim, Metric metric, uint64_t lsn, const GraphImage& g);
Status DecodeIndex(std::span<const uint8_t> file, const std::string& what, uint32_t dim, Metric metric,
                   uint64_t* lsn, GraphImage* g);

}  // namespace lodestone::format
