# D5b laptop comparison plan

Written after exploratory A/B runs and before collecting final.csv.
Keep the counted results even if they miss the exploratory goal.

Use SIFT1M in file order, published ground truth, squared L2, k = 10,
M = 16, ef construction = 200. Use the saved one-million-row Lodestone
store for both builds and a saved hnswlib 0.9.0 index built once in the
same insertion order. Use the branch benchmark harness with the same
local patch for all systems to skip checkpointing on reuse and require a
loaded Lodestone index. Exclude loading from query timing.

Run five rounds in the order origin/main (9a1391b), optimized Lodestone,
hnswlib, each in a new process, one search thread pinned to logical CPU 4
on the Ryzen 7 7735HS under the shared bench.lock. Use default page policy
for all three. Neither change requests huge pages.

In each process sweep ef 16, 32, 48, 64, 128, 192 in order. Warm up with
the first 200 queries at each ef, then time each of the 10,000 queries
separately. Include the benchmark's result conversion. Compare old and
new separately outside timing by writing each ordered uint64 ID and
float distance without padding for all six settings and comparing bytes.

Publish all rows and any failures. Within each run linearly interpolate
p50 and p95 in recall@10 between adjacent measured points at 0.90, 0.95
and 0.99. Mark unbracketed targets unavailable. Report medians and full
min–max ranges across runs in microseconds, plus ratios of median p95 to
hnswlib. The primary comparison is p95 at 0.95 against 1.10×.
Report any recall or byte differences, exploratory results and limitations.
Do not discard slow rounds or pool queries across runs.
