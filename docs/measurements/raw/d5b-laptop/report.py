"""Report per-round interpolation, then medians and full ranges."""

import csv
import statistics
import sys
from collections import defaultdict


def interpolate(rows, target, column):
    for left, right in zip(rows, rows[1:]):
        if left[0] <= target <= right[0]:
            weight = (target - left[0]) / (right[0] - left[0])
            return left[column] + weight * (right[column] - left[column])
    return None


def summary(values):
    return f"{statistics.median(values):.1f} ({min(values):.1f}–{max(values):.1f})"


runs = defaultdict(lambda: defaultdict(list))
with open(sys.argv[1], newline="") as source:
    for row in csv.DictReader(source):
        name, number = row["run"].split("-")
        runs[name][number].append(tuple(float(row[k]) for k in ("recall10", "p50_us", "p95_us")))

for target in (0.90, 0.95, 0.99):
    medians = {}
    for name, rounds in runs.items():
        p50, p95 = [[interpolate(rows, target, k) for rows in rounds.values()] for k in (1, 2)]
        if None in p50:
            print(f"| {target:.2f} | {name} | unavailable | unavailable |")
            continue
        medians[name] = statistics.median(p95)
        print(f"| {target:.2f} | {name} | {summary(p50)} | {summary(p95)} |")
    if "h" in medians:
        for name, median in medians.items():
            print(f"{name} / h p95 = {median / medians['h']:.4f}")
