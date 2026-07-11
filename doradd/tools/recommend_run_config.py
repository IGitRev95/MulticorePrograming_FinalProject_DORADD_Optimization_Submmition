#!/usr/bin/env python3
"""Recommend the safest DORADD benchmark configuration for this machine.

This script checks:
- RAM and cgroup memory limits
- transparent huge page status
- hugetlb summary from /proc/meminfo
- RLIMIT_AS (if present)

It then estimates the memory footprint of YCSB and TPCC using the constants
currently hard-coded in the repository and recommends a safe TPCC warehouse
count for the current environment.
"""

from __future__ import annotations

import argparse
import json
import resource
from dataclasses import dataclass
from pathlib import Path
from typing import Optional

PAGE_SIZE = 1024
GIB = 1024 ** 3
MIB = 1024 ** 2

# Current repo constants from doradd/app/tpcc/constants.hpp
TPCC_NUM_TRANSACTIONS = 3200 * 2
TPCC_MAX_ORDER_TRANSACTIONS = (TPCC_NUM_TRANSACTIONS // 10) * 6
TPCC_NUM_WAREHOUSES = 1
TPCC_NUM_ITEMS = 100000
TPCC_DISTRICTS_PER_WAREHOUSE = 10
TPCC_CUSTOMERS_PER_DISTRICT = 3000
TPCC_INITIAL_ORDERS_PER_DISTRICT = 3000
TPCC_INITIAL_NEW_ORDERS_PER_DISTRICT = 900

# YCSB constants from doradd/app/ycsb/constants.hpp
YCSB_DB_SIZE = 10_000_000


@dataclass
class EnvironmentInfo:
    mem_total: Optional[int]
    mem_available: Optional[int]
    cgroup_limit: Optional[int]
    rlimit_as: Optional[int]
    thp_enabled: Optional[str]
    thp_defrag: Optional[str]
    hugepages_total: Optional[int]
    hugepages_free: Optional[int]
    hugepages_size_bytes: Optional[int]


@dataclass
class Footprint:
    total_bytes: int
    fixed_bytes: int
    variable_bytes_per_warehouse: int
    total_rows: int


def read_text(path: Path) -> Optional[str]:
    try:
        return path.read_text(encoding="utf-8").strip()
    except OSError:
        return None


def parse_proc_meminfo() -> dict[str, int]:
    info: dict[str, int] = {}
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as handle:
            for line in handle:
                parts = line.split()
                if len(parts) < 2:
                    continue
                key = parts[0].rstrip(":")
                value = int(parts[1])
                unit = parts[2] if len(parts) > 2 else ""
                if unit == "kB":
                    value *= 1024
                info[key] = value
    except OSError:
        pass
    return info


def read_cgroup_limit() -> Optional[int]:
    candidates = [
        Path("/sys/fs/cgroup/memory.max"),
        Path("/sys/fs/cgroup/memory/memory.limit_in_bytes"),
    ]
    for candidate in candidates:
        text = read_text(candidate)
        if not text or text == "max":
            continue
        try:
            limit = int(text)
        except ValueError:
            continue
        # cgroup v1 often reports a very large integer when the limit is unset.
        if limit >= 1 << 60:
            continue
        return limit
    return None


def read_rlimit_as() -> Optional[int]:
    try:
        soft, hard = resource.getrlimit(resource.RLIMIT_AS)
    except (AttributeError, ValueError, OSError):
        return None
    candidates = [value for value in (soft, hard) if value not in (-1, resource.RLIM_INFINITY)]
    if not candidates:
        return None
    return min(candidates)


def read_thp_status() -> tuple[Optional[str], Optional[str]]:
    enabled = read_text(Path("/sys/kernel/mm/transparent_hugepage/enabled"))
    defrag = read_text(Path("/sys/kernel/mm/transparent_hugepage/defrag"))
    return enabled, defrag


def read_hugepages_info(meminfo: dict[str, int]) -> tuple[Optional[int], Optional[int], Optional[int]]:
    total = meminfo.get("HugePages_Total")
    free = meminfo.get("HugePages_Free")
    size_bytes = meminfo.get("Hugepagesize")
    return total, free, size_bytes


def compute_tpcc_footprint(warehouses: int) -> Footprint:
    max_order_transactions = TPCC_MAX_ORDER_TRANSACTIONS

    tsize_item = TPCC_NUM_ITEMS
    tsize_warehouse = warehouses
    tsize_district = warehouses * TPCC_DISTRICTS_PER_WAREHOUSE
    tsize_customer = warehouses * TPCC_DISTRICTS_PER_WAREHOUSE * TPCC_CUSTOMERS_PER_DISTRICT
    tsize_stock = warehouses * 100000
    tsize_history = warehouses * TPCC_DISTRICTS_PER_WAREHOUSE * TPCC_CUSTOMERS_PER_DISTRICT
    tsize_order = warehouses * TPCC_DISTRICTS_PER_WAREHOUSE * (
        TPCC_INITIAL_ORDERS_PER_DISTRICT + max_order_transactions
    ) * 30
    tsize_new_order = warehouses * TPCC_DISTRICTS_PER_WAREHOUSE * (
        TPCC_INITIAL_NEW_ORDERS_PER_DISTRICT + max_order_transactions
    ) * 30
    tsize_order_line = tsize_order * 30

    total_rows = (
        tsize_item
        + tsize_warehouse
        + tsize_district
        + (2 * tsize_customer)
        + tsize_stock
        + tsize_history
        + tsize_order
        + tsize_order_line
        + tsize_new_order
    )

    # The runtime allocates 1024 bytes per row in the benchmark entry points.
    total_bytes = total_rows * PAGE_SIZE
    fixed_bytes = tsize_item * PAGE_SIZE
    variable_rows_per_warehouse = total_rows - tsize_item
    variable_bytes_per_warehouse = variable_rows_per_warehouse * PAGE_SIZE

    return Footprint(
        total_bytes=total_bytes,
        fixed_bytes=fixed_bytes,
        variable_bytes_per_warehouse=variable_bytes_per_warehouse,
        total_rows=total_rows,
    )


def compute_ycsb_footprint(db_size: int = YCSB_DB_SIZE) -> int:
    return db_size * PAGE_SIZE


def max_ycsb_db_size(usable_budget: int) -> int:
    return max(0, usable_budget // PAGE_SIZE)


def choose_budget(env: EnvironmentInfo, reserve_fraction: float) -> tuple[Optional[int], Optional[int], str]:
    candidates: list[tuple[str, int]] = []
    if env.mem_available is not None:
        candidates.append(("MemAvailable", env.mem_available))
    if env.cgroup_limit is not None:
        candidates.append(("cgroup limit", env.cgroup_limit))
    if env.rlimit_as is not None:
        candidates.append(("RLIMIT_AS", env.rlimit_as))

    if not candidates:
        return None, None, "no limit detected"

    source, raw_budget = min(candidates, key=lambda item: item[1])
    usable_budget = int(raw_budget * reserve_fraction)
    return usable_budget, raw_budget, source


def format_bytes(value: Optional[int]) -> str:
    if value is None:
        return "n/a"
    if value >= GIB:
        return f"{value / GIB:.2f} GiB"
    if value >= MIB:
        return f"{value / MIB:.2f} MiB"
    if value >= 1024:
        return f"{value / 1024:.2f} KiB"
    return f"{value} B"


def max_tpcc_warehouses(usable_budget: int) -> int:
    footprint_one = compute_tpcc_footprint(1)
    if usable_budget <= footprint_one.fixed_bytes:
        return 0
    per_warehouse = footprint_one.variable_bytes_per_warehouse
    return max(0, (usable_budget - footprint_one.fixed_bytes) // per_warehouse)


def recommend_tpcc_layout(env: EnvironmentInfo) -> str:
    thp_text = (env.thp_enabled or "").lower()
    if "always" in thp_text:
        return "single-table is acceptable, but split-table is still safer if memory is fragmented"
    if "madvise" in thp_text:
        return "split-table is preferred on this machine"
    return "split-table is preferred; THP promotion looks weak here"


def main() -> int:
    parser = argparse.ArgumentParser(description="Recommend DORADD runtime configuration for the current machine.")
    parser.add_argument(
        "--benchmark",
        choices=("both", "ycsb", "tpcc"),
        default="both",
        help="Limit output to one benchmark or show both",
    )
    parser.add_argument("--reserve-fraction", type=float, default=0.85, help="Use only this fraction of the tightest memory limit")
    parser.add_argument("--tpcc-warehouses", type=int, default=None, help="Evaluate a specific TPCC warehouse count")
    parser.add_argument("--ycsb-db-size", type=int, default=None, help="Evaluate a specific YCSB DB_SIZE")
    parser.add_argument("--json", action="store_true", help="Emit a machine-readable recommendation summary")
    args = parser.parse_args()

    meminfo = parse_proc_meminfo()
    env = EnvironmentInfo(
        mem_total=meminfo.get("MemTotal"),
        mem_available=meminfo.get("MemAvailable"),
        cgroup_limit=read_cgroup_limit(),
        rlimit_as=read_rlimit_as(),
        thp_enabled=read_thp_status()[0],
        thp_defrag=read_thp_status()[1],
        hugepages_total=read_hugepages_info(meminfo)[0],
        hugepages_free=read_hugepages_info(meminfo)[1],
        hugepages_size_bytes=read_hugepages_info(meminfo)[2],
    )

    usable_budget, raw_budget, limit_source = choose_budget(env, args.reserve_fraction)
    tpcc_current = compute_tpcc_footprint(TPCC_NUM_WAREHOUSES)
    ycsb_bytes = compute_ycsb_footprint()
    max_wh = max_tpcc_warehouses(usable_budget) if usable_budget is not None else None
    max_db_size = max_ycsb_db_size(usable_budget) if usable_budget is not None else None

    summary = {
        "environment": {
            "mem_total": env.mem_total,
            "mem_available": env.mem_available,
            "cgroup_limit": env.cgroup_limit,
            "rlimit_as": env.rlimit_as,
            "thp_enabled": env.thp_enabled,
            "thp_defrag": env.thp_defrag,
            "hugepages_total": env.hugepages_total,
            "hugepages_free": env.hugepages_free,
            "hugepages_size_bytes": env.hugepages_size_bytes,
        },
        "budget": {
            "limit_source": limit_source,
            "raw_limit": raw_budget,
            "usable_budget": usable_budget,
            "reserve_fraction": args.reserve_fraction,
        },
        "benchmarks": {
            "ycsb": {
                "current_db_size": YCSB_DB_SIZE,
                "current_footprint_bytes": ycsb_bytes,
                "max_db_size": max_db_size,
            },
            "tpcc": {
                "current_warehouses": TPCC_NUM_WAREHOUSES,
                "current_footprint_bytes": tpcc_current.total_bytes,
                "fixed_item_table_bytes": tpcc_current.fixed_bytes,
                "variable_bytes_per_warehouse": tpcc_current.variable_bytes_per_warehouse,
                "total_rows": tpcc_current.total_rows,
                "max_warehouses": max_wh,
            },
        },
    }

    if args.json:
        print(json.dumps(summary, indent=2, sort_keys=True))
        return 0

    print("DORADD environment summary")
    print(f"  MemTotal:        {format_bytes(env.mem_total)}")
    print(f"  MemAvailable:    {format_bytes(env.mem_available)}")
    print(f"  cgroup limit:    {format_bytes(env.cgroup_limit)}")
    print(f"  RLIMIT_AS:       {format_bytes(env.rlimit_as)}")
    print(f"  THP enabled:     {env.thp_enabled or 'n/a'}")
    print(f"  THP defrag:      {env.thp_defrag or 'n/a'}")
    print(f"  HugePages total: {env.hugepages_total if env.hugepages_total is not None else 'n/a'}")
    print(f"  HugePages free:  {env.hugepages_free if env.hugepages_free is not None else 'n/a'}")
    print(f"  Hugepage size:   {format_bytes(env.hugepages_size_bytes)}")
    print()

    if args.benchmark in ("both", "ycsb"):
        print("YCSB")
        print(f"  Current DB_SIZE: {YCSB_DB_SIZE}")
        print(f"  Current footprint: {format_bytes(ycsb_bytes)}")
        if usable_budget is not None:
            print(f"  Max safe DB_SIZE: {max_db_size}")
            if args.ycsb_db_size is not None:
                requested_footprint = compute_ycsb_footprint(args.ycsb_db_size)
                fits = requested_footprint <= usable_budget
                print(f"  Requested DB_SIZE: {args.ycsb_db_size}")
                print(f"  Requested footprint: {format_bytes(requested_footprint)}")
                print(f"  Fits within budget: {'yes' if fits else 'no'}")
        print()

    if args.benchmark in ("both", "tpcc"):
        print("TPCC")
        print(f"  Current warehouses: {TPCC_NUM_WAREHOUSES}")
        print(f"  Current footprint: {format_bytes(tpcc_current.total_bytes)}")
        print(f"  Fixed item table: {format_bytes(tpcc_current.fixed_bytes)}")
        print(f"  Variable per warehouse: {format_bytes(tpcc_current.variable_bytes_per_warehouse)}")
        print(f"  Rows per warehouse: {tpcc_current.total_rows - TPCC_NUM_ITEMS}")
        if usable_budget is not None:
            print(f"  Max safe warehouses: {max_wh}")
            if args.tpcc_warehouses is not None:
                requested = args.tpcc_warehouses
                requested_footprint = compute_tpcc_footprint(requested).total_bytes
                fits = requested_footprint <= usable_budget
                print(f"  Requested warehouses: {requested}")
                print(f"  Requested footprint: {format_bytes(requested_footprint)}")
                print(f"  Fits within budget: {'yes' if fits else 'no'}")
        print()

    if usable_budget is None:
        print("No usable memory limit could be determined, so a safe TPCC maximum could not be computed.")
        print("Recommendation: inspect MemAvailable, cgroup memory, and THP settings manually.")
        return 0

    print(f"Tightest limit source: {limit_source}")
    print(f"Raw limit:  {format_bytes(raw_budget)}")
    print(f"Budget used: {format_bytes(usable_budget)} (reserve fraction {args.reserve_fraction:.2f})")
    print()

    print("Recommendations")
    if args.benchmark in ("both", "ycsb"):
        print(f"  YCSB max DB_SIZE: {max_db_size}")
        if max_db_size is not None and max_db_size < YCSB_DB_SIZE:
            print("  YCSB: lower DB_SIZE before rebuilding if you want the benchmark to fit here.")
        else:
            print("  YCSB: current DB_SIZE should fit within the detected budget.")

    if args.benchmark in ("both", "tpcc"):
        if max_wh is None:
            print("  TPCC: could not compute a safe warehouse count.")
        elif max_wh <= 0:
            print("  TPCC: no warehouse count fits within the detected budget.")
            print("  TPCC: on this machine, the benchmark will likely need a larger environment or a smaller data set.")
        else:
            print(f"  TPCC max warehouses: {max_wh}")
            print(f"  TPCC layout advice: {recommend_tpcc_layout(env)}")

    print()
    print("If you later move to a larger machine, rerun this script and it will recalculate the limits automatically.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
