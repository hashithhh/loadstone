// Store: open/recovery, the durable write path, checkpoint.
//
// Design: Obsidian "Lodestone - Architecture" -> On-disk format, WAL and
// recovery protocol. Formats: src/format.h. Decisions: docs/adr/008, 010.
//
// Data dir:
//   LOCK              flock(): one Store per directory
//   MANIFEST          {dim, metric, snapshot_lsn, first_live_segment}, replaced atomically
//   wal/NNNNNN.log    WAL segments; each header names the LSN its first record must carry
//   snap/<lsn>.vec    snapshot of the VectorTable at <lsn>
//   index/<lsn>.hnsw  HNSW graph over that snapshot (phase 3.3). Derived and
//                     optional: used only if it matches, else rebuilt (ADR-017)
//
// Invariants:
//   - Insert/Remove return OK only after the fdatasync covering their record
//     returned success. Durable first, visible second.
//   - After any I/O error on a write path the store accepts no more writes
//     (a failed fsync is never retried; fsyncgate). Recovery on the next Open
//     decides what survived.
//   - Nothing is deleted until the MANIFEST that stops referencing it is durable.
//
// Threads (phase 2.1): one writer at a time (mu_ serialises Insert, Remove,
// Checkpoint, Close); any number of readers (Search, Get, ForEachId, Size)
// that never take mu_. Readers see the VectorTable as of the last LSN the
// writer published, and it publishes an LSN only after its fsync returned.
// See vector_table.h for the memory-ordering argument.
#include "lodestone/store.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

#include "format.h"
#include "io.h"
#include "lodestone/exact_index.h"
#include "lodestone/mutants.h"
#include "lodestone/test_point.h"
#include "vector_table.h"
#include "wal.h"

namespace lodestone {

std::string Status::ToString() const {
  static constexpr const char* kNames[] = {"OK",      "NotFound", "InvalidArgument", "Corruption",
                                           "IOError", "Busy",     "NotImplemented"};
  std::string s = kNames[static_cast<int>(code_)];
  if (!msg_.empty()) s += ": " + msg_;
  return s;
}

namespace {

namespace fs = std::filesystem;

constexpr const char* kManifest = "MANIFEST";
constexpr const char* kLock = "LOCK";

std::string SnapshotName(uint64_t lsn) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "%020llu.vec", static_cast<unsigned long long>(lsn));
  return buf;
}

std::string IndexName(uint64_t lsn) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "%020llu.hnsw", static_cast<unsigned long long>(lsn));
  return buf;
}

double MsSince(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

bool AllDigits(const std::string& s) {
  if (s.empty() || s.size() > 20) return false;
  for (char c : s)
    if (c < '0' || c > '9') return false;
  return true;
}

// Files in `dir` with extension `ext` and an all-digit stem, as numbers.
Status ListNumbered(const std::string& dir, const char* ext, std::vector<uint64_t>* out) {
  out->clear();
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const fs::path& p = it->path();
    if (p.extension() == ext && AllDigits(p.stem().string())) out->push_back(std::stoull(p.stem().string()));
  }
  if (ec) return Status::IOError("list " + dir + ": " + ec.message());
  return Status::Ok();
}

// Leftovers of an interrupted WriteFileAtomic. They were never renamed into
// place, so nothing refers to them.
Status RemoveTempFiles(const std::string& dir) {
  std::error_code ec;
  std::vector<std::string> doomed;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    if (it->path().extension() == ".tmp") doomed.push_back(it->path().string());
  if (ec) return Status::IOError("list " + dir + ": " + ec.message());
  for (const auto& p : doomed) {
    Status s = io::RemoveFile(p);
    if (!s.ok()) return s;
  }
  return Status::Ok();
}

bool AllFinite(std::span<const float> v) {
  for (float f : v)
    if (!std::isfinite(f)) return false;
  return true;
}

class StoreImpl final : public Store {
 public:
  StoreImpl(std::string dir, const Options& opts)
      : dir_(std::move(dir)),
        wal_dir_(io::Join(dir_, "wal")),
        snap_dir_(io::Join(dir_, "snap")),
        index_dir_(io::Join(dir_, "index")),
        opts_(opts),
        table_(opts.dim, opts.metric,
               HnswParams{opts.hnsw_m, opts.hnsw_ef_construction, opts.hnsw_seed, /*heuristic=*/true}) {}

