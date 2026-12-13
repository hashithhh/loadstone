# ADR-002: Durability before the index
**Status:** Accepted (2026-09-22)

**Decision.** WAL, crash recovery and the kill test ship in phase 1 with a brute-force index. HNSW comes in phase 3.

**Why.** The kill test is the claim that cannot be faked, and the part most likely to be skipped once HNSW gets interesting. The brute-force index is also the ground truth HNSW recall is measured against.
