# ADR-019: HTTP/1.1 + JSON, one server per store (OD-5)
**Status:** Accepted (2026-12-14)

**Decision.** The network API is HTTP/1.1 with JSON bodies, documented in
`docs/api.md` and served by `lodestone_server`. Vectors travel as JSON number
arrays; metadata as base64. The server is built on cpp-httplib (v0.70.0, MIT)
and nlohmann/json (3.12.0, MIT), both pinned in `server/CMakeLists.txt` and
linked only into the server target. The `lodestone` library still has no
dependencies (ADR-001 bans storage and index dependencies; these are neither).

**Options considered** (architecture, "Network (phase 4)").

| Option | For | Against |
|---|---|---|
| **HTTP/1.1 + JSON** (chosen) | Nexus is Python: callable with the standard library alone (`clients/python`, no pip install); `curl` works for debugging; trivially documented | Floats as text: ~10 bytes per float, parse cost per request |
| HTTP + binary vector body | Smaller, no float parsing | Two encodings in one API; custom client code; harder to debug |
| gRPC | Typed schema, streaming, binary | protobuf + gRPC build weight (the largest dependency in the project by far) for a single-client use case; generated stubs in Nexus |
| Length-prefixed binary over TCP | Smallest, no dependencies | Hand-written framing, error model and Python client; nothing for free |

**Why JSON's cost is acceptable here.** The only planned client is Nexus
(phase 5), with ~384-d sentence embeddings: ~4 KB per vector as text.
Measured on the cloud VM (2026-12-14, 10k SIFT vectors, 128-d, Python
`urllib` client, a new TCP connection per request): search round trip p50
733 µs / p95 1,005 µs at ef 64, where the in-process search itself took about
60 µs p50 on a 20k-vector smoke run; upsert 1.2 ms mean including the fsync. So the
HTTP + JSON + Python path is most of a request's cost, about 0.7 ms. That is
acceptable next to Nexus's own request path (embedding model, Postgres), and
it does not touch D5, which is measured in process through the library API
(architecture: mixing network cost into one side would make the ratio
meaningless). Connection reuse or a binary body are the first things to try
if Nexus's profile ever shows this.

**Consequences.**
- A `200` on a write means durable, exactly as `OK` from `Store::Insert`
  does (ADR-010). No extra buffering in the server.
- Writes from concurrent clients queue behind the single writer (ADR-013);
  with one fsync per write (ADR-010) that caps confirmed writes at about one
  per fsync. Whether to add group commit now that concurrent clients exist is
  the open question in ADR-010 (decision posted to the owner 2026-12-14).
- No auth, no TLS; binds to 127.0.0.1 by default. Stated in `docs/api.md`.
- u64 ids above 2^53 are not safe in JavaScript clients. Python is fine.

**Revisit if.** A client needs bulk ingest (millions of vectors over the
wire): add a batch endpoint or a binary body then, not before; or Nexus's
measured request time shows JSON in the profile.
