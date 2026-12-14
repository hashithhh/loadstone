# ADR-015: HNSW under one writer and concurrent readers (OD-4)
**Status:** Proposed (2026-12-13, draft for 2.1b). Close in 3.1a with a measurement.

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
