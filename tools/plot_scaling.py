#!/usr/bin/env python3
"""Chart the CSV printed by ksim_throughput: pods/s, P50 and P99 by thread count.

    ksim_throughput > results/throughput.csv
    python3 tools/plot_scaling.py results/throughput.csv --out docs/img/scaling.png

Dev-only (matplotlib, see tools/requirements.txt).
"""

import argparse
import csv
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

from plot import GRID, SERIES, SURFACE, TEXT_PRIMARY, TEXT_SECONDARY  # noqa: E402

PANELS = [("pods_per_s", "pods placed per second"), ("p50_us", "P50 decision (µs)"), ("p99_us", "P99 decision (µs)")]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("csv")
    ap.add_argument("--out", required=True)
    args = ap.parse_args(argv)
    with open(args.csv, newline="") as f:
        rows = list(csv.DictReader(f))
    clusters = list(dict.fromkeys(r["nodes"] for r in rows))
    if not rows or len(clusters) > len(SERIES):
        sys.exit(f"need 1 to {len(SERIES)} cluster sizes, got {len(clusters)}")
    threads = list(dict.fromkeys(r["threads"] for r in rows))

    fig, axes = plt.subplots(1, len(PANELS), figsize=(10, 3.6), dpi=150)
    fig.patch.set_facecolor(SURFACE)
    for ax, (column, title) in zip(axes, PANELS):
        for color, nodes in zip(SERIES, clusters):
            y = [float(r[column]) for r in rows if r["nodes"] == nodes]
            # Threads as evenly spaced steps: each one doubles the last.
            ax.plot(range(len(y)), y, color=color, linewidth=2, marker="o", markersize=8, markeredgecolor=SURFACE,
                    markeredgewidth=2, label=f"{int(nodes):,} nodes")
            for i in (0, len(y) - 1):  # the two ends are the comparison
                steep = i == 0 and y[1] > 1.2 * y[0] and y[0] > 0.2 * max(float(r[column]) for r in rows)
                ax.annotate(f"{y[i]:,.0f}", (i, y[i]), xytext=(0, -16 if steep else 8),  # below a line that climbs
                            textcoords="offset points", ha="center", fontsize=8, color=TEXT_PRIMARY)
        ax.set_facecolor(SURFACE)
        ax.set_title(title, fontsize=10, color=TEXT_PRIMARY, loc="left")
        ax.set_xticks(range(len(threads)), threads)
        ax.set_xlim(-0.35, len(threads) - 0.65)
        ax.set_ylim(0, ax.get_ylim()[1] * 1.12)
        ax.yaxis.set_major_formatter("{x:,.0f}")
        ax.set_xlabel("threads", color=TEXT_SECONDARY)
        ax.grid(axis="y", color=GRID, linewidth=0.8)
        ax.set_axisbelow(True)
        for side in ("top", "right"):
            ax.spines[side].set_visible(False)
        for side in ("left", "bottom"):
            ax.spines[side].set_color(GRID)
        ax.tick_params(colors=TEXT_SECONDARY, labelsize=9)
    handles, labels = axes[0].get_legend_handles_labels()
    fig.legend(handles, labels, frameon=False, fontsize=9, labelcolor=TEXT_PRIMARY, loc="upper left", ncol=len(clusters))
    fig.tight_layout(rect=(0, 0, 1, 0.92))
    fig.savefig(args.out, facecolor=SURFACE)
    print(f"wrote {args.out}")


if __name__ == "__main__":
    main()