  // Readers must have returned before the Store is destroyed (as for any
  // object); Close() alone is safe while readers run.
  ~StoreImpl() override {
    StopCheckpointThread();
    std::lock_guard<std::mutex> lk(mu_);
    (void)CloseLocked();
  }

  Status Recover();

  Status Insert(uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta) override;
  Status Remove(uint64_t id) override;
  Status Search(std::span<const float> query, uint32_t k, const SearchParams& params,
                std::vector<Hit>* out) const override;
  Status Get(uint64_t id, std::vector<float>* vec, std::vector<uint8_t>* meta) const override;
  Status ForEachId(const std::function<void(uint64_t id)>& fn) const override;
  uint64_t Size() const override;
  IndexStats OpenIndexStats() const override { return index_stats_; }
  Status Checkpoint() override;
  Status Compact() override;
  Status Close() override;

 private:
  Status CreateDirs();
  Status TakeLock();
  Status InitFresh(format::Manifest* m);
  Status Apply(const format::Record& rec);
  // Recovery step 4b: load index/<snapshot_lsn>.hnsw if it fits, else rebuild.
  void OpenIndex(uint64_t snapshot_lsn);

  Status WritableLocked();
  Status LogLocked(const std::vector<uint8_t>& record);
  Status RollLocked(uint64_t base_lsn);
  // The whole checkpoint; callers hold ckpt_mu_ (not mu_).
  Status RunCheckpoint();
  // Runs after a confirmed write is applied: asks the checkpoint thread for a
  // checkpoint and returns at once (ADR-011). A failed automatic checkpoint
  // kills the store for later writes but never un-confirms a write.
  //
  // Backpressure: a writer that outruns the checkpoint thread would let the
  // WAL, and so recovery time, grow without bound, defeating ADR-011. Once the
  // WAL since the last checkpoint reaches twice the threshold, the writer
  // waits (mu_ released) until a checkpoint has rolled the WAL. The write is
  // already durable and visible; only its ack is delayed.
  void MaybeCheckpointLocked(std::unique_lock<std::mutex>& lk) {
    if (!opts_.checkpoint_wal_bytes || wal_bytes_since_ckpt_ < opts_.checkpoint_wal_bytes) return;
    if (!ckpt_requested_) {
      ckpt_requested_ = true;
      ckpt_cv_.notify_one();
    }
    ckpt_rolled_cv_.wait(lk, [this] {
      return wal_bytes_since_ckpt_ < 2 * opts_.checkpoint_wal_bytes || dead_ || ckpt_stop_;
    });
  }
  void CheckpointThread();
  void StopCheckpointThread();
  // Runs after a confirmed write too. Memory only, cannot fail.
  void MaybeCompactLocked() {
    const double dead = static_cast<double>(table_.dead());
    if (opts_.compact_dead_fraction > 0 && table_.dead() >= opts_.compact_min_dead &&
        dead >= opts_.compact_dead_fraction * static_cast<double>(table_.rows())) {
      LODESTONE_TEST_POINT("compact.before");
      table_.Compact();
      LODESTONE_TEST_POINT("compact.after");
    }
  }
  Status CloseLocked();
  // Records the first write-path failure; from then on writes return IOError.
  Status Fail(Status s) {
    if (!dead_) {
      dead_ = true;
      dead_reason_ = s.ToString();
    }
    ckpt_rolled_cv_.notify_all();  // a writer waiting on backpressure must not wait forever
    return s.code() == Status::Code::kIOError ? s : Status::IOError(s.ToString());
  }

  const std::string dir_, wal_dir_, snap_dir_, index_dir_;
  const Options opts_;

  mutable std::mutex mu_;  // the writer's lock; readers never take it
  int lock_fd_ = -1;
  VectorTable table_;
  WalWriter wal_;
  uint64_t last_lsn_ = 0;      // last LSN written to the WAL
  uint64_t snapshot_lsn_ = 0;  // LSN of the snapshot the MANIFEST names (0 = none)
  bool dead_ = false;
  std::string dead_reason_;
  std::atomic<bool> closed_{false};  // read by readers without mu_
  uint64_t wal_bytes_since_ckpt_ = 0;  // record bytes in the WAL after snapshot_lsn_
  bool pending_flush_ = false;  // only ever set by the ack_before_flush mutant
  std::vector<uint8_t> buf_;    // reused record buffer
  IndexStats index_stats_;      // written once, in Recover()

