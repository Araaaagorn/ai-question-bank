#!/usr/bin/env bash
# T0-2 并发正确性测试：独立运行器（与 make test 中 Phase 1 的
# tests/concurrency/case_unit.sh 等价，便于单组复跑/本地验证）。
# 用法：bash tests/concurrency/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."   # 进入 server/ 目录

BIN="/tmp/aqb_concurrency_unit_$$"

gcc -std=c11 -Iinclude -Ithird_party -O0 -Wall -Wextra -pthread \
    tests/concurrency/case_unit.c \
    src/db.c src/password.c src/ids.c src/exams.c src/teacher_api.c src/quota.c src/conversations.c src/kv_store.c src/auth.c src/session_store.c third_party/cJSON.c \
    -lsqlite3 -lcrypto -l:libargon2.so.1 -pthread -lpthread -lm -o "$BIN"

"$BIN"
rc=$?
rm -f "$BIN"
exit "$rc"
