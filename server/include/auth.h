#ifndef AIQB_AUTH_H
#define AIQB_AUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include <sqlite3.h>

#include "concurrency.h"

#define SESSION_TOKEN_LEN 64
/* 历史内存数组上限（由 AIQB_MAX_SESSIONS 派生，默认 AIQB_CONCURRENCY=8 → 4096）。
 * T2-A 起会话存放在 sessions 表，不再受该数值限制；宏保留供压测脚本与文档引用。 */
#define MAX_SESSIONS AIQB_MAX_SESSIONS

/* 默认会话有效期（秒）；可用 SESSION_TTL_HOURS 覆盖（1..720 小时）。 */
#define SESSION_TTL_SECONDS_DEFAULT 86400L

/* 调用方可读取的会话身份快照（值拷贝语义，无内部指针）。 */
typedef struct {
    int  user_id;
    char role[16];
    char name[201]; /* 最长 50 个 UTF-8 码点 */
} SessionInfo;

/* 启动期初始化会话存储（建表 + 索引），并设定会话有效期。
 * 必须在派生 MHD worker 之前调用（T0-3 契约 §4 约定 3）。返回 0 成功 / -1 失败。 */
int session_init(sqlite3 *db, long ttl_seconds);

/* 创建会话，token 写入调用方缓冲区（容量至少 SESSION_TOKEN_LEN+1）。
 * db 为每请求独占连接（契约 §4 约定 1）。
 * 返回 0 成功 / -1 失败（随机源失败或连续 token 冲突）。 */
int session_create(sqlite3 *db, int user_id, const char *role, const char *name,
                   char *token_out, size_t token_out_cap);

/* 校验 token，成功把身份拷贝进 *out 并返回 0；无效/过期返回 -1。
 * 保留旧 session_validate 的「过期惰性失效」副作用：命中已过期会话时
 * 把该行置为 active=0 后再返回 -1。 */
int session_lookup(sqlite3 *db, const char *token, SessionInfo *out);

/* 销毁指定 token 的会话。 */
void session_destroy(sqlite3 *db, const char *token);

/* 当前有效会话数（可观测性用，T2-D）；错误返回 -1。 */
int session_count_active(sqlite3 *db);

/* 从 "Authorization: Bearer <token>" 提取 token（不变，直接返回 header 内偏移）。 */
const char *extract_bearer_token(const char *auth_header);

#endif /* AIQB_AUTH_H */