  // Background checkpoints (2.2b). Lock order: ckpt_mu_, then mu_.
  std::mutex ckpt_mu_;                // one checkpoint at a time (thread or Checkpoint())
  std::condition_variable ckpt_cv_;   // waits on mu_: checkpoint requested or stop
  std::condition_variable ckpt_rolled_cv_;  // waits on mu_: WAL rolled, or the store failed
  bool ckpt_requested_ = false;       // guarded by mu_
  bool ckpt_stop_ = false;            // guarded by mu_
  std::thread ckpt_thread_;
};

// ---- open / recovery ---------------------------------------------------------

Status StoreImpl::CreateDirs() {
  std::error_code ec;
  if (!fs::exists(dir_, ec)) {
    if (!opts_.create_if_missing) return Status::InvalidArgument(dir_ + " does not exist and create_if_missing is false");
    fs::create_directories(dir_, ec);
    if (ec) return Status::IOError("mkdir " + dir_ + ": " + ec.message());
    fs::path parent = fs::absolute(fs::path(dir_), ec).lexically_normal();
    if (!parent.has_filename()) parent = parent.parent_path();
    Status s = io::SyncDir(parent.parent_path().string());
    if (!s.ok()) return s;
  } else if (!fs::is_directory(dir_, ec)) {
    return Status::InvalidArgument(dir_ + " is not a directory");
  }
  bool created = false;
  for (const auto& sub : {wal_dir_, snap_dir_, index_dir_}) {
    if (fs::exists(sub, ec)) continue;
    fs::create_directory(sub, ec);
    if (ec) return Status::IOError("mkdir " + sub + ": " + ec.message());
    created = true;
  }
  return created ? io::SyncDir(dir_) : Status::Ok();
}

Status StoreImpl::TakeLock() {
  const std::string path = io::Join(dir_, kLock);
  lock_fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (lock_fd_ < 0) return io::ErrnoStatus("open", path, errno);
  // flock locks belong to the open file description, so a second Open in the
  // same process is refused too, not just one in another process.
  if (::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) {
    const int e = errno;
    if (e == EWOULDBLOCK) return Status::Busy(dir_ + " is open in another Store");
    return io::ErrnoStatus("flock", path, e);
  }
  return Status::Ok();
}

// No MANIFEST. That is only legitimate for a new directory, or one whose
// creation crashed before the MANIFEST was written: then no snapshot exists
// and no segment holds a record (creation writes no records). Anything else
// means the MANIFEST was lost, and starting empty would hide that.
Status StoreImpl::InitFresh(format::Manifest* m) {
  std::vector<uint64_t> snaps, segs;
  Status s = ListNumbered(snap_dir_, ".vec", &snaps);
  if (!s.ok()) return s;
  if (!snaps.empty()) return Status::Corruption(dir_ + ": MANIFEST is missing but snapshots exist");
  s = ListSegments(wal_dir_, &segs);
  if (!s.ok()) return s;
  for (uint64_t n : segs) {
    const std::string p = io::Join(wal_dir_, SegmentName(n));
    std::error_code ec;
    const auto size = fs::file_size(p, ec);
    if (ec) return Status::IOError("stat " + p + ": " + ec.message());
    if (size > format::kSegmentHeaderSize)
      return Status::Corruption(dir_ + ": MANIFEST is missing but " + p + " holds records");
    s = io::RemoveFile(p);
    if (!s.ok()) return s;
  }
  // Segment first, MANIFEST last: a crash in between leaves a header-only
  // segment and no MANIFEST, which the check above accepts as fresh.
  s = CreateSegment(wal_dir_, 1, opts_.dim, opts_.metric, /*base_lsn=*/1);
  if (!s.ok()) return s;
  *m = {opts_.dim, opts_.metric, /*snapshot_lsn=*/0, /*first_live_segment=*/1};
  return io::WriteFileAtomic(dir_, kManifest, format::EncodeManifest(*m), nullptr, nullptr, nullptr);
}

Status StoreImpl::Apply(const format::Record& rec) {
  if (rec.type == format::RecordType::kInsert) {
    table_.Upsert(rec.lsn, rec.id, rec.vec, rec.meta);
    return Status::Ok();
  }
  // The writer never logs a delete of an absent id, so this is a bug or
  // damage that happens to carry a valid checksum.
  if (!table_.Remove(rec.lsn, rec.id))
    return Status::Corruption("WAL LSN " + std::to_string(rec.lsn) + " deletes id " + std::to_string(rec.id) +
                              ", which is not present");
  return Status::Ok();
}

