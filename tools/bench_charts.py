#!/usr/bin/env python3
"""Turns the CSV from tools/bench_report.sh into two PNG charts.

Usage:  python3 tools/bench_charts.py bench-results/report-XXXX.csv docs/img
Needs:  matplotlib  (pip install matplotlib)
Each bar is the median of the repeated runs; the whiskers show min..max.
"""
import csv
import statistics
import sys
from collections import defaultdict

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

COLORS = {"httplib": "#3b6ea5", "epoll": "#d9822b"}
SCENARIOS = [("cache-hit", "Cache hit (server engine only)"),
             ("cache-miss", "Cache miss (breaker + mock provider)")]


def load(path):
    cells = defaultdict(lambda: defaultdict(list))
    with open(path, newline="") as f:
        for row in csv.DictReader(f):
            if not row["requests_per_sec"]:
                continue
            key = (row["engine"], row["scenario"], int(row["connections"]))
            cells[key]["rps"].append(float(row["requests_per_sec"]))
            cells[key]["p99"].append(float(row["p99_us"] or 0))
    return cells


def stat(vals):
    return statistics.median(vals), min(vals), max(vals)


def chart(cells, metric, ylabel, title, out, scale, log=False):
    conns = sorted({k[2] for k in cells})
    engines = ["httplib", "epoll"]
    fig, axes = plt.subplots(1, 2, figsize=(11, 4.2), sharey=False)
    width = 0.38
    for ax, (scenario, label) in zip(axes, SCENARIOS):
        for i, eng in enumerate(engines):
            xs, med, lo, hi = [], [], [], []
            for j, c in enumerate(conns):
                vals = cells.get((eng, scenario, c), {}).get(metric)
                if not vals:
                    continue
                m, a, b = stat(vals)
                xs.append(j + (i - 0.5) * width)
                med.append(m / scale)
                lo.append((m - a) / scale)
                hi.append((b - m) / scale)
            ax.bar(xs, med, width, color=COLORS[eng], label=eng,
                   yerr=[lo, hi], capsize=3, ecolor="#444444")
        ax.set_xticks(range(len(conns)))
        ax.set_xticklabels([str(c) for c in conns])
        ax.set_xlabel("concurrent connections")
        ax.set_title(label, fontsize=10)
        ax.spines[["top", "right"]].set_visible(False)
        ax.grid(axis="y", alpha=0.25)
        ax.set_axisbelow(True)
        if log:
            ax.set_yscale("log")
    axes[0].set_ylabel(ylabel)
    axes[0].legend(frameon=False)
    fig.suptitle(title, fontsize=12)
    fig.tight_layout()
    fig.savefig(out, dpi=160)
    plt.close(fig)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    cells = load(sys.argv[1])
    out = sys.argv[2].rstrip("/")
    chart(cells, "rps", "thousand requests / second", "Throughput (higher is better)",
          f"{out}/bench-throughput.png", 1000)
    chart(cells, "p99", "p99 latency, milliseconds (log scale)", "Tail latency (lower is better)",
          f"{out}/bench-latency-p99.png", 1000, log=True)
    print("wrote", f"{out}/bench-throughput.png", f"{out}/bench-latency-p99.png")


if __name__ == "__main__":
    main()
