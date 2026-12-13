# ADR-009: Benchmark dataset is SIFT1M (OD-3)
**Status:** Accepted (2026-12-13)

**Decision.** SIFT1M: 128-d float vectors, 1M base, 10k queries, L2, with published ground truth.

**Why.** It is the cheapest standard dataset that fits a laptop, it is what hnswlib and FAISS report on, and the published ground truth checks the exact index before the exact index checks HNSW.

**Revisit if.** Memory-bandwidth effects need showing; GIST1M (960-d) would be the second dataset, not a replacement.