Status StoreImpl::Recover() {
  Status s = CreateDirs();
  if (!s.ok()) return s;
  s = TakeLock();
  if (!s.ok()) return s;
  for (const auto& d : {dir_, wal_dir_, snap_dir_, index_dir_}) {
    s = RemoveTempFiles(d);
    if (!s.ok()) return s;
  }

  // 1. MANIFEST.
  format::Manifest m;
  const std::string manifest_path = io::Join(dir_, kManifest);
  std::vector<uint8_t> bytes;
  s = io::ReadFile(manifest_path, &bytes);
  if (s.code() == Status::Code::kNotFound) {
    s = InitFresh(&m);
    if (!s.ok()) return s;
  } else if (!s.ok()) {
    return s;
  } else {
    s = format::DecodeManifest(bytes, manifest_path, &m);
    if (!s.ok()) return s;
    if (m.dim != opts_.dim || m.metric != opts_.metric)
      return Status::InvalidArgument(dir_ + " holds dim " + std::to_string(m.dim) + " metric " +
                                     std::to_string(static_cast<int>(m.metric)) + "; opened with dim " +
                                     std::to_string(opts_.dim) + " metric " +
                                     std::to_string(static_cast<int>(opts_.metric)));
  }
  snapshot_lsn_ = m.snapshot_lsn;

  // 2. Delete what a crashed checkpoint left behind. The MANIFEST is durable
  //    and no longer references these, so they are garbage.
  std::vector<uint64_t> segs, snaps, live;
  s = ListSegments(wal_dir_, &segs);
  if (!s.ok()) return s;
  s = ListNumbered(snap_dir_, ".vec", &snaps);
  if (!s.ok()) return s;
  bool removed = false;
  for (uint64_t n : segs) {
    if (n >= m.first_live_segment) {
      live.push_back(n);
      continue;
    }
    s = io::RemoveFile(io::Join(wal_dir_, SegmentName(n)));
    if (!s.ok()) return s;
    removed = true;
  }
  for (uint64_t lsn : snaps) {
    if (lsn == m.snapshot_lsn) continue;
    s = io::RemoveFile(io::Join(snap_dir_, SnapshotName(lsn)));
    if (!s.ok()) return s;
    removed = true;
  }
  std::vector<uint64_t> indexes;
  s = ListNumbered(index_dir_, ".hnsw", &indexes);
  if (!s.ok()) return s;
  for (uint64_t lsn : indexes) {
    if (lsn == m.snapshot_lsn && table_.has_graph()) continue;
    s = io::RemoveFile(io::Join(index_dir_, IndexName(lsn)));
    if (!s.ok()) return s;
    removed = true;
  }
  if (removed) {
    s = io::SyncDir(wal_dir_);
    if (s.ok()) s = io::SyncDir(snap_dir_);
    if (s.ok()) s = io::SyncDir(index_dir_);
    if (!s.ok()) return s;
  }

  // 3. The live segments must run first_live_segment, +1, +2, ... with no gap.
  if (live.empty() || live.front() != m.first_live_segment)
    return Status::Corruption(wal_dir_ + ": segment " + SegmentName(m.first_live_segment) +
                              " named by the MANIFEST is missing");
  for (size_t i = 1; i < live.size(); ++i)
    if (live[i] != live[i - 1] + 1)
      return Status::Corruption(wal_dir_ + ": segment " + SegmentName(live[i - 1] + 1) + " is missing");

  // 4. Snapshot.
  if (m.snapshot_lsn > 0) {
    const std::string path = io::Join(snap_dir_, SnapshotName(m.snapshot_lsn));
    s = io::ReadFile(path, &bytes);
    if (s.code() == Status::Code::kNotFound) return Status::Corruption(path + " named by the MANIFEST is missing");
    if (!s.ok()) return s;
    s = format::DecodeSnapshot(bytes, path, opts_.dim, opts_.metric, m.snapshot_lsn,
                               [&](uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta) {
                                 if (table_.Contains(id))
                                   return Status::Corruption(path + ": id " + std::to_string(id) + " appears twice");
                                 table_.Upsert(m.snapshot_lsn, id, vec, meta, /*index=*/false);
                                 return Status::Ok();
                               });
    if (!s.ok()) return s;
    std::vector<uint8_t>().swap(bytes);
  }
  OpenIndex(m.snapshot_lsn);

  // 5. Replay the WAL after the snapshot; cut a torn tail.
  ReplayResult rr;
  const uint64_t indexed_before = table_.Read().graph() ? table_.Read().graph()->size() : 0;
  s = ReplayWal(wal_dir_, live, opts_.dim, opts_.metric, m.snapshot_lsn + 1,
                [this](const format::Record& rec) { return Apply(rec); }, &rr);
  if (!s.ok()) return s;
  last_lsn_ = rr.last_lsn;
  if (table_.Read().graph()) index_stats_.nodes_replayed = table_.Read().graph()->size() - indexed_before;
  table_.PublishLsn(last_lsn_);  // readers and the checkpoint view start at the recovered LSN
  for (uint64_t n : live) {
    std::error_code ec;
    uint64_t sz = fs::file_size(io::Join(wal_dir_, SegmentName(n)), ec);
    if (!ec && sz > format::kSegmentHeaderSize) wal_bytes_since_ckpt_ += sz - format::kSegmentHeaderSize;
  }

  // 6. Open for writes, appending to the last segment.
  s = wal_.Open(wal_dir_, live.back());
  if (!s.ok()) return s;
  ckpt_thread_ = std::thread([this] { CheckpointThread(); });
  return Status::Ok();
}

