# Lodestone

A vector store written from scratch in C++: write-ahead log, crash recovery,
and (later) HNSW search. No RocksDB, hnswlib or FAISS underneath; those are
the baselines it is measured against.

## Kill-test result

**0 confirmed writes lost and 0 corrupt records in 100 power-loss trials
(57,605 confirmed operations checked), and in 100 SIGKILL trials (20,023).**

- *Power loss* runs the store on [LazyFS](https://github.com/dsrhaslab/lazyfs),
  which drops every byte that was not fsynced when the process is killed. A
  plain SIGKILL cannot see a missing fsync, because the kernel page cache
  survives a process kill.
- *The test can fail.* Two deliberately broken builds run through the same
  harness and both fail: one that never fsyncs (99/100 trials failed) and one
  that acknowledges a write before flushing it (23/100 failed, 19 of 21 when
  killed right after an ack).
- *Kills are aimed*, not only random: right after an acknowledgement, and at
  8 named points inside the WAL write path and the checkpoint (after the
  snapshot fsync, after the MANIFEST rename but before the directory fsync, and
  so on).
- *What 0/100 means:* the per-trial failure rate is below about 3% at 95%
  confidence. It is evidence, not a proof.
- *Recovery time* grows linearly with the log: 137 ms for 100,000 records
  (56 MB of WAL), warm cache. The store checkpoints every 64 MiB of WAL to
  bound it.

Full numbers, per-stratum counts and the platform:
[docs/measurements/d1-d2-2026-12-13.md](docs/measurements/d1-d2-2026-12-13.md).

## Concurrent reads (D3)

One writer, many readers that never take the writer's lock. Each read sees the
store exactly as of one durable LSN. In the kill test, 4 reader threads
re-checked **7.5 million reads** against the expected bytes while the store was
killed (100 SIGKILL and 100 power-loss trials): **0 torn reads**. A broken build
that publishes a vector before writing it passes those value checks but fails
under ThreadSanitizer (8/10 trials), so CI runs both. Details:
[docs/measurements/d3-2026-12-13.md](docs/measurements/d3-2026-12-13.md).

> **Status:** phase 1 (storage, WAL, crash recovery, exact search) and phase 2
> (concurrent readers, compaction, background checkpoint) done. Next: HNSW
> (phase 3). Expect Lodestone to
> be slower than hnswlib and FAISS; it will never claim otherwise.

## Build and test

```bash
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
```

Presets: `debug`, `release`, `asan`, `tsan`, `killtest` (test points on),
`mutant-skip-fsync`, `mutant-ack-before-flush` (deliberately broken, for the
mutation check only).

## Kill test

```bash
scripts/killtest.sh 100            # SIGKILL at random times and at named test points
scripts/killtest-powerloss.sh 100  # power loss on LazyFS + the mutation check
```

A confirmed write is one whose `Insert`/`Remove` returned OK, which happens
only after the flush covering it returned. The harness records acks in its own
process and checks after every recovery that each confirmed write survived
byte for byte, each confirmed delete stayed deleted, and nothing was invented.

## Layout

| Path | What |
|---|---|
| `include/lodestone/store.h` | Public API |
| `src/store.cc`, `wal.cc`, `format.cc`, `io.cc` | Store, WAL, on-disk format, file I/O helpers |
| `src/crc32c.cc` | CRC32C (Castagnoli) |
| `include/lodestone/exact_index.h` | Brute-force top-k, the ground truth for HNSW recall |
| `tests/` | Unit tests, including torn-record and bit-flip recovery tests |
| `tools/killtest/` | Kill-test runner and the child process it kills |
| `tools/bench/bench_fsync.cc` | fsync / fdatasync / group-commit cost, for the flush-policy ADR |
| `scripts/d2-recovery.sh` | D2: recovery time by WAL size |
| `docs/adr/` | Decisions |

## License

Apache-2.0
