#!/usr/bin/env python3
"""Aggregates scripts/d5-bench.sh output into the D5 tables (phase 4.3/4.4).

    python3 -I scripts/d5-report.py <out_dir>/d5.csv > report.md

Per (system, mode, ef): median over runs of recall, p50, p95, QPS, and the
p95 spread (min-max). D5 ratio: each system's median batch-1 curve is
interpolated linearly in recall between the two ef points that bracket the
target, and Lodestone's latency is divided by the baseline's. Wording follows
ADR-004: a ratio, never "faster than".
"""
import csv
import statistics
import sys
from collections import defaultdict

TARGETS = (0.90, 0.95, 0.99)
LODESTONE = "lodestone-store"
BASELINES = ("hnswlib", "faiss-hnsw")
KILL = 10.0  # pre-registered D5 kill threshold: ratio > 10x => profile first


def load(path):
    with open(path) as f:
        return list(csv.DictReader(f))


def med(xs):
    return statistics.median(xs)


def curves(rows):
    by = defaultdict(list)
    for r in rows:
        by[(r["system"], r["mode"], int(r["ef"]))].append(r)
    out = {}
    for (s, mode, ef), rs in by.items():
        p95 = [float(r["p95_us"]) for r in rs]
        out[(s, mode, ef)] = {
            "runs": len(rs),
            "recall": med([float(r["recall10"]) for r in rs]),
            "mean": med([float(r["mean_us"]) for r in rs]),
            "p50": med([float(r["p50_us"]) for r in rs]),
            "p95": med(p95),
            "p95_lo": min(p95),
            "p95_hi": max(p95),
            "p99": med([float(r["p99_us"]) for r in rs]),
            "qps": med([float(r["qps"]) for r in rs]),
        }
    return out


def at_recall(cv, system, mode, target, key):
    pts = sorted((v["recall"], v[key], ef) for (s, m, ef), v in cv.items() if s == system and m == mode)
    for (r0, y0, e0), (r1, y1, e1) in zip(pts, pts[1:]):
        if r0 <= target <= r1 and r1 > r0:
            t = (target - r0) / (r1 - r0)
            return y0 + t * (y1 - y0), f"ef {e0}-{e1}"
    return None, "not reached" if pts and pts[-1][0] < target else "below first ef"


def main():
    rows = load(sys.argv[1])
    cv = curves(rows)
    systems = sorted({r["system"] for r in rows})

    print("## Build, memory, disk (median over runs)\n")
    print("| system | runs | build s (min-max) | RSS growth during build MiB | on disk MiB |")
    print("|---|---|---|---|---|")
    for s in systems:
        rs = {r["run"]: r for r in rows if r["system"] == s}
        b = [float(r["build_s"]) for r in rs.values()]
        print(f"| {s} | {len(rs)} | {med(b):.0f} ({min(b):.0f}-{max(b):.0f}) | "
              f"{med([float(r['rss_delta_mib']) for r in rs.values()]):.0f} | "
              f"{med([float(r['disk_mib']) for r in rs.values()]):.0f} |")

    print("\n## Recall / latency curves, batch of 1, single thread (median over runs)\n")
    print("| system | ef | runs | recall@10 | mean µs | p50 µs | p95 µs (min-max) | p99 µs | QPS |")
    print("|---|---|---|---|---|---|---|---|---|")
    for (s, mode, ef), v in sorted(cv.items()):
        if mode != "batch1":
            continue
        print(f"| {s} | {ef} | {v['runs']} | {v['recall']:.4f} | {v['mean']:.0f} | {v['p50']:.0f} | "
              f"{v['p95']:.0f} ({v['p95_lo']:.0f}-{v['p95_hi']:.0f}) | {v['p99']:.0f} | {v['qps']:.0f} |")

    batched = [(k, v) for k, v in sorted(cv.items()) if k[1] == "batched"]
    if batched:
        print("\n## FAISS batched (all queries in one call, one thread): mean µs per query\n")
        print("| system | ef | recall@10 | mean µs/query | QPS |")
        print("|---|---|---|---|---|")
        for (s, _, ef), v in batched:
            print(f"| {s} | {ef} | {v['recall']:.4f} | {v['mean']:.0f} | {v['qps']:.0f} |")

    print("\n## D5: latency at matched recall (batch of 1, interpolated)\n")
    print("| recall@10 | system | p50 µs | p95 µs | Lodestone p50 ratio | Lodestone p95 ratio |")
    print("|---|---|---|---|---|---|")
    worst = 0.0
    for t in TARGETS:
        l50, _ = at_recall(cv, LODESTONE, "batch1", t, "p50")
        l95, how = at_recall(cv, LODESTONE, "batch1", t, "p95")
        print(f"| {t:.2f} | {LODESTONE} | {fmt(l50)} | {fmt(l95)} | | |")
        for b in BASELINES:
            b50, _ = at_recall(cv, b, "batch1", t, "p50")
            b95, bhow = at_recall(cv, b, "batch1", t, "p95")
            r50 = l50 / b50 if l50 and b50 else None
            r95 = l95 / b95 if l95 and b95 else None
            if r95:
                worst = max(worst, r95)
            print(f"| {t:.2f} | {b} | {fmt(b50)} | {fmt(b95)} | {fmt(r50, 2, 'x')} | {fmt(r95, 2, 'x')} |")
    print(f"\nLargest p95 ratio: {worst:.2f}x. Pre-registered kill threshold: > {KILL:.0f}x "
          f"=> {'PROFILE BEFORE PUBLISHING' if worst > KILL else 'not tripped'}.")


def fmt(x, nd=0, unit=""):
    return "n/a" if x is None else f"{x:.{nd}f}{unit}"


if __name__ == "__main__":
    main()
