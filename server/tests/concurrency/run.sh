#!/usr/bin/env bash
# T0-2 并发正确性测试：独立运行器（不接入 make test，改造前预期失败）。
# 用法：bash tests/concurrency/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."   # 进入 server/ 目录

BIN="/tmp/aqb_concurrency_unit_$$"

gcc -std=c11 -Iinclude -Ithird_party -O0 -Wall -Wextra -pthread \
    tests/concurrency/case_unit.c \
    src/db.c src/exams.c src/ids.c src/teacher_api.c src/kv_store.c src/auth.c third_party/cJSON.c \
    -lsqlite3 -lcrypto -lm -o "$BIN"

"$BIN"
rc=$?
rm -f "$BIN"
exit "$rc"
