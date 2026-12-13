// Write-ahead log: segment files, the append/flush path, and replay.
#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "format.h"
#include "lodestone/store.h"

namespace lodestone {

std::string SegmentName(uint64_t n);  // "000001.log"

// Segment numbers present in wal_dir, ascending. Other files are ignored.
Status ListSegments(const std::string& wal_dir, std::vector<uint64_t>* out);

// Creates wal_dir/<n>.log holding only a header with `base_lsn`, atomically
// and durably (temp name, fsync, rename, fsync dir). A segment therefore
// either exists with a complete header or does not exist at all.
Status CreateSegment(const std::string& wal_dir, uint64_t n, uint32_t dim, Metric metric, uint64_t base_lsn);

// Appends to one segment. Not thread-safe; the Store serialises writers.
class WalWriter {
 public:
  WalWriter() = default;
  ~WalWriter() { Close(); }
  WalWriter(const WalWriter&) = delete;
  WalWriter& operator=(const WalWriter&) = delete;

  Status Open(const std::string& wal_dir, uint64_t segment);
  void Close();

  // One write() of a fully built record. Not durable until Flush().
  Status Append(std::span<const uint8_t> record);
  // fdatasync. A failure is fatal for the store (fsyncgate): never retried.
  Status Flush();

  uint64_t segment() const { return segment_; }
  uint64_t size() const { return size_; }

 private:
  std::string path_;
  int fd_ = -1;
  uint64_t segment_ = 0;
  uint64_t size_ = 0;
};

struct ReplayResult {
  uint64_t last_lsn = 0;         // last valid record replayed (next_lsn - 1 if none)
  uint64_t records = 0;
  uint64_t truncated_bytes = 0;  // torn tail cut from the last segment
};

using ReplayFn = std::function<Status(const format::Record&)>;

// Replays `segments` (contiguous, ascending) in order. The first segment
// must start at `next_lsn` and every record must carry the next LSN.
//   - A bad record at the end of the last segment with no valid record after
//     it is a torn tail: the segment is truncated there and fsynced.
//   - Any other bad record is Corruption (ADR-008).
Status ReplayWal(const std::string& wal_dir, const std::vector<uint64_t>& segments, uint32_t dim, Metric metric,
                 uint64_t next_lsn, const ReplayFn& fn, ReplayResult* result);

}  // namespace lodestone
