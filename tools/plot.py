#!/usr/bin/env python3
"""Chart `ksim run --out` folders: CPU utilization and pending pods over simulated time.

    python3 tools/plot.py results/default results/ffd --out docs/img/

Each folder's timeline.csv becomes one line, labelled with the folder name. Writes
utilization.png and pending.png. Dev-only (matplotlib, see tools/requirements.txt).
"""

import argparse
import csv
import os
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

# Categorical slots in fixed order (validated palette, light surface). Never cycled: more
# runs than slots is an error, not a generated colour.
SERIES = ["#257de0", "#f47230", "#00b894", "#f2a600"]
SURFACE = "#ffffff"
TEXT_PRIMARY = "#191919"
TEXT_SECONDARY = "#666666"
GRID = "#e6e6e6"


def read_timeline(folder):
    with open(os.path.join(folder, "timeline.csv"), newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        sys.exit(f"{folder}/timeline.csv has no rows")
    return rows


def chart(runs, column, ylabel, path, scale=1.0, percent=False):
    fig, ax = plt.subplots(figsize=(8, 4.2), dpi=150)
    fig.patch.set_facecolor(SURFACE)
    ax.set_facecolor(SURFACE)
    span_ms = max(int(rows[-1]["time_ms"]) for _, rows in runs)
    unit_ms, unit = (3600000, "hours") if span_ms > 3 * 3600000 else (60000, "minutes")
    series = []
    for color, (name, rows) in zip(SERIES, runs):
        x = [int(r["time_ms"]) / unit_ms for r in rows]
        y = [float(r[column]) * scale for r in rows]
        ax.plot(x, y, color=color, linewidth=2, label=name, solid_capstyle="round")
        series.append((name, x[-1], y[-1]))
    # Direct labels at line ends, in text ink, unless two ends sit too close to read apart;
    # the legend above the plot carries identity either way.
    ends = sorted(y for _, _, y in series)
    y_range = max(ax.get_ylim()[1], 1e-9)
    if all(b - a > 0.06 * y_range for a, b in zip(ends, ends[1:])):
        for name, x_end, y_end in series:
            ax.annotate(name, (x_end, y_end), xytext=(6, 0), textcoords="offset points",
                        va="center", fontsize=9, color=TEXT_PRIMARY)
    ax.set_xlim(0, span_ms / unit_ms * 1.12)  # right-hand room for the end labels
    ax.set_xlabel(f"simulated time ({unit})", color=TEXT_SECONDARY)
    ax.set_ylabel(ylabel, color=TEXT_SECONDARY)
    if percent:
        ax.set_ylim(0, 100)
    else:
        ax.set_ylim(bottom=0)
    ax.grid(axis="y", color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
    for side in ("left", "bottom"):
        ax.spines[side].set_color(GRID)
    ax.tick_params(colors=TEXT_SECONDARY, labelsize=9)
    if len(runs) >= 2:  # above the plot, so it never covers data
        ax.legend(frameon=False, fontsize=9, labelcolor=TEXT_PRIMARY, loc="lower left",
                  bbox_to_anchor=(0, 1.01), ncol=len(runs))
    fig.tight_layout()
    fig.savefig(path, facecolor=SURFACE)
    plt.close(fig)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("runs", nargs="+", help="folders written by `ksim run --out`")
    ap.add_argument("--out", required=True, help="output folder for the PNGs")
    args = ap.parse_args(argv)
    if len(args.runs) > len(SERIES):
        sys.exit(f"at most {len(SERIES)} runs per chart; split into several charts")
    runs = [(os.path.basename(os.path.normpath(r)), read_timeline(r)) for r in args.runs]
    os.makedirs(args.out, exist_ok=True)
    chart(runs, "cpu_util", "CPU allocated (%)", os.path.join(args.out, "utilization.png"), scale=100, percent=True)
    chart(runs, "pending_pods", "pending pods", os.path.join(args.out, "pending.png"))
    print(f"wrote utilization.png and pending.png to {args.out}")


if __name__ == "__main__":
    main()
