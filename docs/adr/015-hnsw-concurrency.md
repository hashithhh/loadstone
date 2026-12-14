# ADR-015: HNSW under one writer and concurrent readers (OD-4)
**Status:** Accepted (2026-12-14, 3.1a): option 3, with the measurement below. Proposed 2026-12-13.

**Constraint from phase 2.** Reads never wait for the writer and see one LSN
(ADR-013). The graph must not bring back a global lock "for now".

**Options.**
1. **Per-node locks** (hnswlib). Each node's neighbour list has a spinlock;
   readers lock briefly to copy it, the writer locks to rewrite it. Proven, but
   readers can wait microseconds on the writer, which breaks "never wait" as
   ADR-013 states it.
2. **Copy-on-write lists with epochs.** The writer builds a new neighbour list
   and swaps a pointer; old lists are freed after every reader has left the
   epoch. Readers never wait. Reclamation is the hard, bug-prone part, and
   every insert allocates.
3. **Fixed-capacity lists with atomic entries (single writer).** Each node has
   room for `M_max` neighbours stored as `std::atomic<uint32_t>` plus an atomic
   count, in chunks that never move, like the slots. The writer rewrites entries
   in place; a reader may see a list halfway through a rewrite, i.e. a mix of
   old and new neighbours. Every entry is still a valid node id, so the only
   effect is a slightly different route through the graph, not a wrong or torn
   result. Results are filtered by `birth <= V < death` as today.

**Leaning: option 3.** It needs no locks and no reclamation, and it fits the
single writer we already have. Its cost is that search over a list mid-rewrite
is not reproducible, so recall at the same `ef` can vary slightly between runs.

**What 3.1 must measure before accepting.**
- Recall@10 at a fixed `ef` with concurrent inserts vs a quiesced build: the
  gap must be within run-to-run noise.
- Read p95 latency with and without a concurrent writer.
- TSan clean, with the D3 checks extended to HNSW results.

**Measurement (3.1a, 2026-12-14, cloud container, not the dev laptop).**
`lodestone_hnsw_bench concurrent`: SIFT1M, first 500k built and quiesced,
then one writer inserts the other 500k while one reader thread runs full
passes of the 10,000 queries with a filter admitting only the first 500k (so
the right answers never change). M 16, efc 200, ef 64; writer and reader
pinned to 2 vCPUs of an Intel Xeon @ 2.10 GHz VM. Raw:
`docs/measurements/raw/adr015-concurrent-cloud.txt`.

| phase | passes | recall@10 (min..max) | p50 µs | p95 µs |
|---|---|---|---|---|
| quiesced, 500k nodes | 3 | 0.9730..0.9730 | 240 | 395 |
| during 500k inserts | 103 | 0.9731..0.9862 | 312 | 555 |
| after, 1M nodes (same filter) | 3 | 0.9864..0.9864 | 442 | 673 |

- **Recall.** "Within run-to-run noise of a quiesced build" cannot be read
  literally, because the graph a pass searches grows during the pass. The
  test that can be made: no pass under writes scored below the quiesced
  graph it started from (min 0.9731 vs 0.9730), and every pass fell between
  the before and after quiesced values. A half-rewritten list never cost
  recall that showed up at this resolution.
- **Latency.** p95 rises from 395 to 555 µs (+40%) while the writer runs on
  the neighbouring core: shared cache and memory bandwidth, and a larger
  graph mid-run. Readers never wait on a lock; they compete for hardware.
- **TSan.** The D3 kill test's readers search through the graph (default
  `SearchParams`, so HNSW) while the writer inserts; the TSan build reports
  no race in CI and in the cloud run, and the publish-before-write mutant is
  caught.
