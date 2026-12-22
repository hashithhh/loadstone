# Lodestone: full details

The short version is in the [README](../README.md).

A vector store written from scratch in C++: write-ahead log, crash recovery,
and HNSW search. No RocksDB, hnswlib or FAISS underneath; those are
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
[docs/measurements/d1-d2-2026-12-13.md](measurements/d1-d2-2026-12-13.md).

## Concurrent reads (D3)

One writer, many readers that never take the writer's lock. Each read sees the
store exactly as of one durable LSN. In the kill test, 4 reader threads
re-checked **7.5 million reads** against the expected bytes while the store was
killed (100 SIGKILL and 100 power-loss trials): **0 torn reads**. A broken build
that publishes a vector before writing it passes those value checks but fails
under ThreadSanitizer (8/10 trials), so CI runs both. Details:
[docs/measurements/d3-2026-12-13.md](measurements/d3-2026-12-13.md).

## HNSW search (D4)

**Recall@10 = 0.963 at ef 64 on SIFT1M** (M 16, ef_construction 200), p50
188 µs on one thread of a Ryzen 7 7735HS laptop. The graph is built from the
paper (Malkov & Yashunin), not from hnswlib. Readers never wait for the
writer: neighbour lists are fixed-size arrays of atomics (ADR-015), and under
a concurrent writer inserting 500k vectors no search pass scored below the
quiesced graph. After deleting 10/30/50% and compacting, recall at ef 64 is
0.963/0.964/0.964, within 0.002 to 0.007 of a graph rebuilt from scratch over
the survivors. With the index file saved at checkpoint, a 100k store opens in
0.16 s instead of 56 s of graph rebuild (cloud VM numbers). Details:
[d4](measurements/d4-2026-12-14.md),
[3.4a](measurements/3.4a-2026-12-14-cloud.md),
[D2 with the index](measurements/d2-index-2026-12-14-cloud.md).

## Against hnswlib and FAISS (D5, D5b)

**On a laptop, Lodestone is about level with hnswlib.** On SIFT1M at recall@10 = 0.95 its median p95 is
168.7 µs against 167.8 µs (1.005x), down from 205.1 µs (1.222x) before the two changes in
[ADR-022](adr/022-hnsw-search-memory.md): fetching fresh neighbours' vectors early, and checking once,
not per row, that nothing has been deleted. At recall 0.90 the ratio is 1.06x and at 0.99 it is 1.12x.
Old and new code return the same bytes for all 600,000 compared results.

What limits this result: one laptop, five interleaved rounds, one thread, `M` 16 and `ef_construction` 200;
hnswlib's p95 ranged from 146 to 223 µs between rounds; hnswlib ran its own default AVX kernel and Lodestone
its AVX2/FMA one; and the store held no deleted or replaced rows. After a delete or a replacement, until the
next compaction, the per-row check returns. In the exploratory trials that path was about 11% slower.
Method, all rounds and raw files: [D5b](measurements/d5b-laptop.md).

**The earlier cloud comparison (D5) used the old code** and also measured FAISS. There Lodestone's p95 was
1.57x hnswlib's and 1.56x FAISS's (p50: 1.60x and 1.48x), and 1.15x to 1.62x across recall 0.90 to 0.99, on a
4-vCPU cloud VM with run-to-run noise around ±15%. It has not been repeated with the new code. Building the
index took 1.23x hnswlib's time, and peak memory during a checkpoint is about twice the data. Details:
[D5](measurements/d5-2026-12-14-cloud.md).

## Inside Nexus (D6)

Lodestone runs as an optional vector backend in
[Nexus](https://github.com/hashithhh/nexus) (`VECTOR_BACKEND=lodestone`),
beside pgvector, which stays the default. Postgres stays the system of record;
Lodestone holds a derived copy and every hit is re-checked against Postgres.
**D6 is an integration result, not a benchmark** (ADR-021): on 405 chunks of
real Markdown with Nexus's hash embeddings, both backends return the exact
scan's results (recall@10 1.000 pgvector, 0.997 Lodestone) and Lodestone's path
costs about 2 ms more per call because it makes two round trips. No comparison
of the two may be drawn from that. Details:
[docs/measurements/d6-2026-12-14-cloud.md](measurements/d6-2026-12-14-cloud.md).

## Network API

`lodestone_server` serves one store over HTTP/1.1 + JSON; a `200` on a write
means the write is durable, exactly as `OK` does in the library. Protocol:
[docs/api.md](api.md) (ADR-019). Python client, standard library only:
`clients/python/lodestone_client.py`. No authentication or TLS; it binds to
127.0.0.1 by default.

```bash
build/release/server/lodestone_server --dir /var/lib/lodestone --dim 384 --metric ip
```

> **Status:** phases 1 to 5 done (storage, WAL, crash recovery, concurrent
> readers, compaction, HNSW, network API, benchmarks, Nexus integration).
> D6 is integration only (ADR-021); a real D6 needs real embeddings and a
> larger corpus.

## Build and test

```bash
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
```

Presets: `debug`, `release`, `bench` (D5, with the baselines), `asan`, `tsan`, `killtest` (test points on),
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
| `src/hnsw.h` | HNSW graph: build, search, compaction repair |
| `tools/bench/hnsw_bench.cc` | SIFT1M recall/latency, deletes, concurrent writer |
| `tests/` | Unit tests, including torn-record and bit-flip recovery tests |
| `tools/killtest/` | Kill-test runner and the child process it kills |
| `tools/bench/bench_fsync.cc` | fsync / fdatasync / group-commit cost, for the flush-policy ADR |
| `scripts/d2-recovery.sh` | D2: recovery time by WAL size |
| `scripts/d2-index.sh` | D2: open time with the index file vs rebuilding it |
| `server/` | HTTP server (`http_api.cc` maps requests to `Store` calls) |
| `clients/python/` | Python client and its end-to-end test |
| `tools/bench/ann_bench.cc` | D5: Lodestone vs hnswlib vs FAISS, one system per process |
| `scripts/baselines-setup.sh`, `d5-bench.sh`, `d5-report.py` | Build the pinned baselines, run D5, aggregate it |
| `docs/adr/` | Decisions |

## License

Apache-2.0
