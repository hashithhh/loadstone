# ADR-021: D6 is an integration result, not a benchmark (OD-11)
**Status:** Accepted (2026-12-14, owner chose "integration only, honest scope")

**Decision.** Phase 5 puts Lodestone behind a vector-backend seam in Nexus,
with pgvector staying the default (ADR-005), and records D6 as:

1. **Integration works**: ingest, delete and both document-search paths in
   Nexus run against `lodestone_server`, end to end, with Postgres still the
   system of record.
2. **Numbers reported, no conclusion drawn**: recall of Lodestone's top-k
   against pgvector's exact top-k, and p95 latency of both, on the same corpus,
   with the corpus size and embedding provider stated next to them.

D6 may **not** be used to claim that Lodestone is faster, slower, or more or
less accurate than pgvector. Phase 4 (D5, against hnswlib and FAISS) carries
the performance result.

**Why.** Checked 2026-12-14 against `hashithhh/nexus-ai`:

- Nexus has no real embeddings available to this project. Its providers are
  OpenAI (needs a paid key) or `LocalHashEmbeddingProvider`, which its own docs
  call "zero semantic content". A local sentence-embedding model would have to
  be added to Nexus, and the cloud environment cannot download one.
- Nexus's recorded corpus is 10 synthetic documents. At that size every index
  is effectively exact, so recall is ~1.0 for both and latency is dominated by
  HTTP, JSON and Python.
- pgvector in Nexus filters by `owner_id`, metadata and embedding model inside
  the SQL query. Lodestone has no filtering (ADR-006: metadata is opaque), so
  the seam over-fetches and filters afterwards. That is a different algorithm
  from pgvector's for filtered queries, which a fair comparison would have to
  account for.

**Options considered.**

| Option | For | Against |
|---|---|---|
| **Integration only** (chosen) | Finishable now, honest, exercises the real seam | No performance or quality claim |
| Full D6: local embedding model + corpus of tens of thousands of chunks | A real comparison | Needs the laptop, a Nexus change to embeddings, hours of embedding; owner did not choose it |
| Stop at phase 4 | No new unreviewed code | Phase 5 stays open |

**Revisit when** Nexus has a real embedding provider and a corpus large enough
that ANN matters. Then D6 can be re-run as a benchmark, with its claim written
before measuring.
