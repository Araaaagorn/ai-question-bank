#!/usr/bin/env bash
# T0-2 并发正确性测试（T1-A~E 验收标准）：
# 二进制由 tests/run_tests.sh Phase 0 预编译（COMPILE_RULES 的 concurrency_unit 规则）。
# 独立编译运行方式见同目录 run.sh；测试 ↔ T1 工作项映射见 README.md。
set -euo pipefail
cd "$(dirname "$0")/../.."

"$AQB_TEST_BIN_DIR/concurrency_unit"