// The index file is derived data: anything wrong with it means "rebuild", never
// "refuse to start" (contrast ADR-008 for the WAL). ADR-017.
void StoreImpl::OpenIndex(uint64_t snapshot_lsn) {
  if (!table_.has_graph()) return;
  const auto t0 = std::chrono::steady_clock::now();
  if (snapshot_lsn > 0 && table_.rows() > 0) {
    const std::string path = io::Join(index_dir_, IndexName(snapshot_lsn));
    std::vector<uint8_t> bytes;
    Status s = io::ReadFile(path, &bytes);
    if (s.ok()) {
      uint64_t lsn = 0;
      GraphImage img;
      s = format::DecodeIndex(bytes, path, opts_.dim, opts_.metric, &lsn, &img);
      std::vector<uint8_t>().swap(bytes);
      if (!s.ok()) {
        index_stats_.rejected = s.ToString();
      } else if (lsn != snapshot_lsn) {
        index_stats_.rejected = path + ": holds LSN " + std::to_string(lsn);
      } else if (img.m != opts_.hnsw_m || img.ef_construction != opts_.hnsw_ef_construction) {
        index_stats_.rejected = path + ": built with M " + std::to_string(img.m) + ", ef_construction " +
                                std::to_string(img.ef_construction) + "; options differ";
      } else if (!table_.LoadGraph(img)) {
        index_stats_.rejected = path + ": does not match the snapshot (" + std::to_string(img.size()) +
                                " nodes, snapshot has " + std::to_string(table_.rows()) + ") or is inconsistent";
      } else {
        index_stats_.loaded_from_file = true;
        index_stats_.load_ms = MsSince(t0);
        return;
      }
    } else if (s.code() != Status::Code::kNotFound) {
      index_stats_.rejected = s.ToString();
    }
  }
  const auto t1 = std::chrono::steady_clock::now();
  index_stats_.nodes_rebuilt = table_.unindexed();
  table_.IndexRemaining();
  index_stats_.rebuild_ms = MsSince(t1);
}

// ---- write path --------------------------------------------------------------

Status StoreImpl::WritableLocked() {
  if (closed_.load(std::memory_order_relaxed)) return Status::IOError("store is closed");
  if (dead_) return Status::IOError("store stopped accepting writes after: " + dead_reason_);
  if (pending_flush_) {  // ack_before_flush mutant: flush the write it already acked
    pending_flush_ = false;
    Status s = wal_.Flush();
    if (!s.ok()) return Fail(s);
  }
  return Status::Ok();
}

Status StoreImpl::RollLocked(uint64_t base_lsn) {
  const uint64_t next = wal_.segment() + 1;
  Status s = CreateSegment(wal_dir_, next, opts_.dim, opts_.metric, base_lsn);
  if (!s.ok()) return Fail(s);
  s = wal_.Open(wal_dir_, next);
  if (!s.ok()) return Fail(s);
  LODESTONE_TEST_POINT("wal.after_roll");
  return Status::Ok();
}

