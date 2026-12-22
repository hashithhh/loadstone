# Phase 4: API and benchmarks, what was built

Written 2026-12-14 (items 4.1 to 4.4, result D5). Branch `phase4-api-bench`, stacked on
`phase3-hnsw` (PR 2), which is stacked on `phase2-concurrency` (PR 1).

Done entirely in a cloud container. Every
latency in this phase was taken on a 4-vCPU cloud VM and is labelled so; it is
not comparable to the laptop's D4 numbers.

## Scope, from the tracker (not invented here)

| Item | Tracker text | What was built | Where |
|---|---|---|---|
| 4.1 | Network API (single protocol, documented) | `lodestone_server`: HTTP/1.1 + JSON over `Store`; stdlib-only Python client | `server/`, `clients/python/`, `docs/api.md` |
| 4.1a | Close OD-5 protocol → ADR | ADR-019 Accepted | `docs/adr/019-network-protocol.md` |
| 4.2 | Benchmark harness on a standard dataset: recall@k, p50/p95 latency, build time, memory | `lodestone_ann_bench`, one system per process | `tools/bench/ann_bench.cc` |
| 4.2a | Curves over `ef`, single-threaded, ≥3 runs, hardware + compiler flags + library versions printed | 12 `ef` values, 3 runs per system, interleaved; `platform.txt` per run set | `scripts/d5-bench.sh`, `scripts/d5-report.py` |
| 4.3 | Baselines: hnswlib and FAISS, same hardware, method stated · D5 | hnswlib v0.9.0 and FAISS v1.16.1 built from pinned tags | `scripts/baselines-setup.sh` |
| 4.4 | Published results with the gap stated, never a "faster than" claim | README section + measurement file | `docs/measurements/d5-2026-12-14-cloud.md` |

D6 (pgvector on Nexus's corpus) is **phase 5**, not phase 4, and was not
touched. Phase 5 needs Nexus running real embeddings and OD-11 closed first.

## Design in one paragraph

The server is a thin translation layer: each request is one `Store` call, a
`200` on a write means the covering `fdatasync` returned, exactly as `OK` does
in the library, and concurrent writers queue behind the store's single writer.
Networking and JSON live in the `server/` target only, so ADR-001 still holds
for the library. The benchmark runs every system in its own process (clean
peak RSS and build time), single-threaded for build and search, with the same
`M = 16` and `ef_construction = 200`, ids 0..n-1, recall@10 against SIFT1M's
published ground truth, 200 warm-up queries and then 10,000 queries timed one
by one. Lodestone is measured through the public `Store` API after durable
inserts, a checkpoint and a reopen from the index file (what a restarted
server would serve); an index-only Lodestone row is a cross-check. D5 is read
off the median curves at recall 0.90, 0.95 and 0.99 by linear interpolation
between the bracketing `ef` points.

## Fairness decisions, stated with the result

1. **Same SIMD level for everyone: AVX2 + FMA, no AVX-512.** The cloud CPU has
   AVX-512. hnswlib picks its kernel at compile time, so its translation unit
   is built with `-mavx2 -mfma` (it reports "SIMD AVX"); FAISS is built with
   `FAISS_OPT_LEVEL=avx2`; Lodestone's runtime dispatch picks AVX2+FMA
   (ADR-018). Letting the baselines use AVX-512 would measure the instruction
   set, not the code.
2. **One thread.** `omp_set_num_threads(1)` before anything touches FAISS, so
   its `add` and `search` are single-threaded too.
3. **Batch of one.** Every system answers one query per call, timed alone.
   FAISS is built for batches, so a batched row (all 10k queries in one call,
   still one thread) is reported next to it. They came out within noise of
   each other, so FAISS's per-call setup is not what the ratio measures.
4. **Build time is not like for like.** Lodestone's row includes one
   `fdatasync` per insert and the automatic checkpoints (ADR-010, ADR-011);
   the baselines have no WAL. The index-only Lodestone row is the comparable
   build number.
5. **Optimisation flags.** `bench` preset: `Release` (`-O3 -DNDEBUG`) for
   Lodestone and the hnswlib TU; FAISS's own `Release`.

## Status (2026-12-14)

All four items done in the cloud. **D5: at recall@10 0.95, Lodestone's p95 is
1.57x hnswlib's and 1.56x FAISS's** (1.15x to 1.62x across recall 0.90 to
0.99); kill threshold (> 10x) not tripped. Index-only build 1.23x hnswlib.
Gap cause not pinned down: memory-bound (none at 200k vectors), and a
prefetch experiment did not close it. Full write-up:
`docs/measurements/d5-2026-12-14-cloud.md`.

## Packages (one commit each, or close)

| Commit | What |
|---|---|
| 4.1–4.3 code | server, Python client, server tests, bench, baseline setup, SIFT converter |
| 4.1a, 4.2 docs | `docs/api.md`, ADR-019, report script |
| 4.3/4.4 | D5 measurement file, README results section |

## Open after this phase

- ADR-010 group commit: closed 2026-12-14, one flush per write kept.
- ADR-014 compaction threshold: closed 2026-12-14, 0.5 kept.
- Laptop re-run of D5 for laptop latencies, if wanted for the write-up.
- Checkpoint memory peak: the checkpoint encodes the whole snapshot and index in
  memory before writing them (`RunCheckpoint`), which sets peak RSS.
  Stream the snapshot instead of building it in memory. Not done here; it changes the checkpoint path the kill tests
  cover, so it belongs in its own change with the power-loss run repeated.
