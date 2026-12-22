# D5b — SIFT1M search on a Ryzen 7 7735HS

At recall@10 of 0.95, median p95 fell **17.8%**, from 205.1 to
168.7 µs. The ratio to hnswlib fell from **1.222× to 1.005×**.
The counted median meets the 1.10× goal. The optimized store beat the
old store in all five rounds at this target. The hnswlib timings varied
enough that two individual rounds exceeded 1.10×. These data do not
establish parity across machines or even across runs on this laptop.

## Counted comparison on 2026-12-22

Median (min–max) in µs over five interleaved rounds, linearly interpolated
within each round. Old is origin/main at 9a1391b, live is the optimized
store at bb2d683 and h is hnswlib 0.9.0. Ratios use unrounded medians.

| Recall@10 | Build | p50 | p95 | p95 / h |
|---|---|---|---|---|
| 0.90 | old | 105.1 (103.0–105.5) | 138.0 (134.3–143.6) | 1.289× |
| 0.90 | live | 87.0 (86.5–92.8) | 113.5 (110.4–122.6) | 1.060× |
| 0.90 | h | 78.8 (76.2–131.4) | 107.1 (98.8–231.7) | 1.000× |
| 0.95 | old | 161.8 (158.1–162.9) | 205.1 (194.0–211.7) | 1.222× |
| 0.95 | live | 133.0 (132.3–143.2) | 168.7 (163.0–187.0) | 1.005× |
| 0.95 | h | 123.4 (115.3–139.6) | 167.8 (146.0–223.1) | 1.000× |
| 0.99 | old | 357.0 (353.4–402.9) | 441.2 (420.3–892.9) | 1.356× |
| 0.99 | live | 296.3 (293.6–302.0) | 365.9 (354.2–387.5) | 1.124× |
| 0.99 | h | 262.2 (257.1–317.1) | 325.5 (308.7–646.4) | 1.000× |

The shared lock was acquired per process in round one, with long waits,
then held across rounds two through five. All 90 rows are included,
including the high tails at 0.99. All 15 processes reported zero anonymous
huge pages after loading. Lodestone recall was identical in every round
and both builds at ef 16, 32, 48, 64, 128 and 192 respectively
(0.80228, 0.90332, 0.94316, 0.96304, 0.98945, 0.99535).

## What explains the difference

The old loop started a distance calculation as soon as it found a fresh
neighbour. Reading that vector can make the CPU wait for memory. Lodestone
also looked up birth and death records to decide whether to admit each
promising candidate. On this freshly restored store all rows were live.

Two changes reduced latency in separate five-round trials at ef 48 and
64. Numbers below are interpolated at 0.95, in µs. Each row shows the
median and full range. Each trial interleaved the two builds and hnswlib.

| Trial | Build | p50 | p95 |
|---|---|---|---|
| 1 | old | 157.1 (156.3–161.1) | 198.6 (192.5–200.5) |
| 1 | gather | 141.9 (140.3–145.7) | 174.7 (173.3–179.5) |
| 1 | h | 119.2 (114.4–121.5) | 148.3 (140.9–151.3) |
| 2 | gather | 142.6 (141.9–148.1) | 181.5 (175.6–196.6) |
| 2 | live | 130.4 (130.3–134.7) | 163.9 (162.6–180.7) |
| 2 | h | 116.9 (115.3–120.7) | 152.0 (144.8–154.2) |

1. **gather** (4330a33) marks fresh neighbours in order and prefetches
   their vectors before computing distances. Median p95 fell 12%.
   The ranges were separate. This measures the loop change as a whole.
   It cannot separate prefetch from the change in visit order relative
   to distance calculations.
2. **live** (bb2d683) also checks once whether all rows in the snapshot
   are live. If so, a node only needs to be inside the captured row count.
   Otherwise each candidate gets the original visibility check.
   Median p95 fell another 9.7%. The full ranges overlap slightly.
   The change won in all five paired rounds, with a 17.6 µs difference
   in medians against within-build interquartile ranges of 7.9 and 5.6 µs.
   The exploratory ratio reached 1.078×, ending the loop.

No candidate was rejected before the stop. The earlier cloud study's
single-next-neighbour prefetch had an inconclusive result. We did not
repeat that variant or test huge pages, link layout, heap reuse, visited
mark prefetch or slot lookup here. Both systems used default pages.
CPU cycles were unavailable in the perf probe. These A/B results show
which changes helped on this laptop. They do not count cache or TLB misses,
explain all remaining differences, or predict gains after deletes or
replacements. See [ADR-022](../adr/022-hnsw-search-memory.md).

## Reproduction and checks

Follow the [committed plan](d5b-laptop-plan.md) (35ea01a).
Ryzen 7 7735HS, Linux 7.0.0-43-generic, powersave governor, GCC 15.2.0,
C++20, -O3 -DNDEBUG, benchmark translation unit -mavx2 -mfma.
Lodestone selected AVX2/FMA and hnswlib used AVX. The shared machine can
drift even with CPU affinity and the lock. Order was fixed within rounds.

[Raw files](raw/d5b-laptop/) include ab1.csv, ab2.csv, final.csv and
report.py. Run the script with one CSV path. The run prefix identifies
the build, followed by the round number. The harness from d429919 built
both indexes with --reuse. For timing, apply reuse.patch to that harness
and compile it with each build's headers and library. The old build used
origin/main store.cc and headers with the unchanged library objects.
The patch checks for index loading and skips the redundant checkpoint.
The CSV build_s field measures opening and disk_mib is a placeholder zero.

For each round run lodestone-store twice (old then live) on
build/bench-data/store and hnswlib once on build/bench-data/h with
--ef 16,32,48,64,128,192 and the SIFT directory. Wrap each invocation in
flock on the shared bench.lock followed by taskset -c 4. Use --out for CSV.
Set DUMP to a separate file path per Lodestone build for untimed verification.

The old, gather and live dumps compared equal with cmp across 10,000
queries × 6 settings × 10 ordered hits. Each file was 7,200,000 bytes.
See checksums.txt for SHA-256 values. This tests quiescent search on one
saved graph. Concurrent graph routes can still vary under ADR-015.

Debug, release, ASan and TSan each passed 62 of 71 tests including
tie order, live-prefix boundaries, map growth, compaction and concurrent
writes. Release used ctest --test-dir build/release because it has no
CTest preset. LeakSanitizer failed at discovery under the sandbox, so
ASan used detect_leaks=0. Eight server tests and PythonClient.EndToEnd
failed in each configuration during socket setup. Creating a local socket
returned EPERM. Network behavior remains unverified. See tests.txt.
scripts/killtest.sh 20 passed 20/20 with seed 1 and 3,990 confirmed
operations checked (kill.csv).
