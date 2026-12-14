# Lodestone HTTP API (v1)

Phase 4.1. One protocol: HTTP/1.1 with JSON bodies (ADR-019). Served by
`lodestone_server`; implemented in `server/http_api.cc`, tested by
`tests/server_test.cc` and, from Python, `clients/python/test_client.py`.

```
lodestone_server --dir DIR --dim D [--metric l2|ip] [--host 127.0.0.1] [--port 7070] [--threads N]
```

- One server serves one store. `dim` and `metric` are fixed when the store is
  created; reopening with different ones fails at startup (as `Store::Open` does).
- It listens on `127.0.0.1` unless told otherwise. **There is no
  authentication and no TLS.** Put it behind something that adds them before
  exposing it beyond the machine.
- SIGINT or SIGTERM: stop accepting connections, finish running requests,
  `Close()` the store, exit 0.

## Semantics carried over from the library

The server adds no storage behaviour. Each request is one `Store` call.

- **A 200 on `PUT` or `DELETE` means the write is durable**: the `fdatasync`
  covering it returned (ADR-010). This is the same "confirmed" the kill test
  (D1) checks. A client that gets no response (timeout, connection reset) must
  treat the write as unknown and retry; `PUT` is an idempotent upsert, so a
  retry is safe.
- **Writes are serialised** inside the store (one writer, ADR-013): concurrent
  `PUT`/`DELETE` requests queue. With one `fdatasync` per write this caps
  confirmed writes at roughly one per fsync, about 1,000/s on the dev laptop's
  NVMe (od1-fsync-2026-12-13). See ADR-010.
- **Reads never wait for writers** (ADR-013). A search sees the store as of
  one published LSN, so it never returns a half-applied write.
- **Search is approximate by default** (HNSW, `ef` = 64, ADR-016). `"exact": true`
  scans everything.
- **Insert is upsert** (ADR-007). Metadata is opaque bytes, up to the store's
  limit (ADR-006); it is replaced along with the vector.
- After an I/O error on the write path the store accepts no more writes
  (ADR-010): every later write returns `503 io_error`. Reads keep working.
  Restart the server to recover from the log.

## Types

| JSON | Meaning |
|---|---|
| `id` | Unsigned 64-bit integer. In paths: decimal digits only, `0` to `18446744073709551615`. In bodies: a JSON number. Clients in languages whose numbers are doubles (JavaScript) lose precision above 2^53. |
| `vector` | Array of exactly `dim` JSON numbers, each finite and within float range. Sent as text: about 10 bytes per float, so a 384-d vector is ~4 KB. |
| `metadata` | Standard base64 (RFC 4648 §4, with padding) of the opaque bytes. Optional on `PUT`; `""` when empty on `GET`. |
| `distance` | float. `l2`: squared Euclidean. `ip`: negative dot product (cosine = `ip` on normalised vectors). Smaller is nearer. |

## Endpoints

### `PUT /v1/vectors/{id}`: upsert

```json
{"vector": [0.1, 0.2, 0.3, 0.4], "metadata": "aGVsbG8="}
```
→ `200 {"id": 7}` once durable.

### `GET /v1/vectors/{id}`

→ `200 {"id": 7, "vector": [...], "metadata": "aGVsbG8="}`, or `404 not_found`.

### `DELETE /v1/vectors/{id}`

→ `200 {"id": 7}` once durable, or `404 not_found` if the id is not live
(nothing is written then).

### `POST /v1/search`

```json
{"vector": [0.1, 0.2, 0.3, 0.4], "k": 10, "ef": 64, "exact": false}
```

| Field | Default | Range |
|---|---|---|
| `k` | 10 | 1 to 4096 |
| `ef` | 64 | 1 to 65536; raised to `k` if smaller |
| `exact` | false | boolean |

→ `200 {"hits": [{"id": 3, "distance": 0.12}, ...]}`, nearest first, at most
`k` hits. Ties in distance are ordered by smaller id.

### `GET /v1/stats`

→ `200 {"dim": 128, "metric": "l2", "size": 1000000}` (`size` = live entries).

### `POST /v1/checkpoint`, `POST /v1/compact`

Run `Store::Checkpoint()` / `Store::Compact()` now (both also run on their own,
ADR-011 and ADR-014). → `200 {"ok": true}`. Body ignored.

### `GET /healthz`

→ `200 {"ok": true}`.

## Errors

Every error has a JSON body:

```json
{"error": {"code": "invalid_argument", "message": "'vector' has 3 values, store dim is 4"}}
```

| HTTP | `code` | When |
|---|---|---|
| 400 | `invalid_argument` | Malformed JSON, wrong dimension, non-finite or out-of-range number, bad base64, bad id, `k`/`ef` out of range |
| 404 | `not_found` | Unknown id; unknown route |
| 409 | `busy` | (reserved: data directory locked by another process; today that fails at startup) |
| 413 | `payload_too_large` | Body over 64 MiB |
| 500 | `corruption`, `internal` | The store refused data it could not verify; unexpected exception |
| 501 | `not_implemented` | |
| 503 | `io_error` | Write-path I/O failure or fsync failure: the store takes no more writes (ADR-010) |

## Python

`clients/python/lodestone_client.py`, standard library only:

```python
from lodestone_client import Client
c = Client("http://127.0.0.1:7070")
c.upsert(7, emb, metadata=b"chunk-7")   # returns once durable
c.search(query, k=10, ef=64)           # [(id, distance), ...]
```

## What this API is not used for

D5 (latency against hnswlib and FAISS) is measured **in process through the
library API**, not through this server, because the baselines are libraries;
HTTP and JSON costs on one side only would make the ratio meaningless
(architecture, "Network (phase 4)").
