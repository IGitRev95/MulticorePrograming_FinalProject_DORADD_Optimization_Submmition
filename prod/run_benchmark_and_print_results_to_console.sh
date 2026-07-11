#!/bin/bash
# set -euo pipefail

# 1. Set default values (optional but recommended)
run_ycsb="true"
run_tpcc="false"
explicit_core_count="8"
explicit_core_set="4-11"
rr_flag=""
ycsb_workload="${YCSB_WORKLOAD:-no_cont}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --run-ycsb)
      # 1. Check if the value actually exists
      if [[ $# -lt 2 ]]; then
        echo "Error: $1 requires a value (true/false)." >&2
        exit 1
      fi
      # 2. Assign and shift safely
      run_ycsb="$2"
      shift 2
      ;;
      
    --run-tpcc)
      if [[ $# -lt 2 ]]; then
        echo "Error: $1 requires a value (true/false)." >&2
        exit 1
      fi
      run_tpcc="$2"
      shift 2
      ;;

	--rr-flag)
	  if [[ $# -lt 2 ]]; then
		echo "Error: $1 requires a value (-DRR_READ_COALESCE, -DRR_MVCC, or -DRR_RW_LEASE)." >&2
		exit 1
	  fi
	  rr_flag="$2"
	  shift 2
	  ;;

	--ycsb-workload)
	  if [[ $# -lt 2 ]]; then
		echo "Error: $1 requires a value (no_cont, read_cont, or cont)." >&2
		exit 1
	  fi
	  ycsb_workload="$2"
	  shift 2
	  ;;
	
	--explicit-core-count)
      if [[ $# -lt 2 ]]; then
        echo "Error: $1 " >&2
        exit 1
      fi
      explicit_core_count="$2"
      shift 2
      ;;

	--explicit-core-set)
      if [[ $# -lt 2 ]]; then
        echo "Error: $1 " >&2
        exit 1
      fi
      explicit_core_set="$2"
      shift 2
      ;;
      
    *)
      echo "Unknown argument: $1" >&2
      exit 1
      ;;
  esac
done

repo_root="/app/doradd"
app_dir="$repo_root/app"
build_dir="$app_dir/build"
ycsb_log_dir="$app_dir/ycsb/gen-log"
tpcc_log_dir="$app_dir/tpcc/gen-log"

request_arrival_pattern="${REQUEST_ARRIVAL_PATTERN:-exp}"
nano_sec_interval="${NANO_SEC_INTERVAL:-4000}"
core_cnt="${CORE_CNT:-$(nproc)}"
cpu_set="${CPU_SET:-}"

before_ycsb() {
	if [[ -n "${YCSB_BEFORE_CMD:-}" ]]; then
		bash -lc "$YCSB_BEFORE_CMD"
	fi
}

after_ycsb() {
	if [[ -n "${YCSB_AFTER_CMD:-}" ]]; then
		bash -lc "$YCSB_AFTER_CMD"
	fi
}

before_tpcc() {
	if [[ -n "${TPCC_BEFORE_CMD:-}" ]]; then
		bash -lc "$TPCC_BEFORE_CMD"
	fi
}

after_tpcc() {
	if [[ -n "${TPCC_AFTER_CMD:-}" ]]; then
		bash -lc "$TPCC_AFTER_CMD"
	fi
}

print_and_cleanup_log() {
	local log_path="$1"
	cat "$log_path"
	rm -f "$log_path"
}

taskset_prefix=()
if [[ -n "$cpu_set" ]] && command -v taskset >/dev/null 2>&1; then
	taskset_prefix=(taskset -c "$cpu_set")
fi

recommendation_file="$(mktemp)"
trap 'rm -f "$recommendation_file"' EXIT

python3 "$repo_root/tools/recommend_run_config.py" --json > "$recommendation_file"

read -r usable_budget ycsb_db_size ycsb_max_db_size tpcc_warehouses tpcc_max_warehouses <<< "$(python3 - "$recommendation_file" <<'PY'
import json
import sys
from pathlib import Path

summary = json.loads(Path(sys.argv[1]).read_text())
print(
		summary["budget"]["usable_budget"],
		summary["benchmarks"]["ycsb"]["current_db_size"],
		summary["benchmarks"]["ycsb"]["max_db_size"],
		summary["benchmarks"]["tpcc"]["current_warehouses"],
		summary["benchmarks"]["tpcc"]["max_warehouses"],
)
PY
)"

mkdir -p "$build_dir/results"

# for printing all console to file
# ----
# run_log="$build_dir/results/${request_arrival_pattern}:${nano_sec_interval}-run.log"
# exec > >(tee -a "$run_log") 2>&1

# echo "console transcript: $run_log"
# ----

echo -e "\n-------------------!!!!!!----------------------\n-------------------!!!!!!----------------------\n-------------------!!!!!!----------------------"

echo "running doradd benchmarks"
echo "------------------------------------------------"
echo "request arrival pattern: $request_arrival_pattern"
echo "nano sec interval: $nano_sec_interval"
echo "core count: $core_cnt"
echo "usable budget: $usable_budget bytes"
echo "YCSB current DB_SIZE: $ycsb_db_size (max safe $ycsb_max_db_size)"
echo "TPCC current warehouses: $tpcc_warehouses (max safe $tpcc_max_warehouses)"
echo "------------------------------------------------"

# Read-read variant flag (empty = baseline). Set exactly one of:
#   -DRR_READ_COALESCE (A) | -DRR_MVCC (B) | -DRR_RW_LEASE (C)
# via `docker run -e RR_FLAG=...`. B (-DRR_MVCC) also switches the generated log
# to the 168-byte Bohm CC-layer format, so the flag is threaded into BOTH the
# app build and the generator to keep the record layout consistent.
echo "Building with RR variant flag: '${rr_flag:-<baseline>}'"

cmake -S "$app_dir" -B "$build_dir" -GNinja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="-DRPC_LATENCY -DLOG_LATENCY $rr_flag"
cmake --build "$build_dir" -j "$core_cnt"

# YCSB workload mode (contention/ratio). Set via `docker run -e YCSB_WORKLOAD=...`:
#   no_cont   (default) ~80% reads, no contention
#   read_cont           ~80% reads, CONTENDED (hot keys) -- approach A's sweet spot
#   cont                all-writes, contended (Caracal-style)
echo "YCSB workload mode: $ycsb_workload"

pushd "$ycsb_log_dir" >/dev/null
g++ -o generator -O3 $rr_flag generate_ycsb_zipf.cc
./generator -d uniform -c "$ycsb_workload"
popd >/dev/null

if [[ "$tpcc_warehouses" -gt 0 && "$run_tpcc" == "true" ]]; then
	set -x
	python3 "$tpcc_log_dir/generate_tpcc.py" --warehouses "$tpcc_warehouses" --scalefactor 1
	set +x
fi

echo -e "\n-------------------!!!!!!----------------------\n-------------------!!!!!!----------------------\n-------------------!!!!!!----------------------"

# ruuning ycsb
if [[ "$run_ycsb" == "true" ]]; then
	if [[ "$ycsb_db_size" -le "$ycsb_max_db_size" ]]; then
		echo "running ycsb"
		before_ycsb
		pushd "$build_dir" >/dev/null
		echo "------------------------------------------------"
		echo "Running command:"
		set -x
		# "${taskset_prefix[@]}" ./ycsb -n "$core_cnt" ../ycsb/gen-log/ycsb_uniform_no_cont.txt -i "$request_arrival_pattern:$nano_sec_interval"
		# taskset -c "$cpu_set" ./ycsb -n "$core_cnt" ../ycsb/gen-log/ycsb_uniform_no_cont.txt -i "$request_arrival_pattern:$nano_sec_interval"
		# taskset -c 11-90 ./ycsb -n 80 ../ycsb/gen-log/ycsb_uniform_no_cont.txt -i "$request_arrival_pattern:$nano_sec_interval"
		taskset -c "$explicit_core_set" ./ycsb -n "$explicit_core_count" ../ycsb/gen-log/ycsb_uniform_"$ycsb_workload".txt -i "$request_arrival_pattern:$nano_sec_interval"
		set +x
		popd >/dev/null
		echo "------------------------------------------------"
		echo "printing ycsb results to console"
		# print_and_cleanup_log "$build_dir/results/$request_arrival_pattern:$nano_sec_interval-latency.log"
		echo -e "\nFinish --- printing ycsb results to console"
		after_ycsb
	else
		echo "skipping ycsb: current DB_SIZE does not fit the detected budget"
	fi
fi

echo -e "\n-------------------!!!!!!----------------------\n-------------------!!!!!!----------------------\n-------------------!!!!!!----------------------"

# ruuning ycsb
if [[ "$run_tpcc" == "true" ]]; then
	if [[ "$tpcc_warehouses" -gt 0 && "$tpcc_warehouses" -le "$tpcc_max_warehouses" ]]; then
		echo "running tpcc"
		before_tpcc
		pushd "$build_dir" >/dev/null
		echo "------------------------------------------------"
		echo "Running command:"
		set -x
		# "${taskset_prefix[@]}" ./tpcc -n "$core_cnt" ../tpcc/gen-log/tpcc.txt -i "$request_arrival_pattern:$nano_sec_interval"
		taskset -c "$explicit_core_set" ./tpcc -n "$explicit_core_count" ../tpcc/gen-log/tpcc.txt -i "$request_arrival_pattern:$nano_sec_interval"
		set +x
		popd >/dev/null
		echo "------------------------------------------------"
		echo "printing tpcc results to console"
		# print_and_cleanup_log "$build_dir/results/$request_arrival_pattern:$nano_sec_interval-latency.log"
		echo -e "\nFinish --- printing tpcc results to console"
		after_tpcc
	else
		echo "skipping tpcc: current configuration does not fit the detected budget"
	fi
fi

echo -e "\n-------------------!!!!!!----------------------\n-------------------!!!!!!----------------------\n-------------------!!!!!!----------------------"

echo "------Finished running------"