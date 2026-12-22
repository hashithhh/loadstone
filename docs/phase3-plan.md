# Phase 3: HNSW, what was built

Written 2026-12-13.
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

All packages done. 3.1a, 3.3a and 3.4a were finished in a cloud container:
`docs/measurements/3.4a-2026-12-14-cloud.md`,
`docs/measurements/d2-index-2026-12-14-cloud.md`, ADR-015 (Accepted),
ADR-014 (measured; 0.5 confirmed 2026-12-14).
