# ADR-006: Metadata is opaque bytes (OD-7)
**Status:** Accepted (2026-12-13)

**Decision.** Each entry carries `meta` as uninterpreted bytes, stored and returned exactly. No filtered search.

**Why.** Filtering changes the index (pre- vs post-filtering, recall under filters) and the record format, for no gain in the durability claim. Nexus filters in Postgres anyway.

**Revisit if.** A phase 5 query needs filters that Postgres cannot apply after the vector search.
