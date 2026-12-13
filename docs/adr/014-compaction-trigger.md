# ADR-014: Compact when half the slots are dead (phase 2.2)
**Status:** Accepted, provisional until 3.4a (2026-12-13)

**Decision.** Deletes and replacements only set a slot's `death` LSN. After a
confirmed write, if dead slots are at least `compact_dead_fraction` (default
0.5) of all slots and at least `compact_min_dead` (default 4096), the writer
rebuilds the table from its live slots into new chunks and a new id map, and
publishes it (ADR-013). `Compact()` does the same on request. The old table is
freed when its last reader returns.

Compaction is in memory only. On disk, the snapshot a checkpoint writes holds
live entries only, so a checkpoint already compacts the files.

**Why.**
- At 50% dead, memory is at most twice the live data, and each compaction
  copies at most as many slots as were killed since the last one, so the cost
  per write is O(1) amortised, as with vector doubling.
- The floor of 4096 dead slots stops tiny tables from compacting constantly.
- Phase 3 adds a second cost of dead slots: HNSW recall drops as tombstoned
  nodes accumulate. 3.4a measures recall at 10/30/50% deleted. If 50% hurts
  recall, this threshold comes down; that is why it is provisional.

**Consequences.**
- Compaction runs on the writer thread under the writer mutex: writes stall
  for one O(live) copy; reads do not stall.
- A crash during compaction loses nothing: no file changes.