// Appends one record carrying LSN last_lsn_ + 1 and makes it durable.
Status StoreImpl::LogLocked(const std::vector<uint8_t>& record) {
  if (wal_.size() > format::kSegmentHeaderSize && wal_.size() + record.size() > opts_.wal_segment_bytes) {
    Status s = RollLocked(last_lsn_ + 1);
    if (!s.ok()) return s;
  }
  Status s = wal_.Append(record);
  if (!s.ok()) return Fail(s);
  ++last_lsn_;
  wal_bytes_since_ckpt_ += record.size();
  LODESTONE_TEST_POINT("wal.after_write");

  if constexpr (mutants::kAckBeforeFlush) {
    // Mutant: ack now, flush at the start of the next operation.
    pending_flush_ = true;
    return Status::Ok();
  }
  s = wal_.Flush();
  if (!s.ok()) return Fail(s);
  LODESTONE_TEST_POINT("wal.after_fsync");
  return Status::Ok();
}

Status StoreImpl::Insert(uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta) {
  if (vec.size() != opts_.dim)
    return Status::InvalidArgument("vector has " + std::to_string(vec.size()) + " floats, store dim is " +
                                   std::to_string(opts_.dim));
  if (!AllFinite(vec)) return Status::InvalidArgument("vector holds NaN or Inf");
  if (meta.size() > format::kMaxMetaBytes)
    return Status::InvalidArgument("meta is " + std::to_string(meta.size()) + " bytes, limit " +
                                   std::to_string(format::kMaxMetaBytes));

  std::unique_lock<std::mutex> lk(mu_);
  Status s = WritableLocked();
  if (!s.ok()) return s;
  format::EncodeInsert(last_lsn_ + 1, id, vec, meta, buf_);
  s = LogLocked(buf_);
  if (!s.ok()) return s;
  table_.Upsert(last_lsn_, id, vec, meta);  // durable first, visible second
  MaybeCompactLocked();
  MaybeCheckpointLocked(lk);
  return Status::Ok();
}

Status StoreImpl::Remove(uint64_t id) {
  std::unique_lock<std::mutex> lk(mu_);
  Status s = WritableLocked();
  if (!s.ok()) return s;
  if (!table_.Contains(id)) return Status::NotFound("id " + std::to_string(id));
  format::EncodeDelete(last_lsn_ + 1, id, buf_);
  s = LogLocked(buf_);
  if (!s.ok()) return s;
  table_.Remove(last_lsn_, id);
  MaybeCompactLocked();
  MaybeCheckpointLocked(lk);
  return Status::Ok();
}

// ---- checkpoint --------------------------------------------------------------
//
// 1. Roll the WAL so every record after ckpt lands in a segment that survives.
// 2. Write snap/<ckpt>.vec: temp, fsync, rename, fsync dir.
// 3. Replace MANIFEST the same way, now naming the new snapshot and segment.
// 4. Only then delete older segments and the old snapshot, and fsync the dirs.
// A crash anywhere leaves either the old MANIFEST (old snapshot + all its
// segments still present) or the new one; Recover() deletes the leftovers.
Status StoreImpl::Checkpoint() {
  std::lock_guard<std::mutex> ck(ckpt_mu_);
  return RunCheckpoint();
}

