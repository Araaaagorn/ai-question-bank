#!/usr/bin/env bash
# 对话节点/通知/个人中心存储层单元测试
set -euo pipefail
cd "$(dirname "$0")/../.."

GREEN='\033[0;32m'; RED='\033[0;31m'; NC='\033[0m'
BIN="${AQB_TEST_BIN_DIR:?缺少 AQB_TEST_BIN_DIR（请通过 run_tests.sh 执行）}/conversation_store_unit"
if [ ! -x "$BIN" ]; then
    echo -e "  ${RED}[FAIL] 测试二进制不存在: $BIN${NC}"
    exit 1
fi
if "$BIN"; then
    echo -e "  ${GREEN}[PASS] 对话节点与通知存储测试全部通过${NC}"
else
    echo -e "  ${RED}[FAIL] 对话节点与通知存储测试存在失败${NC}"
    exit 1
fi
