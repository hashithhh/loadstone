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
| [010](010-flush-policy.md) | One `fdatasync` per write; group commit later (OD-1) | Accepted, confirmed 2026-12-14 |
| [011](011-checkpoint-trigger.md) | Automatic checkpoint every 64 MiB of WAL (OD-6) | Accepted |
| [012](012-record-platform.md) | Every D1/D2 number carries its platform (OD-8) | Accepted |
| [013](013-snapshot-reads.md) | One writer; snapshot reads that never wait for it | Accepted |
| [014](014-compaction-trigger.md) | Compact when half the slots are dead | Accepted, 0.5 confirmed 2026-12-14 |
| [015](015-hnsw-concurrency.md) | HNSW concurrency: single-writer atomic neighbour lists (OD-4) | Accepted |
| [016](016-hnsw-parameters.md) | HNSW rules and parameters: M 16, ef_construction 200, ef 64 (OD-2) | Accepted |
| [017](017-index-file.md) | The index file is derived; a bad one means rebuild | Accepted |
| [018](018-simd-distance.md) | AVX2+FMA distance kernel chosen at runtime (OD-9) | Accepted |
| [019](019-network-protocol.md) | Network API: HTTP/1.1 + JSON, one server per store (OD-5) | Accepted |
| [020](020-wal-segment-size.md) | WAL segment size 64 MiB, equal to the checkpoint trigger | Accepted |
| [021](021-d6-scope.md) | D6 is an integration result, not a benchmark (OD-11) | Accepted |
| [022](022-hnsw-search-memory.md) | Fetch fresh vectors early; check visibility once on clean versions | Accepted 2026-12-22 |
