# D2 with the index: open time with the HNSW file vs rebuilding it (3.3a)

**Cloud numbers.** Measured 2026-12-14 in a cloud container, not
on the dev laptop. Do not compare them with the laptop's D2 (2026-12-13).

```
cpu:         Intel(R) Xeon(R) Processor @ 2.10GHz (4 vCPU VM), runs pinned to 2
kernel:      Linux 6.18.44 x86_64, Ubuntu 24.04.5 LTS
filesystem:  ext4 on virtio /dev/vda, mounted nobarrier (fsync timings here say nothing about real disks)
compiler:    g++ 13.3.0, release preset (RelWithDebInfo -O2)
git:         7179bb6
```

`scripts/d2-index.sh "10000 100000" 128`: random 128-d vectors (the test
payload generator), M 16, ef_construction 200, median of three warm-cache
opens. Raw: `raw/d2-index-cloud.csv`. Another benchmark ran on the other two
vCPUs during this run.

| records | how the graph came back | open ms (median) | graph ms |
|---:|---|---:|---:|
| 10,000 | index file loaded | 13.4 | 3.0 |
| 10,000 | rebuilt from the snapshot (file deleted) | 2,757 | 2,745 |
| 10,000 | WAL replay, graph inserts included (no checkpoint) | 2,750 | (in replay) |
| 100,000 | index file loaded | 162 | 40 |
| 100,000 | rebuilt from the snapshot (file deleted) | 56,217 | 56,089 |
| 100,000 | WAL replay, graph inserts included (no checkpoint) | 55,988 | (in replay) |

## What this says

- Loading the file is about 350x faster than rebuilding at 100k, so ADR-017's
  file is what keeps recovery short.
- **Recovery is now dominated by graph inserts, not by reading the log.**
  Phase 1's D2 replayed 100k records in 137 ms on the laptop; with the graph,
  each replayed insert also costs an HNSW insert (~0.56 ms here at efc 200).
  So the worst-case open time is set by how much WAL can sit after the last
  checkpoint: ADR-011 checkpoints every 64 MiB, about 115k records at 128-d,
  which here means roughly a minute of graph inserts. That is a question for
  ADR-011 (a checkpoint trigger by record count, or a lower byte threshold),
  not decided here.
- A load or rebuild is all-or-nothing: there is no partial use of a damaged
  file (ADR-017).

Not measured: cold page cache; 1M records (a durable load pays one flush per
insert); the laptop.
