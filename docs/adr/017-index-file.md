# ADR-017: The HNSW index file is derived data; a bad one means rebuild (3.3)
**Status:** Accepted (2026-12-13)

**Decision.** Each checkpoint writes `index/<lsn>.hnsw` next to
`snap/<lsn>.vec`: the graph over exactly the snapshot's live entries, node *i*
being snapshot entry *i*. It is written like the snapshot (temp, fsync,
rename, fsync dir), after the snapshot and before the MANIFEST that names it,
and the old one is deleted with the old snapshot. The MANIFEST does not name
it. Recovery loads it only if all of these hold, and otherwise rebuilds the
graph by inserting the snapshot's entries one by one:

- the file's CRC32C and layout check out;
- its LSN equals the MANIFEST's snapshot LSN (3.3a);
- its node count equals the snapshot's entry count;
- it was built with the same `M` and `ef_construction` as the store is opened with;
- every neighbour id is in range and on a layer its node reaches.

The WAL tail after the snapshot is then replayed through the normal insert
path, which adds those nodes to the graph. `Store::OpenIndexStats()` says
which path was taken and why a file was rejected.

**Why.**
- The graph is a function of the vectors (ADR-002: the store is the truth,
  the index is derived). Losing it costs time, never data, so damage is not a
  reason to refuse to start. Contrast ADR-008, where a corrupt WAL record in
  the middle of the log *is* refused, because there the bytes are the data.
- Keying the file by LSN and checking the count means a stale file (from an
  older snapshot, or a crash between writing it and the MANIFEST) cannot be
  attached to the wrong vectors.
- Not naming it in the MANIFEST keeps the MANIFEST format unchanged and keeps
  "is the index there?" out of the commit protocol: a crash before its rename
  just means one rebuild.

**How the graph in the file is made.** The checkpoint serialises the graph
from the same pinned reader view it serialises the snapshot from, while the
writer keeps inserting. Nodes that are dead at the checkpoint LSN, or were
inserted after it, are dropped; a list that named one is rebuilt from its
surviving neighbours, all kept, with the freed places refilled from the
dropped nodes' kept neighbours (one hop): first by the paper's selection test
seeded with the survivors, then nearest-first up to the list's old length.
(Until 2026-12-14 the whole list was re-selected, which re-pruned the
back-links a build keeps and cost 0.013 recall at 10% deleted; 3.4a.) Compaction
uses the same routine (`HnswGraph::Consolidate`), so "load a checkpointed
graph" and "compact the graph" are the same code path and the same test.

**Consequences.**
- Recovery time now depends on whether the file was usable: a rebuild inserts
  every vector (minutes at 1M), a load is a read plus a copy. Both are in the
  D2 measurement.
- A checkpoint now also writes the graph: for SIFT1M at M = 16 that is about
  1M × (1 + 32) × 4 bytes ≈ 132 MB on layer 0 plus a few MB above.
- The graph after a reopen is the consolidated one, not the one in memory
  before the crash; recall is measured on both in the tests.
