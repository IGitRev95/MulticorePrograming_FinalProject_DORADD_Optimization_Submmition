#!/bin/bash
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

bash "$repo_root/.devcontainer/setup.sh"
python3 "$repo_root/doradd/tools/run_optimized_benchmarks.py"
