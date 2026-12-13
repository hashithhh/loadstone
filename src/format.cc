#include "format.h"

#include "lodestone/crc32c.h"

namespace lodestone::format {
namespace {

constexpr char kMagic[4] = {'L', 'D', 'S', 'T'};

std::string Num(uint64_t v) { return std::to_string(v); }

// Fills in the crc field of a record whose bytes are complete.
void SealRecord(std::vector<uint8_t>& out) {
  const uint32_t crc = crc32c::Value(out.data() + 8, out.size() - 8);
  std::memcpy(out.data() + 4, &crc, sizeof crc);
}

void BeginRecord(uint64_t lsn, RecordType type, uint64_t id, size_t len, std::vector<uint8_t>& out) {
  out.clear();
  out.reserve(kRecordLenField + len);
  PutU32(out, static_cast<uint32_t>(len));
  PutU32(out, 0);  // crc, filled in by SealRecord
  PutU64(out, lsn);
  PutU8(out, static_cast<uint8_t>(type));
  PutU64(out, id);
}

}  // namespace

// ---- file header -------------------------------------------------------------

void PutFileHeader(std::vector<uint8_t>& b, const FileHeader& h) {
  PutBytes(b, kMagic, sizeof kMagic);
  PutU8(b, static_cast<uint8_t>(h.kind));
  PutU8(b, kFormatVersion);
  PutU8(b, static_cast<uint8_t>(h.metric));
  PutU8(b, 0);
  PutU32(b, h.dim);
  PutU32(b, 0);
}

Status ParseFileHeader(std::span<const uint8_t> b, FileKind want, const std::string& what, FileHeader* h) {
  if (b.size() < kFileHeaderSize) return Status::Corruption(what + ": shorter than a file header");
  if (std::memcmp(b.data(), kMagic, sizeof kMagic) != 0) return Status::Corruption(what + ": bad magic");
  if (b[4] != static_cast<uint8_t>(want)) return Status::Corruption(what + ": wrong file kind " + Num(b[4]));
  if (b[5] != kFormatVersion)
    return Status::Corruption(what + ": format version " + Num(b[5]) + ", this build reads " + Num(kFormatVersion));
  h->kind = want;
  h->metric = static_cast<Metric>(b[6]);
  h->dim = LoadU32(b.data() + 8);
  return Status::Ok();
}

// ---- WAL segment header ------------------------------------------------------

void EncodeSegmentHeader(uint32_t dim, Metric metric, uint64_t base_lsn, std::vector<uint8_t>& out) {
  out.clear();
  PutFileHeader(out, {FileKind::kWalSegment, dim, metric});
  PutU64(out, base_lsn);
  PutU32(out, crc32c::Value(out.data(), out.size()));
  PutU32(out, 0);
}

Status ParseSegmentHeader(std::span<const uint8_t> file, const std::string& what, FileHeader* h, uint64_t* base_lsn) {
  if (file.size() < kSegmentHeaderSize) return Status::Corruption(what + ": shorter than a segment header");
  if (crc32c::Value(file.data(), 24) != LoadU32(file.data() + 24))
    return Status::Corruption(what + ": segment header checksum mismatch");
  Status s = ParseFileHeader(file, FileKind::kWalSegment, what, h);
  if (!s.ok()) return s;
  *base_lsn = LoadU64(file.data() + 16);
  return Status::Ok();
}

// ---- WAL record --------------------------------------------------------------

void EncodeInsert(uint64_t lsn, uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta,
                  std::vector<uint8_t>& out) {
  const size_t len = kRecordMinLen + vec.size_bytes() + 4 + meta.size();
  BeginRecord(lsn, RecordType::kInsert, id, len, out);
  PutBytes(out, vec.data(), vec.size_bytes());
  PutU32(out, static_cast<uint32_t>(meta.size()));
  PutBytes(out, meta.data(), meta.size());
  SealRecord(out);
}

void EncodeDelete(uint64_t lsn, uint64_t id, std::vector<uint8_t>& out) {
  BeginRecord(lsn, RecordType::kDelete, id, kRecordMinLen, out);
  SealRecord(out);
}

Decoded DecodeRecord(std::span<const uint8_t> buf, size_t off, uint32_t dim, Record* rec, size_t* size) {
  if (off > buf.size() || buf.size() - off < kRecordMinSize) return Decoded::kBad;
  const uint8_t* p = buf.data() + off;
  const uint32_t len = LoadU32(p);
  if (len < kRecordMinLen || len > buf.size() - off - kRecordLenField) return Decoded::kBad;
  if (crc32c::Value(p + 8, len - 4) != LoadU32(p + 4)) return Decoded::kBad;

  // The checksum holds, so from here on an inconsistency is a bug or
  // deliberate damage, never a torn write.
  Reader r({p + 8, len - 4});
  rec->lsn = r.U64();
  const uint8_t type = r.U8();
  rec->id = r.U64();
  if (type == static_cast<uint8_t>(RecordType::kDelete)) {
    rec->type = RecordType::kDelete;
    rec->vec.clear();
    rec->meta.clear();
  } else if (type == static_cast<uint8_t>(RecordType::kInsert)) {
    rec->type = RecordType::kInsert;
    const uint8_t* v = r.Bytes(size_t{dim} * sizeof(float));
    const uint32_t meta_len = r.U32();
    const uint8_t* m = r.Bytes(meta_len);
    if (!r.ok()) return Decoded::kMalformed;
    rec->vec.resize(dim);
    std::memcpy(rec->vec.data(), v, size_t{dim} * sizeof(float));
    rec->meta.assign(m, m + meta_len);
  } else {
    return Decoded::kMalformed;
  }
  if (!r.ok() || r.remaining() != 0) return Decoded::kMalformed;
  *size = kRecordLenField + len;
  return Decoded::kOk;
}

bool LooksLikeRecord(std::span<const uint8_t> buf, size_t off, uint64_t min_lsn, uint64_t max_lsn) {
  if (off > buf.size() || buf.size() - off < kRecordMinSize) return false;
  const uint8_t* p = buf.data() + off;
  const uint32_t len = LoadU32(p);
  if (len < kRecordMinLen || len > buf.size() - off - kRecordLenField) return false;
  const uint64_t lsn = LoadU64(p + 8);
  if (lsn < min_lsn || lsn > max_lsn) return false;
  return crc32c::Value(p + 8, len - 4) == LoadU32(p + 4);
}

// ---- MANIFEST ----------------------------------------------------------------

std::vector<uint8_t> EncodeManifest(const Manifest& m) {
  std::vector<uint8_t> b;
  b.reserve(kManifestSize);
  PutFileHeader(b, {FileKind::kManifest, m.dim, m.metric});
  PutU64(b, m.snapshot_lsn);
  PutU64(b, m.first_live_segment);
  PutU8(b, 0);  // index_present
  PutU8(b, 0);
  PutU8(b, 0);
  PutU8(b, 0);
  PutU32(b, crc32c::Value(b.data(), b.size()));
  return b;
}

Status DecodeManifest(std::span<const uint8_t> b, const std::string& what, Manifest* m) {
  if (b.size() != kManifestSize)
    return Status::Corruption(what + ": " + Num(b.size()) + " bytes, expected " + Num(kManifestSize));
  if (crc32c::Value(b.data(), kManifestSize - 4) != LoadU32(b.data() + kManifestSize - 4))
    return Status::Corruption(what + ": checksum mismatch");
  FileHeader h;
  Status s = ParseFileHeader(b, FileKind::kManifest, what, &h);
  if (!s.ok()) return s;
  m->dim = h.dim;
  m->metric = h.metric;
  m->snapshot_lsn = LoadU64(b.data() + 16);
  m->first_live_segment = LoadU64(b.data() + 24);
  if (b[32] != 0) return Status::Corruption(what + ": names an index file, which this build does not write");
  if (m->first_live_segment == 0) return Status::Corruption(what + ": first live segment is 0");
  return Status::Ok();
}

// ---- snapshot ----------------------------------------------------------------

void BeginSnapshot(uint32_t dim, Metric metric, uint64_t lsn, uint64_t count, std::vector<uint8_t>& out) {
  out.clear();
  PutFileHeader(out, {FileKind::kSnapshot, dim, metric});
  PutU64(out, lsn);
  PutU64(out, count);
}

void PutSnapshotEntry(uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta,
                      std::vector<uint8_t>& out) {
  PutU64(out, id);
  PutBytes(out, vec.data(), vec.size_bytes());
  PutU32(out, static_cast<uint32_t>(meta.size()));
  PutBytes(out, meta.data(), meta.size());
}

void EndSnapshot(std::vector<uint8_t>& out) { PutU32(out, crc32c::Value(out.data(), out.size())); }

Status DecodeSnapshot(std::span<const uint8_t> file, const std::string& what, uint32_t dim, Metric metric,
                      uint64_t lsn, const SnapshotEntryFn& fn) {
  if (file.size() < kFileHeaderSize + 16 + 4) return Status::Corruption(what + ": truncated");
  const size_t body = file.size() - 4;
  if (crc32c::Value(file.data(), body) != LoadU32(file.data() + body))
    return Status::Corruption(what + ": checksum mismatch");
  FileHeader h;
  Status s = ParseFileHeader(file, FileKind::kSnapshot, what, &h);
  if (!s.ok()) return s;
  if (h.dim != dim || h.metric != metric)
    return Status::Corruption(what + ": dim/metric differ from the MANIFEST");

  Reader r(file.subspan(kFileHeaderSize, body - kFileHeaderSize));
  const uint64_t file_lsn = r.U64();
  const uint64_t count = r.U64();
  if (file_lsn != lsn) return Status::Corruption(what + ": holds LSN " + Num(file_lsn) + ", MANIFEST says " + Num(lsn));
  std::vector<float> vec(dim);
  for (uint64_t i = 0; i < count; ++i) {
    const uint64_t id = r.U64();
    const uint8_t* v = r.Bytes(size_t{dim} * sizeof(float));
    const uint32_t meta_len = r.U32();
    const uint8_t* m = r.Bytes(meta_len);
    if (!r.ok()) return Status::Corruption(what + ": entry " + Num(i) + " runs past the end");
    std::memcpy(vec.data(), v, size_t{dim} * sizeof(float));
    s = fn(id, vec, {m, meta_len});
    if (!s.ok()) return s;
  }
  if (r.remaining() != 0) return Status::Corruption(what + ": trailing bytes after the last entry");
  return Status::Ok();
}


// ---- HNSW index file ---------------------------------------------------------

std::vector<uint8_t> EncodeIndex(uint32_t dim, Metric metric, uint64_t lsn, const GraphImage& g) {
  std::vector<uint8_t> b;
  b.reserve(kFileHeaderSize + 48 + g.size() + (g.l0.size() + g.upper.size()) * 4 + 4);
  PutFileHeader(b, {FileKind::kHnswIndex, dim, metric});
  PutU64(b, lsn);
  PutU64(b, g.size());
  PutU32(b, g.m);
  PutU32(b, g.m0);
  PutU32(b, g.ef_construction);
  PutU32(b, g.entry);
  PutU32(b, static_cast<uint32_t>(g.max_level));
  PutBytes(b, g.level.data(), g.level.size());
  PutBytes(b, g.l0.data(), g.l0.size() * sizeof(uint32_t));
  PutU64(b, g.upper.size());
  PutBytes(b, g.upper.data(), g.upper.size() * sizeof(uint32_t));
  PutU32(b, crc32c::Value(b.data(), b.size()));
  return b;
}

Status DecodeIndex(std::span<const uint8_t> file, const std::string& what, uint32_t dim, Metric metric,
                   uint64_t* lsn, GraphImage* g) {
  if (file.size() < kFileHeaderSize + 36 + 8 + 4) return Status::Corruption(what + ": truncated");
  const size_t body = file.size() - 4;
  if (crc32c::Value(file.data(), body) != LoadU32(file.data() + body))
    return Status::Corruption(what + ": checksum mismatch");
  FileHeader h;
  Status s = ParseFileHeader(file, FileKind::kHnswIndex, what, &h);
  if (!s.ok()) return s;
  if (h.dim != dim || h.metric != metric) return Status::Corruption(what + ": dim/metric differ from the store");
  Reader r(file.subspan(kFileHeaderSize, body - kFileHeaderSize));
  *lsn = r.U64();
  const uint64_t n = r.U64();
  g->m = r.U32();
  g->m0 = r.U32();
  g->ef_construction = r.U32();
  g->entry = r.U32();
  g->max_level = static_cast<int32_t>(r.U32());
  if (!r.ok() || g->m == 0 || g->m0 == 0 || n >= UINT32_MAX || n > r.remaining())
    return Status::Corruption(what + ": bad header");
  const uint8_t* lv = r.Bytes(n);
  const size_t l0_words = n * (1 + size_t{g->m0});
  if (!lv || l0_words > r.remaining() / 4) return Status::Corruption(what + ": layer-0 lists run past the end");
  const uint8_t* l0 = r.Bytes(l0_words * 4);
  const uint64_t uw = r.U64();
  if (!r.ok() || uw > r.remaining() / 4) return Status::Corruption(what + ": upper lists run past the end");
  const uint8_t* up = r.Bytes(uw * 4);
  if (!r.ok() || r.remaining() != 0) return Status::Corruption(what + ": trailing bytes");
  g->level.assign(lv, lv + n);
  g->l0.resize(l0_words);
  std::memcpy(g->l0.data(), l0, l0_words * 4);
  g->upper_off.assign(n + 1, 0);
  for (size_t i = 0; i < n; ++i) g->upper_off[i + 1] = g->upper_off[i] + size_t{g->level[i]} * (1 + g->m);
  if (g->upper_off[n] != uw) return Status::Corruption(what + ": upper lists do not match the levels");
  g->upper.resize(uw);
  std::memcpy(g->upper.data(), up, uw * 4);
  return Status::Ok();
}

}  // namespace lodestone::format
