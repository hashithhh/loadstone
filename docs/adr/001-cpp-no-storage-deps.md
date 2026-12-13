# ADR-001: C++, and nothing underneath it
**Status:** Accepted (2026-09-22)

**Decision.** Written in C++ with no RocksDB, hnswlib or FAISS. Those are baselines, not dependencies. Test and benchmark tooling (GoogleTest, LazyFS, the baselines themselves) is allowed outside the library.

**Why.** The project exists to show storage, durability and concurrency work done by hand.

**Consequences.** Slower to build and slower at runtime than tuned libraries. Both accepted.
