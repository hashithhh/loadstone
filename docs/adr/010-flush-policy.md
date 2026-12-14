# ADR-010: One fdatasync per write in phase 1 (OD-1)
**Status:** Accepted (2026-12-13); confirmed after the phase 4 revisit (2026-12-14, owner: keep the default).

**Decision.** Every `Insert`/`Remove` writes its record with one `write()` and returns OK only after an `fdatasync` of the active WAL segment has returned success. No batching. A failed `fdatasync` (or any other write-path I/O error) is fatal: the store returns `IOError` and accepts no further writes; it never retries.

**Why.** The API is synchronous with a single writer, so there is never more than one write waiting and group commit would cover nothing. The measured cost ([od1-fsync-2026-12-13](../measurements/od1-fsync-2026-12-13.md)) is about 1 ms per flush on the dev machine, which caps one writer near 800 to 1,000 confirmed writes per second. That is acceptable for phase 1, where the claim is durability, not throughput (ADR-004). Retrying a failed fsync is wrong because Linux may already have dropped the dirty pages (PostgreSQL "fsyncgate", 2018).

**Consequences.**
- "Confirmed" (D1) is exactly "the `fdatasync` covering this record returned 0".
- Segments are not preallocated yet, so every flush also syncs the file size. Pre-zeroing measured about 20% faster; not worth the recovery complexity (zeros vs. torn tail) until throughput matters.
- When group commit arrives, one flush covers several records. A power loss during writeback can then persist a later record without an earlier one, both unacknowledged. ADR-008 would refuse to start on that. Group commit therefore needs ADR-008 refined (ignore bad records after the last flushed LSN) in the same change.

**Revisit if.** Concurrent clients arrive (phase 4) or the measurement is repeated and differs materially.

**Phase 4 revisit (2026-12-14).** Concurrent clients now exist (ADR-019's
server), so group commit would cover something. Recommended: keep one
`fdatasync` per write for now; adding group commit needs ADR-008 refined in
the same change and the power-loss kill test re-run. Decision put to the
owner on 2026-12-14. **Answer (2026-12-14): keep one `fdatasync` per write.**
Group commit is future work, and must come with the ADR-008 refinement and a
fresh power-loss run.
