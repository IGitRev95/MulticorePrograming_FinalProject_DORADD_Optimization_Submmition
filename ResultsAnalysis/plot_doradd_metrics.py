#!/usr/bin/env python3
import argparse
import re
from pathlib import Path

import matplotlib.pyplot as plt

FLOAT_RE = re.compile(r"^[+-]?(?:\d+\.\d*|\.\d+|\d+)(?:[eE][+-]?\d+)?$")
INT_RE = re.compile(r"^[+-]?\d+$")

# Ruuning example:
# python3 plot_doradd_metrics.py app/build/results/ycsb_uniform_no_cont-latency.log --out ycsb_metrics.png

def parse_log(path):
    throughput = []
    latency = []
    pairs = []

    for raw_line in Path(path).read_text(errors="ignore").splitlines():
        line = raw_line.strip()
        if not line:
            continue

        parts = line.split()

        if len(parts) == 1:
            token = parts[0]
            if FLOAT_RE.match(token):
                if "." in token or "e" in token.lower():
                    throughput.append(float(token))
                else:
                    latency.append(int(token))
            continue

        if len(parts) == 2 and INT_RE.match(parts[0]) and INT_RE.match(parts[1]):
            pairs.append((int(parts[0]), int(parts[1])))

    return throughput, latency, pairs


def percentile(values, p):
    if not values:
        return None
    values = sorted(values)
    idx = int(round((len(values) - 1) * p / 100.0))
    return values[max(0, min(idx, len(values) - 1))]


def moving_average(values, window):
    if not values:
        return []
    window = max(1, min(window, len(values)))
    out = []
    s = 0.0
    for i, v in enumerate(values):
        s += v
        if i >= window:
            s -= values[i - window]
        if i >= window - 1:
            out.append(s / window)
    return out


def main():
    parser = argparse.ArgumentParser(
        description="Plot DORADD YCSB latency and throughput outputs"
    )
    parser.add_argument("logfile", help="Mixed latency/throughput log file")
    parser.add_argument(
        "--out",
        default="doradd_metrics.png",
        help="Output image file, default: doradd_metrics.png",
    )
    parser.add_argument(
        "--window",
        type=int,
        default=200,
        help="Moving-average window for latency plot",
    )
    args = parser.parse_args()

    throughput, latency, pairs = parse_log(args.logfile)

    if not throughput and not latency and not pairs:
        raise SystemExit("No numeric data found in the log file.")

    fig, axes = plt.subplots(2, 1, figsize=(12, 9), constrained_layout=True)

    if throughput:
        x = [(i + 1) * 1_000_000 for i in range(len(throughput))]
        axes[0].plot(x, throughput, marker="o", linewidth=1.5)
        axes[0].set_title("Throughput over time")
        axes[0].set_xlabel("Completed transactions")
        axes[0].set_ylabel("Throughput (txn/s)")
        axes[0].grid(True, alpha=0.3)
    else:
        axes[0].set_visible(False)

    if latency:
        avg_latency = sum(latency) / len(latency)
        p50 = percentile(latency, 50)
        p95 = percentile(latency, 95)
        p99 = percentile(latency, 99)

        smooth = moving_average(latency, args.window)
        x2 = list(range(len(smooth)))

        axes[1].plot(
            x2,
            smooth,
            linewidth=1.5,
            label=f"Moving average, window={min(args.window, len(latency))}",
        )
        axes[1].hist(latency, bins=60, alpha=0.35, density=False, label="Histogram")

        axes[1].set_title(
            "Latency samples"
            + (
                f"  avg={avg_latency:.1f} us, "
                f"p50={p50} us, p95={p95} us, p99={p99} us"
                if p50 is not None
                else ""
            )
        )
        axes[1].set_xlabel("Sample index / latency bins")
        axes[1].set_ylabel("Latency (us) / count")
        axes[1].grid(True, alpha=0.3)
        axes[1].legend()
    elif pairs:
        exec_times = [a for a, _ in pairs]
        txn_times = [b for _, b in pairs]
        axes[1].scatter(exec_times, txn_times, s=8, alpha=0.5)
        axes[1].set_title("Scheduler overhead pairs")
        axes[1].set_xlabel("Execution time")
        axes[1].set_ylabel("Transaction time")
        axes[1].grid(True, alpha=0.3)
    else:
        axes[1].set_visible(False)

    fig.suptitle(Path(args.logfile).name)
    plt.savefig(args.out, dpi=200)
    print(f"saved {args.out}")


if __name__ == "__main__":
    main()