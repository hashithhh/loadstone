# Phase 3: HNSW — what was built, and the concepts to own

Written 2026-12-13. Tracker: Obsidian "Lodestone - Master Progress", Phase 3.
Branch `phase3-hnsw`, stacked on `phase2-concurrency` (PR 1).

## Design in one paragraph

The graph's nodes are the `VectorTable`'s slots, so search never touches the
id map. Each node has a level drawn as `floor(-ln(U) · mL)` with
`mL = 1/ln(M)`; layer 0 holds up to `2M` neighbours, every layer above up to
`M` (Malkov & Yashunin, arXiv:1603.09320, Algorithms 1–5, checked against the
paper). Neighbour lists are fixed-capacity arrays of `std::atomic<uint32_t>`
in chunks that never move, so the single writer rewrites them in place and
readers never wait (ADR-015 option 3). The writer inserts a node into the
graph after its slot is written and before the LSN is published, so a reader
at that LSN can find it. Deleted and replaced slots stay in the graph as
routing points; a reader's snapshot decides what may be returned. Compaction
and checkpoints rebuild lists that named dead nodes (one hop of repair) and
renumber nodes the way the snapshot numbers entries, so the checkpoint can
write `index/<lsn>.hnsw` and recovery can load it instead of rebuilding
(ADR-017). Distances use an AVX2+FMA kernel picked at runtime (ADR-018).

## Packages (one commit each)

| Item | What | Where |
|---|---|---|
| 3.1 | Graph build: levels, `M`, `ef_construction`, heuristic selection | `src/hnsw.h` (`Insert`, `Select`, `Link`) |
| 3.1a | OD-4 closed: ADR-015 Accepted with the concurrent-writer measurement | `docs/adr/015-hnsw-concurrency.md` |
| 3.1b | OD-2 closed from the SIFT1M sweep | `docs/adr/016-hnsw-parameters.md` |
| 3.2 | Search with `ef`; `SearchParams::exact` keeps the brute-force scan | `HnswGraph::Search`, `HnswTopK`, `Store::Search` |
| 3.2a | OD-9 closed: AVX2+FMA with scalar fallback, measured | `src/distance.cc`, `docs/adr/018-simd-distance.md` |
| 3.3 | Index file at checkpoint, load or rebuild at open | `src/format.cc` (`EncodeIndex`), `src/store.cc` (`OpenIndex`) |
| 3.3a | File keyed by LSN; load only if it matches; times in D2 | `docs/measurements/d2-index-*.md` |
| 3.4 | Recall vs the exact index, D4 | `tools/bench/hnsw_bench.cc`, `docs/measurements/d4-*.md` |
| 3.4a | Recall at 10/30/50% deleted, ADR-014 threshold | same |

## Status (2026-12-14)

All packages done. 3.1a, 3.3a and 3.4a were finished in a cloud container
while the laptop was away:
`docs/measurements/3.4a-2026-12-14-cloud.md`,
`docs/measurements/d2-index-2026-12-14-cloud.md`, ADR-015 (Accepted),
ADR-014 (measured; threshold choice open).

## Concepts to own

1. **Why HNSW is a skip list of graphs.** Each element's top layer is drawn
   from an exponential distribution; with `mL = 1/ln(M)`, P(level ≥ 1) = 1/M,
   which is a skip list with p = 1/M. Upper layers are sparse long-range
   links for the "zoom-in" phase; layer 0 holds everyone.
2. **Greedy routing and why layers make it logarithmic.** A flat NSW search
   spends hops climbing out of low-degree regions. Starting on a sparse top
   layer and descending keeps the number of hops per layer bounded.
3. **SEARCH-LAYER (Alg. 2).** Two priority queues: candidates (nearest first)
   and results W (farthest first, size `ef`). Stop when the nearest unexpanded
   candidate is farther than the farthest result. `ef` is the recall/latency
   knob at query time; `ef_construction` is the same knob at build time.
4. **`M`, `Mmax`, `Mmax0 = 2M`.** A new node gets `M` links; a node may
   accumulate up to `Mmax0` on layer 0 from back-links, then is shrunk with the
   same selection rule. The paper shows `Mmax0 = M` costs a lot at high recall.
5. **The neighbour-selection heuristic (Alg. 4).** Keep a candidate only if no
   already-chosen neighbour is closer to it than the base is: links point in
   diverse directions (a relative-neighbourhood-graph subgraph), which keeps
   clusters connected. Know why the strict reading isolates exact duplicates
   and what the churn test measured (0.960 vs 0.999).
6. **Recall@10, and checking the checker.** Recall is |HNSW top-10 ∩ exact
   top-10| / 10. Before trusting the exact index as ground truth it was
   compared with SIFT1M's published ground truth: every top-10 agrees, 56 of
   10,000 only up to ties at equal distance. Ties are why "same order" is the
   wrong test.
7. **Deletes in HNSW.** Tombstoned nodes keep routing; filtering them out of W
   means the search must walk past more nodes to fill `ef`, so latency rises
   and recall can fall as the dead fraction grows. That is why ADR-014's
   threshold waited for 3.4a.
8. **Repairing a graph without a rebuild.** For each list that named a dropped
   node, keep every surviving neighbour and refill only the freed places from
   the dropped node's kept neighbours (selection test first, then nearest).
   One hop, as in FreshDiskANN's delete consolidation. Compaction and the
   index file share it. Know why the first version (re-run the selection over
   the whole list) thinned the graph: a build keeps back-links beyond what the
   heuristic would choose, and ~88% of lists lose a neighbour at 10% deleted
   (3.4a, 2026-12-14). Know what two hops would buy and cost.
9. **Readers that never wait on a mutating graph.** Fixed-capacity lists of
   atomics; the writer stores entries then the count with release, readers load
   with acquire. A reader may see a list mid-rewrite, a mix of old and new
   neighbours, but every id it can see names a fully written node, so only the
   route changes. Compare per-node locks (hnswlib) and copy-on-write lists
   with epoch reclamation, and say what each costs.
10. **Publication order.** Slot written, then graph insert, then `visible = L`.
    Reversing the last two would let a reader at L miss a confirmed vector.
11. **Snapshot semantics over an approximate index.** The graph may contain
    nodes born after the reader's LSN or already dead; they can route but the
    reader's `birth ≤ V < death` test decides what is returned. The exact scan
    is still there (`exact = true`) for checks that need every live id.
12. **Derived data vs data.** A corrupt WAL record mid-log refuses to start
    (ADR-008); a corrupt index file means rebuild (ADR-017). Keying the file by
    LSN and node count stops a stale graph being attached to the wrong vectors.
13. **Why the scalar loop did not vectorise.** Float addition is not
    associative, so without `-ffast-math` the compiler must keep the sum in
    order: one lane. AVX2+FMA with two accumulators changes the summation order,
    so distances differ in the last bits; one process uses one kernel so the
    exact scan, HNSW and the kill-test checkers agree. Runtime dispatch with
    `__builtin_cpu_supports` keeps the binary portable.
14. **Benchmark hygiene and honest wording.** Single-threaded search, warm-up,
    p50/p95 over 10k queries, median of 3 runs, platform printed, governor and
    AC noted. ADR-004: report recall at a latency, never "faster than".
15. **Visited sets.** A per-thread array stamped with a generation number avoids
    clearing O(n) memory per query.
