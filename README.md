# Lodestone

A vector store written from scratch in C++: write-ahead log, crash recovery,
and (later) HNSW search. No RocksDB, hnswlib or FAISS underneath; those are
the baselines it is measured against.

> **Status:** phase 1 (storage, WAL, crash recovery) in progress. The kill-test
> result will lead this README once it exists.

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
| `src/store.cc` | WAL, recovery, checkpoint, VectorTable |
| `src/crc32c.cc` | CRC32C (Castagnoli) |
| `include/lodestone/exact_index.h` | Brute-force top-k, the ground truth for HNSW recall |
| `tests/` | Unit tests, including torn-record and bit-flip recovery tests |
| `tools/killtest/` | Kill-test runner and the child process it kills |
| `tools/bench/bench_fsync.cc` | fsync / fdatasync / group-commit cost, for the flush-policy ADR |
| `scripts/d2-recovery.sh` | D2: recovery time by WAL size |
| `docs/adr/` | Decisions |

## License

Apache-2.0
