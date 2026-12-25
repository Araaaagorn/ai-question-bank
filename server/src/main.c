#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "release.h"
#include <curl/curl.h>
#include <sqlite3.h>

#include "config.h"
#include "db.h"
#include "db_pool.h"
#include "http_server.h"
#include "kv_store.h"
#include "ai_access.h"
#include "ai_client.h"
#include "teacher_api.h"
#include "exams.h"
#include "submissions.h"
#include "conversations.h"
#include "auth.h"
#include "audit.h"
#include "ai_platform.h"
#include "ai_queue.h"
#include "ai_ops.h"

int main(int argc, char **argv) {
    /* ids.c 的原子取号依赖 SQLite >= 3.35（RETURNING 语法）。启动时提前校验并明确
     * 拒绝低版本，避免在注册/建题/建卷时才暴露 SQL 语法错误。 */
    if (sqlite3_libversion_number() < 3035000) {
        fprintf(stderr, "✘ SQLite 版本过低：当前 %s，最低要求 3.35.0\n",
                sqlite3_libversion());
        return 1;
    }

    /* 线程模式：显式 SERIALIZED（默认即为此值；契约 §4 约定 3 要求在
     * db_pool_init 之前设置，重复设置无害）。 */
    (void)sqlite3_config(SQLITE_CONFIG_SERIALIZED);

#ifdef AQB_RELEASE
    umask(0077);
    if (argc == 2 && strcmp(argv[1], "--init-admin") == 0)
        return release_init_admin(getenv("DATABASE_PATH"));
    if (argc != 1) {
        fprintf(stderr, "用法：ai-question-bank-server [--init-admin]\n");
        return 2;
    }
#else
    (void)argc;
    (void)argv;
#endif
    AppConfig cfg = config_load();
#ifdef AQB_RELEASE
    if (release_validate(&cfg)) return 1;
#else
    int rc = db_init(cfg.db_path);
    if (rc != 0) {
        fprintf(stderr, "✘ 数据库初始化失败（%s）\n", cfg.db_path);
        return 1;
    }

#endif

    /* 连接池（T1-A）：WAL + busy_timeout；所有请求线程经 db_acquire 借还。 */
    if (db_pool_init(cfg.db_path, cfg.db_pool_size,
                     cfg.sqlite_busy_timeout_ms) != 0) {
        fprintf(stderr, "✘ 连接池初始化失败（%s）\n", cfg.db_path);
        return 1;
    }

    /* 在派生请求线程前，用一个连接完成各模块的幂等初始化。 */
    sqlite3 *db = db_acquire();
    if (db == NULL) {
        fprintf(stderr, "✘ 获取数据库连接失败\n");
        db_pool_close();
        return 1;
    }

#ifndef AQB_RELEASE
    rc = kv_init(db);
    if (rc != 0) {
        fprintf(stderr, "✘ kv_store 初始化失败\n");
        db_release(db);
        db_pool_close();
        return 1;
    }

    /* 将固定题目 seed 写入 kv_store */
    rc = db_seed_questions(db);
    if (rc != 0) {
        fprintf(stderr, "✘ 固定题目 seed 失败\n");
        db_release(db);
        db_pool_close();
        return 1;
    }

    /* seed demo 账号（通过 kv_store） */
    rc = db_seed_users(db);
    if (rc != 0) {
        fprintf(stderr, "✘ demo 账号 seed 失败\n");
        db_release(db);
        db_pool_close();
        return 1;
    }

#endif
    if (ai_access_init(db) != 0) {
        fprintf(stderr, "✘ AI 授权存储初始化失败\n");
        db_release(db); db_pool_close(); return 1;
    }

    if (teacher_api_init(db) != 0) {
        fprintf(stderr,"教师API存储初始化失败\n");
        db_release(db); db_pool_close(); return 1;
    }

#ifdef AQB_RELEASE
    if (teacher_api_verify_all(&cfg, db) < 0) {
        fprintf(stderr, "教师凭证校验失败，请检查原加密主密钥与数据库是否匹配。\n");
        db_release(db); db_pool_close(); return 1;
    }
#endif
    if (submissions_init(db) != 0) {
        fprintf(stderr, "投稿存储初始化失败\n");
        db_release(db); db_pool_close(); return 1;
    }

    /* 对话节点与通知（工作包 C）：必须在 submissions/users 之后建表，
     * 个人中心聚合会读取这两张表。 */
    if (conversations_init(db) != 0) {
        fprintf(stderr, "对话节点存储初始化失败\n");
        db_release(db); db_pool_close(); return 1;
    }

    if (ai_platform_init(db, &cfg) || ai_queue_init(db) || ai_ops_init(db, &cfg)) {
        fprintf(stderr, "AI platform initialization failed\n");
        db_release(db); db_pool_close(); return 1;
    }

    if (audit_init(db) != 0) {
        fprintf(stderr, "审计存储初始化失败\n");
        db_release(db); db_pool_close(); return 1;
    }

    if (exams_init(db) != 0) {
        fprintf(stderr, "✘ 试卷存储初始化失败\n");
        db_release(db); db_pool_close(); return 1;
    }

    /* 会话存储（T2-A）：sessions 表建表 + 启动期清理过期会话。
     * 会话从此跨进程共享，nginx 后面的多个 C 实例登录态一致。 */
    if (session_init(db, cfg.session_ttl_seconds) != 0) {
        fprintf(stderr, "✘ 会话存储初始化失败\n");
        db_release(db); db_pool_close(); return 1;
    }

    printf("✔ 数据库就绪: %s\n", cfg.db_path);
    db_release(db);

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        db_pool_close();
        return 1;
    }
    unsigned int capacity = strcmp(cfg.mhd_mode, "thread_pool") == 0
        ? (unsigned int)cfg.mhd_threads : cfg.mhd_connection_limit;
    if (ai_client_init(capacity) != 0) {
        fprintf(stderr, "✘ AI HTTP 连接池初始化失败\n");
        curl_global_cleanup();
        db_pool_close();
        return 1;
    }
    int ret = http_server_start(&cfg);
    ai_client_close();
    curl_global_cleanup();

    db_pool_close();
    return ret;
}
