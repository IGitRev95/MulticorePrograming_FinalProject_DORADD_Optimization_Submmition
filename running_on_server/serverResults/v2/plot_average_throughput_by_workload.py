#!/usr/bin/env python3
"""Plot mean throughput by optimization method for each YCSB workload.

The script expects a summary CSV with at least these columns:
  - TestNum
  - OptimizationType
  - YCSB_Workload
  - AverageThroughput(tx/s)

For each workload, it averages throughput across all tests per optimization
method, writes an aggregated CSV, and saves one comparison plot.

Usage:
  python plot_average_throughput_by_workload.py \
      --input results_summary.csv \
      --output-dir plots

Outputs:
  - aggregated_throughput_by_workload.csv
  - throughput_by_workload_<workload>.png
"""

from __future__ import annotations

import argparse
import csv
import re
import sys
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path
from statistics import mean

REQUIRED_COLUMNS = [
    "TestNum",
    "OptimizationType",
    "YCSB_Workload",
    "AverageThroughput(tx/s)",
]

PREFERRED_OPTIMIZATION_ORDER = [
    "Baseline",
    "A-READ_COALESCE",
    "B-MVCC",
    "C-RW_LEASE",
]


@dataclass(frozen=True)
class AggregatedRow:
    workload: str
    optimization_type: str
    test_count: int
    mean_throughput: float


def sanitize_filename(value: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "_", value.strip())
    cleaned = cleaned.strip("_")
    return cleaned or "workload"


def load_rows(input_path: Path) -> list[dict[str, str]]:
    with input_path.open(newline="", encoding="utf-8-sig") as handle:
        reader = csv.DictReader(handle)
        if reader.fieldnames is None:
            raise ValueError("input CSV has no header row")

        missing = [column for column in REQUIRED_COLUMNS if column not in reader.fieldnames]
        if missing:
            raise ValueError(f"missing required columns: {', '.join(missing)}")

        return list(reader)


def aggregate_rows(rows: list[dict[str, str]]) -> list[AggregatedRow]:
    grouped: dict[tuple[str, str], list[float]] = defaultdict(list)
    workload_order: list[str] = []
    optimization_order: list[str] = []

    seen_workloads: set[str] = set()
    seen_optimizations: set[str] = set()

    for row in rows:
        workload = row["YCSB_Workload"].strip()
        optimization_type = row["OptimizationType"].strip()
        throughput_raw = row["AverageThroughput(tx/s)"]

        if workload not in seen_workloads:
            seen_workloads.add(workload)
            workload_order.append(workload)
        if optimization_type not in seen_optimizations:
            seen_optimizations.add(optimization_type)
            optimization_order.append(optimization_type)

        try:
            throughput = float(throughput_raw)
        except ValueError as exc:
            raise ValueError(
                f"invalid throughput value {throughput_raw!r} for workload={workload!r}, optimization={optimization_type!r}"
            ) from exc

        grouped[(workload, optimization_type)].append(throughput)

    ordered_optimizations = [
        optimization
        for optimization in PREFERRED_OPTIMIZATION_ORDER
        if optimization in seen_optimizations
    ]
    ordered_optimizations.extend(
        optimization for optimization in optimization_order if optimization not in ordered_optimizations
    )

    aggregated: list[AggregatedRow] = []
    for workload in workload_order:
        for optimization_type in ordered_optimizations:
            key = (workload, optimization_type)
            if key not in grouped:
                continue
            values = grouped[key]
            aggregated.append(
                AggregatedRow(
                    workload=workload,
                    optimization_type=optimization_type,
                    test_count=len(values),
                    mean_throughput=mean(values),
                )
            )

    return aggregated


def write_aggregated_csv(rows: list[AggregatedRow], output_path: Path) -> None:
    output_path.parent.mkdir(parents=True, exist_ok=True)
    with output_path.open("w", newline="", encoding="utf-8") as handle:
        writer = csv.writer(handle)
        writer.writerow([
            "YCSB_Workload",
            "OptimizationType",
            "TestCount",
            "MeanThroughput(tx/s)",
        ])
        for row in rows:
            writer.writerow([
                row.workload,
                row.optimization_type,
                row.test_count,
                f"{row.mean_throughput:.6f}",
            ])


def group_by_workload(rows: list[AggregatedRow]) -> dict[str, list[AggregatedRow]]:
    grouped: dict[str, list[AggregatedRow]] = defaultdict(list)
    for row in rows:
        grouped[row.workload].append(row)
    return grouped


def plot_workload(rows: list[AggregatedRow], output_path: Path, title_prefix: str, dpi: int) -> None:
    try:
        import matplotlib

        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception as exc:
        raise RuntimeError(f"matplotlib is required to generate plots: {exc}") from exc

    optimizations = [row.optimization_type for row in rows]
    means = [row.mean_throughput for row in rows]
    counts = [row.test_count for row in rows]

    fig, ax = plt.subplots(figsize=(max(7, 1.4 * len(rows)), 4.8))
    bars = ax.bar(optimizations, means, color="#2f6fd6")

    ax.set_xlabel("Optimization Type")
    ax.set_ylabel("Average Throughput (tx/s)")
    ax.set_title(f"{title_prefix}: {rows[0].workload}")
    ax.tick_params(axis="x", rotation=20)
    ax.grid(axis="y", alpha=0.25)

    for bar, mean_value, count in zip(bars, means, counts):
        ax.text(
            bar.get_x() + bar.get_width() / 2,
            bar.get_height(),
            f"{mean_value:,.1f}\n(n={count})",
            ha="center",
            va="bottom",
            fontsize=8,
        )

    fig.tight_layout()
    output_path.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(output_path, dpi=dpi)
    plt.close(fig)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Average throughput across tests and plot one comparison chart per YCSB workload."
    )
    parser.add_argument(
        "--input",
        required=True,
        type=Path,
        help="Path to the summary CSV file.",
    )
    parser.add_argument(
        "--output-dir",
        default=None,
        type=Path,
        help="Directory for plots and the aggregated CSV. Defaults to the input file directory.",
    )
    parser.add_argument(
        "--output-csv",
        default="aggregated_throughput_by_workload.csv",
        help="Name of the aggregated CSV file written inside the output directory.",
    )
    parser.add_argument(
        "--plot-prefix",
        default="throughput_by_workload_",
        help="Filename prefix for generated plots inside the output directory.",
    )
    parser.add_argument(
        "--title-prefix",
        default="Average Throughput by Optimization",
        help="Prefix used in chart titles.",
    )
    parser.add_argument(
        "--dpi",
        type=int,
        default=150,
        help="Output image resolution.",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    input_path = args.input
    if not input_path.exists():
        print(f"input file not found: {input_path}", file=sys.stderr)
        return 1

    output_dir = args.output_dir if args.output_dir is not None else input_path.parent
    output_dir.mkdir(parents=True, exist_ok=True)

    try:
        rows = load_rows(input_path)
        aggregated_rows = aggregate_rows(rows)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    if not aggregated_rows:
        print("error: no rows were aggregated from the input CSV", file=sys.stderr)
        return 1

    aggregated_csv_path = output_dir / args.output_csv
    write_aggregated_csv(aggregated_rows, aggregated_csv_path)

    grouped = group_by_workload(aggregated_rows)
    for workload, workload_rows in grouped.items():
        plot_name = f"{args.plot_prefix}{sanitize_filename(workload)}.png"
        plot_path = output_dir / plot_name
        try:
            plot_workload(workload_rows, plot_path, args.title_prefix, args.dpi)
        except RuntimeError as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 1
        print(f"wrote {plot_path}")

    print(f"wrote {aggregated_csv_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())