#include "wal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>

#include "io.h"
#include "lodestone/mutants.h"

namespace lodestone {

namespace fs = std::filesystem;

std::string SegmentName(uint64_t n) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%06llu.log", static_cast<unsigned long long>(n));
  return buf;
}

Status ListSegments(const std::string& wal_dir, std::vector<uint64_t>* out) {
  out->clear();
  std::error_code ec;
  for (fs::directory_iterator it(wal_dir, ec), end; !ec && it != end; it.increment(ec)) {
    const fs::path& p = it->path();
    if (p.extension() != ".log") continue;
    const std::string stem = p.stem().string();
    if (stem.empty() || stem.size() > 19 || !std::all_of(stem.begin(), stem.end(), [](char c) { return c >= '0' && c <= '9'; }))
      continue;
    out->push_back(std::stoull(stem));
  }
  if (ec) return Status::IOError("list " + wal_dir + ": " + ec.message());
  std::sort(out->begin(), out->end());
  return Status::Ok();
}

Status CreateSegment(const std::string& wal_dir, uint64_t n, uint32_t dim, Metric metric, uint64_t base_lsn) {
  std::vector<uint8_t> header;
  format::EncodeSegmentHeader(dim, metric, base_lsn, header);
  return io::WriteFileAtomic(wal_dir, SegmentName(n), header, nullptr, nullptr, nullptr);
}

// ---- WalWriter -------------------------------------------------------------

Status WalWriter::Open(const std::string& wal_dir, uint64_t segment) {
  Close();
  path_ = io::Join(wal_dir, SegmentName(segment));
  fd_ = ::open(path_.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
  if (fd_ < 0) return io::ErrnoStatus("open", path_, errno);
  struct stat sb {};
  if (::fstat(fd_, &sb) != 0) {
    const int e = errno;
    Close();
    return io::ErrnoStatus("stat", path_, e);
  }
  segment_ = segment;
  size_ = static_cast<uint64_t>(sb.st_size);
  return Status::Ok();
}

void WalWriter::Close() {
  if (fd_ >= 0) ::close(fd_);
  fd_ = -1;
}

Status WalWriter::Append(std::span<const uint8_t> record) {
  Status s = io::WriteAll(fd_, record.data(), record.size(), path_);
  if (s.ok()) size_ += record.size();
  return s;
}

Status WalWriter::Flush() {
  // The flush site. The skip_fsync mutant removes it so the power-loss kill
  // test can prove it would notice (1.6b).
  if constexpr (!mutants::kSkipFsync) {
    if (::fdatasync(fd_) != 0) return io::ErrnoStatus("fdatasync", path_, errno);
  }
  return Status::Ok();
}

// ---- replay ------------------------------------------------------------------

Status ReplayWal(const std::string& wal_dir, const std::vector<uint64_t>& segments, uint32_t dim, Metric metric,
                 uint64_t next_lsn, const ReplayFn& fn, ReplayResult* result) {
  *result = {};
  uint64_t expected = next_lsn;
  std::vector<uint8_t> buf;
  format::Record rec;

  for (size_t i = 0; i < segments.size(); ++i) {
    const bool last = i + 1 == segments.size();
    const std::string path = io::Join(wal_dir, SegmentName(segments[i]));
    Status s = io::ReadFile(path, &buf);
    if (!s.ok()) return s;

    format::FileHeader h;
    uint64_t base_lsn = 0;
    s = format::ParseSegmentHeader(buf, path, &h, &base_lsn);
    if (!s.ok()) return s;
    if (h.dim != dim || h.metric != metric) return Status::Corruption(path + ": dim/metric differ from the MANIFEST");
    if (base_lsn != expected)
      return Status::Corruption(path + ": starts at LSN " + std::to_string(base_lsn) + ", expected " +
                                std::to_string(expected) + " (records missing between segments)");

    size_t off = format::kSegmentHeaderSize;
    while (off < buf.size()) {
      size_t n = 0;
      const format::Decoded d = format::DecodeRecord(buf, off, dim, &rec, &n);
      if (d == format::Decoded::kOk) {
        if (rec.lsn != expected)
          return Status::Corruption(path + ": record at offset " + std::to_string(off) + " has LSN " +
                                    std::to_string(rec.lsn) + ", expected " + std::to_string(expected));
        s = fn(rec);
        if (!s.ok()) return s;
        ++expected;
        ++result->records;
        off += n;
        continue;
      }
      const std::string where = path + ": record at offset " + std::to_string(off) + " (LSN " +
                                std::to_string(expected) + ")";
      if (d == format::Decoded::kMalformed) return Status::Corruption(where + " has a valid checksum but bad contents");
      if (!last) return Status::Corruption(where + " is damaged and is not at the end of the log");

      // ADR-008: a torn tail has nothing valid after it. Look for any record
      // that could have followed this one; if one exists, this is damage in
      // the middle of the log, and dropping the rest could lose confirmed
      // writes. The LSN window keeps the scan linear in practice.
      const uint64_t max_lsn = expected + (buf.size() - off) / format::kRecordMinSize;
      for (size_t o = off + 1; o + format::kRecordMinSize <= buf.size(); ++o)
        if (format::LooksLikeRecord(buf, o, expected, max_lsn))
          return Status::Corruption(where + " is damaged, but a valid record follows at offset " +
                                    std::to_string(o) + "; refusing to drop it (ADR-008)");

      s = io::TruncateDurably(path, off);
      if (!s.ok()) return s;
      result->truncated_bytes = buf.size() - off;
      break;
    }
  }
  result->last_lsn = expected - 1;
  return Status::Ok();
}

}  // namespace lodestone
