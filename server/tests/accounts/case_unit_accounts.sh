#!/usr/bin/env bash
# 自管两个 C 实例和临时库，在 run_tests.sh 的第一阶段执行。
set -euo pipefail
cd "$(dirname "$0")/../../.."
python3 -EB server/tests/accounts/check_accounts.py
python3 -EB scripts/bench_accounts.py --concurrency 24 --requests 240
