# Architecture decision records

One file per decision. Every constant in the store (flush policy, WAL segment
size, checkpoint trigger, HNSW `M`, `ef_construction`, `ef`) gets one before
release, backed by a measurement where it can be.

| ADR | Decision | Status |
|---|---|---|
| [001](001-cpp-no-storage-deps.md) | C++, no storage or index dependencies | Accepted |
| [002](002-durability-before-index.md) | WAL and kill test before the index | Accepted |
| [003](003-name.md) | Named Lodestone | Accepted |
| [004](004-no-speed-claim.md) | No speed claim against hnswlib or FAISS | Accepted |
| [005](005-nexus-backend.md) | A backend for Nexus, not a pgvector replacement | Accepted |
| [006](006-opaque-metadata.md) | Metadata is opaque bytes (OD-7) | Accepted |
| [007](007-insert-is-upsert.md) | Insert of an existing id replaces it | Accepted |
| [008](008-mid-log-corruption.md) | Mid-log corruption refuses to start (OD-10) | Accepted |
| [009](009-sift1m.md) | Benchmark dataset is SIFT1M (OD-3) | Accepted |
| — | Flush policy (OD-1) | Open; data in [measurements/od1-fsync-2026-12-13.md](../measurements/od1-fsync-2026-12-13.md) |