// Phase 2.2b: only step 1 (roll, and pick the LSN) holds the writer mutex.
// The snapshot is serialised from a reader Snapshot pinned at that LSN while
// the writer carries on appending to the new segment. Steps 2-4 touch only
// files the writer no longer writes to.
Status StoreImpl::RunCheckpoint() {
  uint64_t ckpt, first_live, old_snapshot;
  std::optional<Snapshot> view;
  {
    std::lock_guard<std::mutex> lk(mu_);
    ckpt_requested_ = false;
    Status s = WritableLocked();
    if (!s.ok()) return s;
    if (last_lsn_ == snapshot_lsn_) return Status::Ok();  // nothing new since the last one
    ckpt = last_lsn_;
    if (wal_.size() > format::kSegmentHeaderSize) {
      s = RollLocked(ckpt + 1);
      if (!s.ok()) return s;
    }
    first_live = wal_.segment();
    wal_bytes_since_ckpt_ = 0;  // what is written from here on lands in first_live or later
    ckpt_rolled_cv_.notify_all();
    old_snapshot = snapshot_lsn_;
    view.emplace(table_.Read());  // everything up to ckpt is published; nothing after it yet
  }
  auto fail = [this](Status s) {
    std::lock_guard<std::mutex> lk(mu_);
    return Fail(std::move(s));
  };
  if (view->lsn() != ckpt) return fail(Status::Corruption("checkpoint view at LSN " + std::to_string(view->lsn()) +
                                                         ", expected " + std::to_string(ckpt)));

  std::vector<uint8_t> snap;
  uint64_t count = 0;
  for (size_t slot = 0; slot < view->rows(); ++slot) count += view->live(slot);
  format::BeginSnapshot(opts_.dim, opts_.metric, ckpt, count, snap);
  for (size_t slot = 0; slot < view->rows(); ++slot)
    if (view->live(slot)) format::PutSnapshotEntry(view->id(slot), {view->vec(slot), opts_.dim}, view->meta(slot), snap);
  format::EndSnapshot(snap);
  // The graph over the same live entries, numbered as the snapshot numbers
  // them. Built from the pinned view while the writer keeps inserting.
  std::vector<uint8_t> index;
  if (view->graph()) {
    index = format::EncodeIndex(opts_.dim, opts_.metric, ckpt, VectorTable::GraphImageOf(*view));
    LODESTONE_TEST_POINT("ckpt.after_index_build");
  }
  view.reset();  // unpin: a table compacted meanwhile can be freed
  Status s = io::WriteFileAtomic(snap_dir_, SnapshotName(ckpt), snap, "ckpt.after_snapshot_fsync",
                                 "ckpt.after_snapshot_rename", nullptr);
  if (!s.ok()) return fail(s);
  std::vector<uint8_t>().swap(snap);
  if (!index.empty()) {
    // Before the MANIFEST: once the MANIFEST names this snapshot, its index is
    // already in place. A crash before this rename just means a rebuild.
    s = io::WriteFileAtomic(index_dir_, IndexName(ckpt), index, nullptr, "ckpt.after_index_rename", nullptr);
    if (!s.ok()) return fail(s);
    std::vector<uint8_t>().swap(index);
  }

  const format::Manifest m{opts_.dim, opts_.metric, ckpt, first_live};
  s = io::WriteFileAtomic(dir_, kManifest, format::EncodeManifest(m), nullptr, "ckpt.after_manifest_rename",
                          "ckpt.after_dir_fsync");
  if (!s.ok()) return fail(s);
  {
    std::lock_guard<std::mutex> lk(mu_);
    snapshot_lsn_ = ckpt;
  }

  std::vector<uint64_t> segs;
  s = ListSegments(wal_dir_, &segs);
  if (!s.ok()) return fail(s);
  for (uint64_t n : segs) {
    if (n >= first_live) continue;
    s = io::RemoveFile(io::Join(wal_dir_, SegmentName(n)));
    if (!s.ok()) return fail(s);
  }
  if (old_snapshot > 0) {
    s = io::RemoveFile(io::Join(snap_dir_, SnapshotName(old_snapshot)));
    if (!s.ok()) return fail(s);
    std::error_code ec;
    if (fs::exists(io::Join(index_dir_, IndexName(old_snapshot)), ec)) {
      s = io::RemoveFile(io::Join(index_dir_, IndexName(old_snapshot)));
      if (!s.ok()) return fail(s);
    }
  }
  s = io::SyncDir(wal_dir_);
  if (s.ok()) s = io::SyncDir(snap_dir_);
  if (s.ok()) s = io::SyncDir(index_dir_);
  if (!s.ok()) return fail(s);
  LODESTONE_TEST_POINT("ckpt.after_wal_delete");
  return Status::Ok();
}

void StoreImpl::CheckpointThread() {
  for (;;) {
    {
      std::unique_lock<std::mutex> lk(mu_);
      ckpt_cv_.wait(lk, [this] { return ckpt_stop_ || ckpt_requested_; });
      if (ckpt_stop_) return;
    }
    std::lock_guard<std::mutex> ck(ckpt_mu_);
    (void)RunCheckpoint();  // a failure has already stopped writes (Fail)
  }
}

void StoreImpl::StopCheckpointThread() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    ckpt_stop_ = true;
  }
  ckpt_cv_.notify_all();
  ckpt_rolled_cv_.notify_all();
  if (ckpt_thread_.joinable()) ckpt_thread_.join();
}

// ---- compaction (2.2) -------------------------------------------------------

