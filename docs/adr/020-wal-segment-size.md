# ADR-020: WAL segment size 64 MiB, equal to the checkpoint trigger
**Status:** Accepted (2026-12-14). Chosen by reasoning, not by a sweep; see "Revisit if".

**Decision.** `Options::wal_segment_bytes` defaults to 64 MiB. A segment rolls
before a record would cross it (`LogLocked` in `src/store.cc`), so a segment
can exceed this only by holding a single record larger than it.

**Why this value.**
- **It matches the checkpoint trigger (ADR-011, also 64 MiB).** A checkpoint
  rolls the WAL and deletes every segment wholly before its LSN, so with equal
  sizes steady state is one or two live segments. A much smaller segment only
  adds files and directory fsyncs at each roll; a much larger one would keep
  WAL bytes the checkpoint has already made redundant.
- **Recovery cost is set by the checkpoint trigger, not the segment size.**
  Replay reads every segment after the snapshot, whatever their size
  (D2: ~2.5 ms/MB warm for the log itself; ~1 minute of graph inserts for a
  full 64 MiB since phase 3, flagged on ADR-011).
- **Rolls are rare.** One roll (create, header write, fsync, directory fsync)
  per ~120k records at SIFT's ~550 bytes per record: noise next to one
  fdatasync per write (ADR-010).
- **ADR-008 checks are per segment.** Only a bad record at the very end of the
  last segment counts as a torn tail. Segment size does not change that rule.

**Not measured.** No sweep of segment size was run; nothing in D1 to D5
depended on it (the kill tests do cover segment rolls, stratum
`wal.after_roll`).

**Revisit if.** ADR-011's trigger changes (keep them equal unless a reason
appears), group commit arrives (ADR-010), or preallocated segments are adopted
(then the size is also the preallocation unit and wants measuring).
