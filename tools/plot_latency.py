#!/usr/bin/env python3
"""Draw docs/latency.svg from a benchmark CSV. Standard library only.

Usage:
    obe_bench --csv results.csv        (run 3+ times, rows are appended)
    python tools/plot_latency.py results.csv docs/latency.svg

If a version has several rows (several runs), the median of each column is
used, which hides one-off noise from the operating system.
"""
import csv
import statistics
import sys
from collections import OrderedDict

TEXT = "#191919"
TEXT_2 = "#666666"
GRID = "#e5e5e5"
# One blue hue, light to dark: p50 -> p99 -> p99.9 (validated ordinal ramp).
P_COLORS = {"p50_ns": "#84b9f3", "p99_ns": "#2370cd", "p999_ns": "#0e3d7e"}
P_NAMES = {"p50_ns": "median (p50)", "p99_ns": "p99", "p999_ns": "p99.9"}
THROUGHPUT_COLOR = "#2370cd"


def load(path):
    rows = OrderedDict()
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            rows.setdefault(r["version"], []).append(r)
    out = OrderedDict()
    for version, rs in rows.items():
        out[version] = {k: statistics.median(float(r[k]) for r in rs)
                        for k in ("throughput_ops", "p50_ns", "p99_ns", "p999_ns")}
        out[version]["runs"] = len(rs)
    return out


def bar(x, y, w, h, color, title):
    """Horizontal bar, square at the baseline, 4px rounded at the data end."""
    r = min(4, w / 2, h / 2)
    d = (f"M{x:.1f},{y:.1f} H{x + w - r:.1f} Q{x + w:.1f},{y:.1f} {x + w:.1f},{y + r:.1f} "
         f"V{y + h - r:.1f} Q{x + w:.1f},{y + h:.1f} {x + w - r:.1f},{y + h:.1f} H{x:.1f} Z")
    return f'<path d="{d}" fill="{color}"><title>{title}</title></path>'


def nice_max(v):
    for mag in (1, 10, 100, 1000, 10000):
        for step in (1, 1.25, 1.5, 2, 2.5, 5):
            if step * mag * 4 >= v:
                return step * mag * 4, step * mag
    return v, v / 4


def main(src, dst):
    data = load(src)
    versions = list(data)
    W, row_h = 960, 64
    top = 70
    H = top + row_h * len(versions) + 60
    label_w = 150
    panel_w = 300
    x1 = label_w
    x2 = label_w + panel_w + 120
    s = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" '
         f'font-family="-apple-system,Segoe UI,Helvetica,Arial,sans-serif" font-size="13">',
         f'<rect width="{W}" height="{H}" fill="#ffffff"/>',
         f'<text x="{x1}" y="28" font-size="15" font-weight="600" fill="{TEXT}">Throughput (million requests/sec)</text>',
         f'<text x="{x1}" y="48" fill="{TEXT_2}">higher is better</text>',
         f'<text x="{x2}" y="28" font-size="15" font-weight="600" fill="{TEXT}">Latency per request (ns)</text>',
         f'<text x="{x2}" y="48" fill="{TEXT_2}">lower is better</text>']

    # Axes / gridlines.
    tmax, tstep = nice_max(max(d["throughput_ops"] for d in data.values()) / 1e6)
    lmax, lstep = nice_max(max(d["p999_ns"] for d in data.values()))
    y_axis_bottom = top + row_h * len(versions)
    for i in range(5):
        for x0, vmax, step in ((x1, tmax, tstep), (x2, lmax, lstep)):
            gx = x0 + panel_w * (i * step) / vmax
            s.append(f'<line x1="{gx:.1f}" y1="{top - 6}" x2="{gx:.1f}" y2="{y_axis_bottom}" stroke="{GRID}"/>')
            s.append(f'<text x="{gx:.1f}" y="{y_axis_bottom + 18}" text-anchor="middle" fill="{TEXT_2}">'
                     f'{i * step:g}</text>')

    for row, v in enumerate(versions):
        d = data[v]
        y = top + row * row_h
        s.append(f'<text x="{x1 - 12}" y="{y + row_h / 2 - 4}" text-anchor="end" fill="{TEXT}">{v}</text>')
        # Throughput: one bar, value labelled at its end.
        t = d["throughput_ops"] / 1e6
        tw = panel_w * t / tmax
        s.append(bar(x1, y + 14, tw, 22, THROUGHPUT_COLOR, f"{v}: {t:.1f} M req/s"))
        s.append(f'<text x="{x1 + tw + 6:.1f}" y="{y + 30}" fill="{TEXT}">{t:.1f}</text>')
        # Latency: three thin bars with a 2px gap.
        bh = 14
        for k, key in enumerate(P_COLORS):
            lw = panel_w * d[key] / lmax
            by = y + 4 + k * (bh + 2)
            s.append(bar(x2, by, lw, bh, P_COLORS[key], f"{v} {P_NAMES[key]}: {d[key]:.0f} ns"))
        s.append(f'<text x="{x2 + panel_w * d["p999_ns"] / lmax + 6:.1f}" y="{y + 4 + 2 * (bh + 2) + 11}" '
                 f'fill="{TEXT_2}">{d["p999_ns"]:.0f}</text>')

    # Legend for the three percentiles.
    lx = x2
    ly = H - 20
    for key, color in P_COLORS.items():
        s.append(f'<rect x="{lx}" y="{ly - 10}" width="12" height="12" rx="2" fill="{color}"/>')
        s.append(f'<text x="{lx + 18}" y="{ly}" fill="{TEXT}">{P_NAMES[key]}</text>')
        lx += 18 + 8 * len(P_NAMES[key]) + 20
    runs = min(d["runs"] for d in data.values())
    s.append(f'<text x="{x1}" y="{H - 20}" fill="{TEXT_2}">median of {runs} runs, 1M requests each</text>')
    s.append("</svg>")
    with open(dst, "w") as f:
        f.write("\n".join(s))
    print(f"wrote {dst}")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
