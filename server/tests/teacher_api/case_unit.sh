#!/usr/bin/env bash
set -euo pipefail
"$AQB_TEST_BIN_DIR/teacher_api_unit"
AI_DONATIONS_ENABLED=1 AI_BUDGET_MICRO_CNY_PER_TOKEN=2 "$AQB_TEST_BIN_DIR/quota_unit"
