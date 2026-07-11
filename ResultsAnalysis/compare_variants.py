#!/usr/bin/env python3
"""Compare DORADD read-read variants: parse each run's captured output into a
clear numeric table (stdout + CSV) and comparison graphs (throughput + tail
latency), with speedup vs baseline.

Each variant run (baseline / A / B / C) is one captured console log -- the
`mpp.out` the multicore server produces, or any file containing the ycsb run's
stdout. That output has:
  - throughput lines:  `spawn - <float> tx/s`  and  `exec - <float> tx/s`
  - latency samples:   lines that are a single integer (microseconds)
We take peak `exec tx/s` as throughput (-> Mrps) and the latency samples for
percentiles. Determinism/correctness is proven separately by det_check; this is
purely the performance comparison for the writeup graphs.

Usage:
  # label=path per variant (order defines chart order; 'baseline' is the ref)
  python3 compare_variants.py \
      baseline=results/baseline.out \
      A=results/A.out B=results/B.out C=results/C.out \
      --out-prefix figs/readcont

  # or point at a directory of <label>.out files
  python3 compare_variants.py --dir results/read_cont --out-prefix figs/readcont

Outputs: <prefix>_summary.csv, <prefix>_throughput.png, <prefix>_latency.png
(PNGs require matplotlib; the CSV + table always print.)
"""
import argparse
import csv
import re
import sys
from pathlib import Path

EXEC_RE = re.compile(r"exec\s*-\s*([0-9]+(?:\.[0-9]+)?)\s*tx/s")
SPAWN_RE = re.compile(r"spawn\s*-\s*([0-9]+(?:\.[0-9]+)?)\s*tx/s")
INT_RE = re.compile(r"^[0-9]+$")


def parse_run(path):
    """Return dict with peak exec throughput (tx/s) and latency samples (us)."""
    exec_tps, spawn_tps, latencies = [], [], []
    for raw in Path(path).read_text(errors="ignore").splitlines():
        line = raw.strip()
        m = EXEC_RE.search(line)
        if m:
            exec_tps.append(float(m.group(1)))
            continue
        m = SPAWN_RE.search(line)
        if m:
            spawn_tps.append(float(m.group(1)))
            continue
        if INT_RE.match(line):
            latencies.append(int(line))
    return {
        "exec_tps": max(exec_tps) if exec_tps else None,
        "spawn_tps": max(spawn_tps) if spawn_tps else None,
        "latencies": latencies,
    }


def pctl(vals, p):
    if not vals:
        return None
    s = sorted(vals)
    i = int(round((len(s) - 1) * p / 100.0))
    return s[max(0, min(i, len(s) - 1))]


def summarize(name, run):
    lat = run["latencies"]
    tps = run["exec_tps"]
    return {
        "variant": name,
        "throughput_Mrps": (tps / 1e6) if tps else None,
        "samples": len(lat),
        "lat_avg_us": (sum(lat) / len(lat)) if lat else None,
        "lat_p50_us": pctl(lat, 50),
        "lat_p95_us": pctl(lat, 95),
        "lat_p99_us": pctl(lat, 99),
    }


def fmt(v, nd=3):
    return "-" if v is None else f"{v:.{nd}f}"


def print_table(rows, ref="baseline"):
    ref_tp = next((r["throughput_Mrps"] for r in rows if r["variant"] == ref), None)
    header = ["variant", "Mrps", "vs base", "p50 us", "p95 us", "p99 us", "avg us", "n"]
    widths = [10, 8, 8, 9, 9, 9, 9, 8]
    line = "  ".join(h.ljust(w) for h, w in zip(header, widths))
    print("\n" + line)
    print("  ".join("-" * w for w in widths))
    for r in rows:
        speed = "-"
        if ref_tp and r["throughput_Mrps"]:
            speed = f"{r['throughput_Mrps'] / ref_tp:.2f}x"
        cells = [
            r["variant"], fmt(r["throughput_Mrps"]), speed,
            fmt(r["lat_p50_us"], 1), fmt(r["lat_p95_us"], 1),
            fmt(r["lat_p99_us"], 1), fmt(r["lat_avg_us"], 1), str(r["samples"]),
        ]
        print("  ".join(str(c).ljust(w) for c, w in zip(cells, widths)))
    print()


def write_csv(rows, path):
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    print(f"wrote {path}")


def make_graphs(rows, prefix):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception as e:
        print(f"(matplotlib unavailable: {e} -- skipping graphs; CSV still written)")
        return
    names = [r["variant"] for r in rows]

    # Throughput bar chart
    tps = [r["throughput_Mrps"] or 0 for r in rows]
    fig, ax = plt.subplots(figsize=(6, 4))
    bars = ax.bar(names, tps, color="#3b7dd8")
    ax.set_ylabel("Throughput (Mrps)")
    ax.set_title("DORADD read-read: throughput by variant")
    for b, v in zip(bars, tps):
        ax.text(b.get_x() + b.get_width() / 2, v, f"{v:.2f}", ha="center", va="bottom", fontsize=9)
    fig.tight_layout()
    Path(prefix).parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(f"{prefix}_throughput.png", dpi=140)
    print(f"wrote {prefix}_throughput.png")

    # Latency percentiles grouped bar chart
    metrics = [("p50", "lat_p50_us"), ("p95", "lat_p95_us"), ("p99", "lat_p99_us")]
    fig, ax = plt.subplots(figsize=(7, 4))
    n = len(names)
    width = 0.25
    for i, (label, key) in enumerate(metrics):
        vals = [r[key] or 0 for r in rows]
        xs = [x + (i - 1) * width for x in range(n)]
        ax.bar(xs, vals, width=width, label=label)
    ax.set_xticks(range(n))
    ax.set_xticklabels(names)
    ax.set_ylabel("Latency (us)")
    ax.set_title("DORADD read-read: tail latency by variant")
    ax.legend()
    fig.tight_layout()
    fig.savefig(f"{prefix}_latency.png", dpi=140)
    print(f"wrote {prefix}_latency.png")


def main():
    ap = argparse.ArgumentParser(description="Compare DORADD variant run outputs")
    ap.add_argument("runs", nargs="*", help="label=path pairs (e.g. baseline=results/baseline.out)")
    ap.add_argument("--dir", help="directory of <label>.out files")
    ap.add_argument("--out-prefix", default="variant_comparison", help="output file prefix")
    ap.add_argument("--ref", default="baseline", help="reference variant for speedup")
    args = ap.parse_args()

    pairs = []
    if args.dir:
        for p in sorted(Path(args.dir).glob("*.out")):
            pairs.append((p.stem, p))
    for r in args.runs:
        if "=" not in r:
            sys.exit(f"expected label=path, got: {r}")
        label, path = r.split("=", 1)
        pairs.append((label, Path(path)))
    if not pairs:
        sys.exit("no runs given. Use label=path args or --dir.")

    rows = []
    for label, path in pairs:
        if not Path(path).exists():
            print(f"(skip {label}: {path} not found)")
            continue
        rows.append(summarize(label, parse_run(path)))
    if not rows:
        sys.exit("no readable run files.")

    print_table(rows, ref=args.ref)
    write_csv(rows, f"{args.out_prefix}_summary.csv")
    make_graphs(rows, args.out_prefix)


if __name__ == "__main__":
    main()
