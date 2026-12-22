# Lodestone

Sole developer: Hashith Alakunta.

A vector database written from scratch in C++ that keeps its data when the power goes out.

AI search apps store text and images as vectors, which are long lists of numbers, and look for the
closest ones. Lodestone does both the storage and the search without RocksDB, hnswlib or FAISS
underneath.

## Results

| What was tested | Result |
|---|---|
| Confirmed writes lost in 200 crash trials, 100 of them simulated power cuts | **0** of 77,628 checked operations ([D1](docs/measurements/d1-d2-2026-12-13.md)) |
| Half-written vectors seen by readers while the store was being killed | **0** in 7.5 million reads ([D3](docs/measurements/d3-2026-12-13.md)) |
| True top-10 results found when searching one million vectors | **96.3%**, typically in 155 µs on one laptop thread ([D5b](docs/measurements/d5b-laptop.md)) |
| Speed against hnswlib, a standard library for this, at 95% recall | **About level**: 169 µs against 168 µs at p95. It was 1.22× slower before two fixes ([D5b](docs/measurements/d5b-laptop.md)) |

- Zero failures in 100 trials means the failure rate is probably below about 3%. It isn't proof.
- The speed result is the median of five rounds on one laptop. hnswlib's own times moved a lot between
  rounds, so read it as about level, not equal. At 99% recall Lodestone is still 12% slower.
- It holds while nothing has been deleted or replaced. After that, and until the next compaction, each
  candidate needs an extra check, which cost about 11% in trial runs.
- An earlier comparison on a noisy cloud machine, which also included FAISS, had Lodestone about 1.6× slower
  ([D5](docs/measurements/d5-2026-12-14-cloud.md)). It has not been repeated with the new code.

The crash test can fail, which is what makes it useful. Two deliberately broken builds went through
the same power-cut test: the one that never flushes to disk failed 99 of 100 trials, and the one that
confirms a write too early failed 23 of 100.

## How it works

```
write ──▶ log file ──▶ flush to disk ──▶ visible to readers ──▶ "confirmed"
              │
   crash ─────┴──▶ on restart, load the last checkpoint and replay the log
```

- **Durability:** a write is confirmed only after it has been flushed to disk. A damaged record at the
  very end of the log is dropped, because it was never confirmed. Damage anywhere else stops the store
  from opening, so data is never lost silently.
- **Search:** an HNSW graph (a layered map of near neighbours) built from the original paper. It asks the CPU
  to fetch vectors before they are needed ([ADR-022](docs/adr/022-hnsw-search-memory.md)).
- **Reads during writes:** one writer and many readers. Readers never wait, and each one sees the store
  as it was at a single moment.
- **Cost:** one writer and one flush per write.

Lodestone also works as an optional backend for Nexus, my document research app. That
was tested as an integration on 405 text chunks, not as a benchmark.

## Quick start

You need Linux, CMake, Ninja and a C++20 compiler.

```bash
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
```

Run it as a server:

```bash
cmake --preset release && cmake --build --preset release
build/release/server/lodestone_server --dir ./data --dim 384 --metric ip
```

The server has no login or encryption and listens only on your own machine by default. See the
[API guide](docs/api.md) and the [Python client](clients/python/lodestone_client.py).

Run the crash test yourself:

```bash
scripts/killtest.sh 100            # kill the process
scripts/killtest-powerloss.sh 100  # simulate power loss (needs LazyFS)
```

## More

- [Full results, build presets and code layout](docs/details.md)
- [Design decisions](docs/adr/README.md)
- [Apache-2.0 licence](LICENSE)
