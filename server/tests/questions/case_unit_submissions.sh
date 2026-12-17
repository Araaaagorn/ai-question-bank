#!/usr/bin/env bash
# 两个服务实例共享独立临时库，避免故障注入和历史库迁移影响其他用例。
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 -EB tests/questions/check_submissions.py
