// D2: recovery time by log size.
//
//   lodestone_recovery_bench load <dir> <n> [dim=128]
//     Inserts ids 1..n (each confirmed, no checkpoint), then _exit()s without
//     Close, so the next open sees a crash-like WAL of n records.
//   lodestone_recovery_bench load-ckpt <dir> <n> [dim=128]
//     Same, but checkpoints after the last insert, so the next open loads a
//     snapshot and index/<lsn>.hnsw instead of replaying (phase 3.3a).
//   lodestone_recovery_bench open <dir> [dim=128]
//     Times Store::Open (= recovery) and prints
//     "<ms> <size> <index loaded 0|1> <nodes rebuilt> <nodes replayed> <index ms>".
//
// scripts/d2-recovery.sh drives both over a sweep of n.
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "lodestone/store.h"
#include "payload.h"

using namespace lodestone;

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s load <dir> <n> [dim] | open <dir> [dim]\n", argv[0]);
    return 64;
  }
  const std::string mode = argv[1];
  Options opts;
  const bool load = mode == "load" || mode == "load-ckpt";
  const int dim_arg = load ? 4 : 3;
  opts.checkpoint_wal_bytes = 0;  // D2 measures raw replay of the whole log
  opts.dim = argc > dim_arg ? static_cast<uint32_t>(std::strtoul(argv[dim_arg], nullptr, 10)) : 128;

  auto t0 = std::chrono::steady_clock::now();
  std::unique_ptr<Store> st;
  Status s = Store::Open(argv[2], opts, &st);
  double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  if (!s.ok()) {
    std::fprintf(stderr, "open: %s\n", s.ToString().c_str());
    return 2;
  }
  if (mode == "open") {
    const IndexStats is = st->OpenIndexStats();
    std::printf("%.3f %llu %d %llu %llu %.3f\n", ms, static_cast<unsigned long long>(st->Size()),
                is.loaded_from_file ? 1 : 0, static_cast<unsigned long long>(is.nodes_rebuilt),
                static_cast<unsigned long long>(is.nodes_replayed), is.loaded_from_file ? is.load_ms : is.rebuild_ms);
    if (!is.rejected.empty()) std::fprintf(stderr, "index rejected: %s\n", is.rejected.c_str());
    return 0;
  }
  if (!load) {
    std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
    return 64;
  }
  const uint64_t n = std::strtoull(argv[3], nullptr, 10);
  for (uint64_t id = 1; id <= n; ++id) {
    auto p = testing::MakePayload(7, id, opts.dim);
    Status w = st->Insert(id, p.vec, p.meta);
    if (!w.ok()) {
      std::fprintf(stderr, "insert %llu: %s\n", static_cast<unsigned long long>(id), w.ToString().c_str());
      return 3;
    }
  }
  if (mode == "load-ckpt") {
    Status c = st->Checkpoint();
    if (!c.ok()) {
      std::fprintf(stderr, "checkpoint: %s\n", c.ToString().c_str());
      return 3;
    }
  }
  std::fflush(stdout);
  ::_exit(0);  // no Close(): leave the WAL as a crash would
}
