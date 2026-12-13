# ADR-007: Insert of an existing id replaces it
**Status:** Accepted (2026-12-13)

**Decision.** `Insert(id, ...)` on a live id replaces its vector and meta. One WAL record, same as a fresh insert.

**Why.** Nexus re-indexes chunks under the same id. "Error on duplicate" would force a read-then-write in every caller.

**Consequences.** Recovery replays inserts as upserts, so replay order matters and the LSN check is what guarantees it.
