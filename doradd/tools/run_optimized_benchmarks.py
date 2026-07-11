#!/usr/bin/env python3
"""Build and run the benchmarks that fit the current environment.

This is meant to be launched automatically from the devcontainer startup hook.
It uses recommend_run_config.py to detect the current machine budget and then:
- configures and builds the app
- generates the benchmark input logs
- runs YCSB if the current DB_SIZE fits
- runs TPCC if the current 1-warehouse build fits

The script is intentionally conservative: it runs the repository's current
benchmark sizes only when they fit the detected budget.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
APP_DIR = REPO_ROOT / "doradd" / "app"
BUILD_DIR = APP_DIR / "build"
TOOLS_DIR = REPO_ROOT / "doradd" / "tools"
RECOMMENDER = TOOLS_DIR / "recommend_run_config.py"


def run(command: list[str], cwd: Path | None = None) -> None:
    print(f"$ {' '.join(command)}")
    subprocess.run(command, cwd=str(cwd) if cwd is not None else None, check=True)


def capture_json(command: list[str], cwd: Path | None = None) -> dict:
    result = subprocess.run(
        command,
        cwd=str(cwd) if cwd is not None else None,
        check=True,
        text=True,
        capture_output=True,
    )
    return json.loads(result.stdout)


def available_cpus() -> list[int]:
    if hasattr(os, "sched_getaffinity"):
        cpus = sorted(os.sched_getaffinity(0))
        if cpus:
            return cpus
    count = os.cpu_count() or 1
    return list(range(count))


def taskset_prefix(cpus: list[int]) -> list[str]:
    if shutil.which("taskset") is None:
        return []
    return ["taskset", "-c", ",".join(str(cpu) for cpu in cpus)]


def main() -> int:
    summary = capture_json([sys.executable, str(RECOMMENDER), "--json"])
    budget = summary["budget"]["usable_budget"]
    ycsb_info = summary["benchmarks"]["ycsb"]
    tpcc_info = summary["benchmarks"]["tpcc"]

    cpus = available_cpus()
    core_cnt = max(1, len(cpus))
    taskset_cmd = taskset_prefix(cpus)

    print("Detected configuration")
    print(f"  available CPUs: {core_cnt}")
    print(f"  usable budget: {budget} bytes")
    print(f"  YCSB current DB_SIZE: {ycsb_info['current_db_size']} (max safe {ycsb_info['max_db_size']})")
    print(f"  TPCC current warehouses: {tpcc_info['current_warehouses']} (max safe {tpcc_info['max_warehouses']})")
    print()

    BUILD_DIR.mkdir(parents=True, exist_ok=True)

    run(
        [
            "cmake",
            "-S",
            str(APP_DIR),
            "-B",
            str(BUILD_DIR),
            "-GNinja",
            "-DCMAKE_BUILD_TYPE=Release",
            "-DCMAKE_CXX_FLAGS=-DRPC_LATENCY -DLOG_LATENCY",
        ],
        cwd=APP_DIR,
    )
    run(["cmake", "--build", str(BUILD_DIR), "-j", str(core_cnt)], cwd=APP_DIR)

    ycsb_log_dir = APP_DIR / "ycsb" / "gen-log"
    tpcc_log_dir = APP_DIR / "tpcc" / "gen-log"
    ycsb_log = ycsb_log_dir / "ycsb_uniform_no_cont.txt"
    tpcc_log = tpcc_log_dir / "tpcc.txt"

    run(["g++", "-O3", "generate_ycsb_zipf.cc", "-o", "generator"], cwd=ycsb_log_dir)
    run(["./generator", "-d", "uniform", "-c", "no_cont"], cwd=ycsb_log_dir)

    run([sys.executable, "generate_tpcc.py", "--warehouses", str(tpcc_info["current_warehouses"]), "--scalefactor", "1"], cwd=tpcc_log_dir)

    if ycsb_info["current_db_size"] <= ycsb_info["max_db_size"]:
        print("Running YCSB with the current configuration")
        run(
            taskset_cmd
            + [
                str(BUILD_DIR / "ycsb"),
                "-n",
                str(core_cnt),
                str(ycsb_log),
                "-i",
                "exp:4000",
            ],
            cwd=BUILD_DIR,
        )
    else:
        print("Skipping YCSB: current DB_SIZE does not fit the detected budget")

    if tpcc_info["current_warehouses"] <= tpcc_info["max_warehouses"] and tpcc_info["max_warehouses"] > 0:
        print("Running TPCC with the current configuration")
        run(
            taskset_cmd
            + [
                str(BUILD_DIR / "tpcc"),
                "-n",
                str(core_cnt),
                str(tpcc_log),
                "-i",
                "exp:4000",
            ],
            cwd=BUILD_DIR,
        )
    else:
        print("Skipping TPCC: current 1-warehouse configuration does not fit the detected budget")

    print()
    print("Automatic benchmark startup finished")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
