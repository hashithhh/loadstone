# ADR-018: Hand-written AVX2+FMA distance kernel, chosen at runtime (OD-9)
**Status:** Accepted (2026-12-14)

**Decision.** `Distance()` uses an AVX2+FMA kernel (8 floats per instruction,
two accumulators) when the CPU reports both features, and the scalar loop
otherwise. The choice is made once per process with `__builtin_cpu_supports`;
the binary is built without `-march=native`, so it still runs on any x86-64.
Benchmarks and the README say which kernel ran (`DistanceKernelName`).

**Why.**
- The scalar loop does not auto-vectorise. Float addition is not associative,
  so at `-O2`/`-O3` without `-ffast-math` the compiler must keep the sum in
  order, which is one lane. `-ffast-math` would vectorise it but also changes
  NaN/Inf semantics everywhere in the build, which the store relies on to reject
  bad input.
- Measured on SIFT1M, M 16, efc 200, single thread (recall identical to four
  decimals under both kernels: 0.9630 at ef 64, 0.9894 at ef 128):

  | kernel | build s | ef 64 p50 µs | ef 128 p50 µs |
  |---|---|---|---|
  | scalar | 707 | 324 | 581 |
  | avx2+fma | 417 | 188 | 342 |

  1.7× on build and search. hnswlib and FAISS use SIMD; comparing a scalar
  Lodestone with them in D5 would mostly measure this.
- Hand-written intrinsics fit ADR-001 (no index or storage dependency).

**Consequences.**
- The two kernels add in a different order, so a distance can differ in the
  last bits between them. One process uses one kernel, so the exact scan, HNSW
  and the kill-test checkers (which compare distances bit for bit) agree.
  `SetDistanceKernel` exists for benchmarks; switch it only before opening a
  store. `DistanceKernelTest` checks the two agree within rounding for dims 1
  to 960.
- No AVX-512 or ARM NEON kernel yet; those CPUs fall back to AVX2 or scalar.
