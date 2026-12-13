# ADR-011: Checkpoint automatically every 64 MiB of WAL (OD-6)
**Status:** Accepted (2026-12-13)

**Decision.** After a confirmed write is applied, the store checkpoints if the
WAL written since the last snapshot reaches `Options::checkpoint_wal_bytes`
(default 64 MiB, equal to one WAL segment). `0` disables it; `Checkpoint()`
still works by hand.

**Why.** D2 ([d1-d2-2026-12-13](../measurements/d1-d2-2026-12-13.md)) shows
replay is linear at about 2.5 ms per MB with a warm cache, so 64 MiB of WAL
replays in roughly 160 ms. That keeps worst-case recovery well under a second
on the dev machine while a checkpoint (one snapshot write of the whole table)
stays rare. A record-count trigger would ignore vector size; a timer would
checkpoint an idle store for nothing.

**Consequences.**
- The checkpoint runs on the writer, inside the write that crossed the
  threshold, so that write's latency includes a full snapshot write. Fine for
  phase 1; phase 2 moves it off the write path.
- If the automatic checkpoint fails, the write that triggered it is still
  confirmed (it was durable before the checkpoint began); the store stops
  accepting further writes, as for any write-path I/O error.
- Snapshot load time is not in D2 yet. Revisit the threshold once a cold-cache
  and large-snapshot measurement exists.
