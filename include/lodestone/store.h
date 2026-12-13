// Public API of the Lodestone store.
//
// Ownership: the declarations in this header are the contract shared by the
// test harness, the kill test and the benchmarks. The implementation lives in
// src/ (store.cc, wal.cc, format.cc, io.cc, vector_table.h).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace lodestone {

// ---------------------------------------------------------------------------
// Status: errors are returned, never thrown across the API boundary.
// ---------------------------------------------------------------------------
class Status {
 public:
  enum class Code : uint8_t {
    kOk = 0,
    kNotFound,
    kInvalidArgument,  // wrong dim, NaN/Inf, bad options
    kCorruption,       // checksum or format failure the store refuses to repair
    kIOError,          // includes fsync failure, after which the store is dead
    kBusy,             // data dir LOCK held by another process
    kNotImplemented,
  };

  Status() = default;
  static Status Ok() { return {}; }
  static Status NotFound(std::string m = {}) { return {Code::kNotFound, std::move(m)}; }
  static Status InvalidArgument(std::string m) { return {Code::kInvalidArgument, std::move(m)}; }
  static Status Corruption(std::string m) { return {Code::kCorruption, std::move(m)}; }
  static Status IOError(std::string m) { return {Code::kIOError, std::move(m)}; }
  static Status Busy(std::string m) { return {Code::kBusy, std::move(m)}; }
  static Status NotImplemented(std::string m = {}) { return {Code::kNotImplemented, std::move(m)}; }

  bool ok() const { return code_ == Code::kOk; }
  Code code() const { return code_; }
  const std::string& message() const { return msg_; }
  std::string ToString() const;

 private:
  Status(Code c, std::string m) : code_(c), msg_(std::move(m)) {}
  Code code_ = Code::kOk;
  std::string msg_;
};

// ---------------------------------------------------------------------------
// Options fixed at store creation. Reopening with a different dim or metric
// must fail with InvalidArgument; it is never "best effort".
// ---------------------------------------------------------------------------
enum class Metric : uint8_t {
  kL2 = 1,            // squared Euclidean distance
  kInnerProduct = 2,  // distance = -dot(a, b); cosine = IP on normalised vectors
};

struct Options {
  uint32_t dim = 0;
  Metric metric = Metric::kL2;
  bool create_if_missing = true;
  uint64_t wal_segment_bytes = 64ull << 20;  // guess; needs an ADR before shipping
  // Checkpoint automatically once this many WAL bytes were written since the
  // last snapshot (0 = only on Checkpoint()). Bounds recovery time; ADR-011.
  uint64_t checkpoint_wal_bytes = 64ull << 20;
  // Compact the in-memory table automatically once dead slots (deleted or
  // replaced entries) are at least this fraction of all slots, and at least
  // compact_min_dead of them (0 = only on Compact()). Provisional; ADR-014.
  double compact_dead_fraction = 0.5;
  uint64_t compact_min_dead = 4096;
};

struct SearchParams {
  uint32_t ef = 64;  // ignored by the exact index; used by HNSW in phase 3
};

struct Hit {
  uint64_t id;
  float distance;
  friend bool operator==(const Hit&, const Hit&) = default;
};

// ---------------------------------------------------------------------------
// Store
//
// Threads: Insert, Remove, Checkpoint, Compact and Close may be called from any
// thread; they are serialised internally (one writer at a time). Search, Get,
// ForEachId and Size may run concurrently with them and with each other, and
// never wait for a writer: each call reads the store as of one published LSN,
// and an LSN is published only after its write is durable. The Store must not
// be destroyed while a call is running.
// ---------------------------------------------------------------------------
class Store {
 public:
  // Opens (and recovers) the store in `dir`. On success *out owns the store.
  static Status Open(const std::string& dir, const Options& opts, std::unique_ptr<Store>* out);

  virtual ~Store() = default;
  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  // Durable upsert. Returns OK only after the flush covering this write has
  // returned success. OK from Insert/Remove is the definition of "confirmed"
  // used by the kill test (D1).
  virtual Status Insert(uint64_t id, std::span<const float> vec, std::span<const uint8_t> meta) = 0;

  // Durable tombstone. Removing an absent id returns NotFound and writes nothing.
  virtual Status Remove(uint64_t id) = 0;

  // Exact (phase 1) or approximate (phase 3) top-k, nearest first.
  virtual Status Search(std::span<const float> query, uint32_t k, const SearchParams& params,
                        std::vector<Hit>* out) const = 0;

  // Point lookup. Needed by the kill-test checker to compare bytes.
  virtual Status Get(uint64_t id, std::vector<float>* vec, std::vector<uint8_t>* meta) const = 0;

  // Visits every live id. Needed by the checker to prove nothing was invented.
  virtual Status ForEachId(const std::function<void(uint64_t id)>& fn) const = 0;

  virtual uint64_t Size() const = 0;  // live entries

  virtual Status Checkpoint() = 0;

  // Rebuilds the in-memory table without dead slots (deleted or replaced
  // entries) and publishes it; readers on the old table finish undisturbed and
  // the old memory is freed when the last of them returns. In memory only: the
  // files are compacted by Checkpoint(), whose snapshot holds live entries only.
  virtual Status Compact() = 0;
  virtual Status Close() = 0;

 protected:
  Store() = default;
};

}  // namespace lodestone
