# C 后端（libmicrohttpd + SQLite + libcurl + cJSON）构建规则
# 目标（与根 Makefile 分派约定一致）：install lint test build run clean
# 系统级依赖（libmicrohttpd-dev/libcurl4-openssl-dev/libsqlite3-dev）
# 由 scripts/install_env.sh 安装，本 Makefile 只负责编译与测试。

SHELL := /bin/bash

CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=c11 -Iinclude -Ithird_party
LDLIBS := -lmicrohttpd -lcurl -lsqlite3 -lpthread -lm -lcrypto -l:libargon2.so.1

BIN := ai-question-bank-server
COMMON_SRCS := src/main.c src/config.c src/db.c src/db_pool.c src/http_server.c src/routes.c src/questions.c src/question_import.c src/submissions.c src/submission_schema.c src/conversations.c src/ai_client.c src/ai_access.c src/teacher_api.c src/quota.c src/teacher_api_routes.c src/auth.c src/session_store.c src/kv_store.c src/exams.c src/export.c src/export_job.c src/ids.c src/password.c src/accounts.c src/account_routes.c src/audit.c src/ai_transfer.c src/chat_executor.c src/ai_platform.c src/ai_queue.c src/ai_ops.c third_party/cJSON.c

SRCS := $(COMMON_SRCS) src/dev_seed.c
RELEASE_BIN := ai-question-bank-release
RELEASE_FLAGS := -DAQB_RELEASE -fstack-protector-strong -fPIE -pie -Wl,-z,relro,-z,now

.PHONY: install lint test build release test-release run clean

install: ## 系统依赖通过 scripts/install_env.sh 安装（无 pip/npm 包管理器依赖）
	@echo "C 后端无需安装依赖；请先执行: bash scripts/install_env.sh"

lint: ## 语法 + 语义检查（-fsyntax-only，配合 -Wall -Wextra）
	$(CC) $(CFLAGS) -fsyntax-only $(SRCS)

build: credential-check ## 编译生成 $(BIN)
	$(CC) $(CFLAGS) -o $(BIN) $(SRCS) $(LDLIBS)

release: ## 无预置数据，安装时通过 --init-admin 初始化
	$(CC) $(CFLAGS) $(RELEASE_FLAGS) -o $(RELEASE_BIN) $(COMMON_SRCS) src/release.c $(LDLIBS)
	$(CC) $(CFLAGS) $(RELEASE_FLAGS) -o credential-check tools/credential_check.c src/teacher_api.c src/quota.c src/auth.c src/session_store.c src/config.c src/conversations.c third_party/cJSON.c -lsqlite3 -lcrypto -lpthread -lm

credential-check: tools/credential_check.c src/teacher_api.c src/quota.c src/auth.c src/session_store.c src/config.c src/conversations.c
	$(CC) $(CFLAGS) -o $@ tools/credential_check.c src/teacher_api.c src/quota.c src/auth.c src/session_store.c src/config.c src/conversations.c third_party/cJSON.c -lsqlite3 -lcrypto -lpthread -lm

test-release: release ## 正式二进制独立校验（临时库，不调用外部 API）
	python3 -B tests/check_release.py ./$(RELEASE_BIN)

test: build ## 构建 + 运行全部测试（由 run_tests.sh 管理服务生命周期）
	bash tests/run_tests.sh --all

run: build ## 开发运行（http://localhost:8000，自动加载 .env）
	@if [ -f .env ]; then set -a; source .env; set +a; fi; ./$(BIN)

clean: ## 只清理构建产物，不删除数据库
	rm -f $(BIN) $(RELEASE_BIN) credential-check 2>/dev/null || true
