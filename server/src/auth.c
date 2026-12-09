#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <openssl/rand.h>

#include "auth.h"
#include "session_store.h"

/* 会话后端（T2-A）：从进程内存数组迁到 SQLite sessions 表，
 * 使 nginx 后面的多个 C 实例共享登录态（同一账号在任一实例登录，
 * 其余实例都能校验通过）。并发安全由 SQLite 的 WAL + busy_timeout
 * 与每请求独占连接保证，本文件不再持有进程级锁。 */

/* 连续 token 冲突的重试上限（密码学随机源的碰撞概率可忽略，仅防御性重试）。 */
#define SESSION_TOKEN_RETRIES 5

/* 每创建多少个会话触发一次过期清理，避免僵尸行堆积（替代旧的数组压缩频率）。 */
#define SESSION_PURGE_INTERVAL 16

static long g_ttl_seconds = SESSION_TTL_SECONDS_DEFAULT;
static int g_create_counter = 0;

/* AI 授权依赖会话身份，使用密码学随机数；随机源失败时拒绝创建。 */
static int generate_token(char *buf, size_t len) {
    static const char hex[] = "0123456789abcdef";
    unsigned char bytes[SESSION_TOKEN_LEN / 2];
    if (len != SESSION_TOKEN_LEN + 1 || RAND_bytes(bytes, sizeof(bytes)) != 1) return -1;
    for (size_t i = 0; i < sizeof(bytes); i++) {
        buf[i * 2] = hex[bytes[i] >> 4];
        buf[i * 2 + 1] = hex[bytes[i] & 15];
    }
    buf[len - 1] = '\0';
    return 0;
}

int session_init(sqlite3 *db, long ttl_seconds) {
    if (db == NULL) return -1;
    if (ttl_seconds >= 60 && ttl_seconds <= 720L * 3600L) g_ttl_seconds = ttl_seconds;
    if (session_store_init(db) != 0) return -1;
    /* 启动即清一次历史残留（上轮进程留下的过期/已登出行）。 */
    long long now = (long long)time(NULL);
    int purged = session_store_purge(db, now);
    if (purged < 0) {
        fprintf(stderr, "[auth] 启动期会话清理失败（不影响启动）\n");
    } else if (purged > 0) {
        fprintf(stderr, "[auth] 启动期清理过期会话 %d 条\n", purged);
    }
    return 0;
}

int session_create(sqlite3 *db, int user_id, const char *role, const char *name,
                   char *token_out, size_t token_out_cap) {
    if (db == NULL || token_out == NULL || token_out_cap < SESSION_TOKEN_LEN + 1) return -1;

    long long now = (long long)time(NULL);

    /* 定期清理：每 SESSION_PURGE_INTERVAL 次创建触发一次，分摊清理成本。
     * 清理失败不阻塞登录（过期行本来就查不出来）。 */
    if (++g_create_counter % SESSION_PURGE_INTERVAL == 0) {
        (void)session_store_purge(db, now);
    }

    char token[SESSION_TOKEN_LEN + 1];
    for (int retry = 0; retry < SESSION_TOKEN_RETRIES; retry++) {
        if (generate_token(token, sizeof(token)) != 0) return -1;
        int rc = session_store_insert(db, token, user_id, role, name,
                                      now, now + g_ttl_seconds);
        if (rc == 1) {
            memcpy(token_out, token, sizeof(token));
            return 0;
        }
        if (rc < 0) return -1; /* 非冲突错误（磁盘满、DB 只读等）：不再重试 */
        /* rc == 0：token 已存在，换一个重试 */
    }
    return -1;
}

int session_lookup(sqlite3 *db, const char *token, SessionInfo *out) {
    if (db == NULL || token == NULL || token[0] == '\0' || out == NULL) return -1;

    long long now = (long long)time(NULL);
    int rc = session_store_read(db, token, now, &out->user_id,
                                out->role, sizeof(out->role),
                                out->name, sizeof(out->name));
    if (rc == 1) return 0;
    if (rc == 0) {
        /* 惰性失效：命中已过期记录时置 active=0，与改造前语义一致。
         * 多实例下这一步是幂等的 UPDATE，谁先到谁生效。 */
        (void)session_store_deactivate_expired(db, token, now);
    }
    return -1;
}

void session_destroy(sqlite3 *db, const char *token) {
    if (db == NULL || token == NULL || token[0] == '\0') return;
    (void)session_store_delete(db, token);
}

int session_count_active(sqlite3 *db) {
    if (db == NULL) return -1;
    return session_store_count_active(db, (long long)time(NULL));
}

const char *extract_bearer_token(const char *auth_header) {
    if (auth_header == NULL) return NULL;

    /* 不区分大小写匹配 "Bearer " 前缀 */
    const char *prefix = "Bearer ";
    size_t plen = strlen(prefix);

    if (strncasecmp(auth_header, prefix, plen) != 0) return NULL;
    const char *token = auth_header + plen;
    if (token[0] == '\0') return NULL;
    return token;
}