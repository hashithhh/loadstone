# ADR-016: HNSW construction rules and parameters: M = 16, ef_construction = 200, ef = 64 (OD-2)
**Status:** Accepted (2026-12-14)

**Decision.**
- `M = 16` links per new node; `Mmax = M` on layers ≥ 1, `Mmax0 = 2M = 32` on layer 0.
- `ef_construction = 200`.
- Default search `ef = 64` (raised to `k` when `k` is larger). It is a per-query knob
  (`SearchParams::ef`); 64 is the smallest value in the sweep that clears D4's 0.95.
- Levels `floor(-ln(U) · mL)`, `mL = 1/ln(M)`; neighbour selection by the paper's
  heuristic (Alg. 4) with `extendCandidates = false` and `keepPrunedConnections = false`.

All of the above was checked against Malkov & Yashunin (arXiv:1603.09320) on
2026-12-13, not taken from memory or from hnswlib: Alg. 1 line 4 (level), §4.1
("a simple choice for the optimal mL is 1/ln(M)"; "2·M is a good choice for
Mmax0"; "a reasonable range of M is from 5 to 48"; `ef_construction` "large
enough to produce K-ANNS recall close to unity during construction").

**Measured (SIFT1M, 1M base, 10k queries, published ground truth, single
thread, AVX2 kernel; full table in `docs/measurements/d4-2026-12-14.md`).**
Recall@10 / p50 latency:

| M | efc | build s | RSS MiB | ef for ≥ 0.95 | recall there | p50 µs | recall at ef 128 | p50 µs |
|---|---|---|---|---|---|---|---|---|
| 8 | 100 | 158 | 1199 | 128 | 0.9502 | 229 | 0.9502 | 229 |
| 8 | 200 | 292 | 1208 | 128 | 0.9562 | 231 | 0.9562 | 231 |
| 16 | 100 | 223 | 1260 | 64 | 0.9557 | 176 | 0.9855 | 318 |
| **16** | **200** | **417** | **1272** | **64** | **0.9630** | **188** | **0.9894** | **342** |
| 16 | 400 | 778 | 1272 | 64 | 0.9653 | 191 | 0.9905 | 349 |
| 32 | 100 | 254 | 1398 | 48 | 0.9540 | 177 | 0.9905 | 404 |
| 32 | 200 | 520 | 1398 | 48 | 0.9694 | 202 | 0.9953 | 462 |

**Why these.**
- `M = 8` needs twice the `ef` for 0.95 and tops out lower (0.984 at ef 256).
- `M = 16` vs `M = 32` at equal recall costs about the same latency (around
  0.95: 0.9630 at 188 µs for M 16 / efc 200 vs 0.9540 at 177 µs for M 32 /
  efc 100; around 0.99: 0.9894 at 342 µs vs 0.9913 at 361 µs for M 32 /
  efc 200), and M 16 uses ~125 MiB less and builds 20% faster. M 32 pulls ahead
  only near 0.995 and above.
- `ef_construction` 200 over 100: +0.007 recall at ef 64 and +0.004 at ef 128,
  for 1.9× build time. 400 over 200: +0.0011–0.0023 for another 1.9×. 200 is the
  knee.

**Two departures from the paper, both deliberate.**
1. *Ties in Alg. 4.* The paper keeps a candidate if it is "closer to q than to
   any already selected". Read strictly (keep iff d(e,q) < d(e,r) for every
   selected r), an exact duplicate of q is selected first and then prunes every
   other candidate, since d(e,q) = d(e,dup). Upserts with identical bytes make
   duplicates routinely. We prune e only if some r is strictly closer to e than
   q is. Measured: on the churn test (sliding window, identical-byte upserts,
   compaction off) recall@10 at ef 64 is 0.999 with this rule and 0.960 with
   the strict one (`HnswStoreTest.RecallHoldsUnderChurn` asserts ≥ 0.99).
2. *Deletes.* The paper has none. Dead slots stay as routing nodes and may still
   receive links; search filters them out of the result list W. Compaction and
   the index file drop them and repair lists (ADR-017). We also tried having the
   writer link only to live nodes and drop dead entries on every list rewrite: it
   made no measurable recall difference on the churn test (1.000 vs 0.999) and
   made inserts ~6× slower at 95% dead, so it was removed.

**Revisit if.** GIST1M (960-d) is added (bigger M usually pays off in higher
dimensions), or D5 shows the latency gap to hnswlib is dominated by a
parameter rather than by code.
