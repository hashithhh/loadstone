# ADR-013: One writer, snapshot reads that never wait for it (phase 2.1)
**Status:** Accepted (2026-12-13)

**Decision.** Writes stay serialised by one mutex. Reads (`Search`, `Get`,
`ForEachId`, `Size`) take no lock shared with the writer. Each read sees the
table exactly as of one LSN, the last one the writer published, and the writer
publishes an LSN only after the `fdatasync` covering it returned.

Mechanism (`src/vector_table.h`):
- Slots live in chunks that never move (chunk *k* holds 2^k x 1024 slots). A
  slot is written once before publication and never rewritten, except its
  atomic `death` LSN.
- Each slot has `birth` (LSN that wrote it) and `death` (LSN that deleted or
  replaced it). An upsert appends a new slot whose `prev` points at the old one.
- The writer finishes all of a write's memory changes, then stores
  `visible = L` with `memory_order_release`. A reader loads `visible` once with
  acquire; a slot is live for it iff `birth <= V < death`.
- The id map (open addressing, atomic entries, one writer) points at the newest
  slot; `Get` walks `prev` back to the slot that existed at V.
- Growing the map or compacting builds a new `Version` and swaps a
  `std::atomic<std::shared_ptr>`; readers keep the version they loaded alive.

**Why.**
- Phase 1 readers took the store mutex, which the writer holds across
  `fdatasync` (~1 ms, ADR-010), so every read could wait a full disk flush.
- A version check per slot costs one compare and one relaxed atomic load.
  Copy-on-write of the whole table per write would cost O(n) per write.
- A reader-writer lock fails 2.1 as written (writes block reads).
- Snapshot reads are stronger than "no torn reads": an upsert is never seen as
  both or neither of its slots. The stress test checks exactly that, and a
  naive scan that only checks a live flag fails it (575 violations in 1.5 s).

**What "never wait" means precisely.** Readers never take the writer mutex and
never wait on I/O. Loading the current `Version` goes through libstdc++'s
`atomic<shared_ptr>`, which is not lock-free: it spins on a bit in the pointer
for a few instructions while a refcount changes. A writer preempted inside that
window would make readers spin. This happens only when the map grows or the
table is compacted, which is rare.

**Consequences.**
- Dead slots keep their memory until compaction (ADR-014).
- A Snapshot pins a whole Version: a slow reader delays freeing the memory of a
  compacted table, never the writer.
- `Size()` is read without a lock and may be a few writes newer than the LSN
  of a `Search` running at the same moment.
- The Store must outlive every call into it; `Close()` is safe while readers run.
- Phase 3 (HNSW) must keep the same contract: ADR-015.