Status StoreImpl::Compact() {
  std::lock_guard<std::mutex> lk(mu_);
  if (closed_.load(std::memory_order_relaxed)) return Status::IOError("store is closed");
  table_.Compact();
  return Status::Ok();
}

// ---- reads -------------------------------------------------------------------

Status StoreImpl::Search(std::span<const float> query, uint32_t k, const SearchParams& params,
                         std::vector<Hit>* out) const {
  if (!out) return Status::InvalidArgument("out is null");
  if (query.size() != opts_.dim)
    return Status::InvalidArgument("query has " + std::to_string(query.size()) + " floats, store dim is " +
                                   std::to_string(opts_.dim));
  if (!AllFinite(query)) return Status::InvalidArgument("query holds NaN or Inf");
  if (closed_.load(std::memory_order_acquire)) return Status::IOError("store is closed");
  const Snapshot view = table_.Read();
  const HnswGraph* g = view.graph();
  if (params.exact || !g) {
    *out = ExactTopK(view, query, k, opts_.metric);
    return Status::Ok();
  }
  *out = HnswTopK(view, query, k, params.ef);  // snapshot semantics as for the exact scan
  return Status::Ok();
}

Status StoreImpl::Get(uint64_t id, std::vector<float>* vec, std::vector<uint8_t>* meta) const {
  if (closed_.load(std::memory_order_acquire)) return Status::IOError("store is closed");
  return table_.Read().Get(id, vec, meta) ? Status::Ok() : Status::NotFound("id " + std::to_string(id));
}

Status StoreImpl::ForEachId(const std::function<void(uint64_t id)>& fn) const {
  if (closed_.load(std::memory_order_acquire)) return Status::IOError("store is closed");
  std::vector<uint64_t> ids;  // one snapshot, then call fn (which may call Get)
  {
    const Snapshot view = table_.Read();
    ids.reserve(view.size());
    for (size_t slot = 0; slot < view.rows(); ++slot)
      if (view.live(slot)) ids.push_back(view.id(slot));
  }
  for (uint64_t id : ids) fn(id);
  return Status::Ok();
}

uint64_t StoreImpl::Size() const { return table_.Read().size(); }

// ---- close -------------------------------------------------------------------

Status StoreImpl::CloseLocked() {
  if (closed_.load(std::memory_order_relaxed)) return Status::Ok();
  Status s;
  if (pending_flush_ && !dead_) {
    pending_flush_ = false;
    s = wal_.Flush();
    if (!s.ok()) s = Fail(s);
  }
  wal_.Close();
  if (lock_fd_ >= 0) ::close(lock_fd_);  // releases the flock
  lock_fd_ = -1;
  closed_.store(true, std::memory_order_release);
  return s;
}

Status StoreImpl::Close() {
  StopCheckpointThread();                     // lets a running checkpoint finish
  std::lock_guard<std::mutex> ck(ckpt_mu_);  // and waits out a Checkpoint() call
  std::lock_guard<std::mutex> lk(mu_);
  return CloseLocked();
}

}  // namespace

Status Store::Open(const std::string& dir, const Options& opts, std::unique_ptr<Store>* out) {
  if (!out) return Status::InvalidArgument("out is null");
  if (dir.empty()) return Status::InvalidArgument("dir is empty");
  if (opts.dim == 0) return Status::InvalidArgument("dim must be > 0");
  if (opts.metric != Metric::kL2 && opts.metric != Metric::kInnerProduct)
    return Status::InvalidArgument("unknown metric");
  if (!(opts.compact_dead_fraction >= 0 && opts.compact_dead_fraction <= 1))
    return Status::InvalidArgument("compact_dead_fraction must be in [0, 1]");
  if (opts.hnsw_m == 1 || opts.hnsw_m > 1024) return Status::InvalidArgument("hnsw_m must be 0 (off) or 2..1024");
  if (opts.hnsw_m && opts.hnsw_ef_construction == 0)
    return Status::InvalidArgument("hnsw_ef_construction must be > 0");
  if (opts.wal_segment_bytes <= format::kSegmentHeaderSize)
    return Status::InvalidArgument("wal_segment_bytes must exceed the segment header");
  auto st = std::make_unique<StoreImpl>(dir, opts);
  Status s = st->Recover();
  if (!s.ok()) return s;  // ~StoreImpl releases the lock
  *out = std::move(st);
  return Status::Ok();
}

}  // namespace lodestone
