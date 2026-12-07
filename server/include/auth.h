#ifndef AIQB_AUTH_H
#define AIQB_AUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include "concurrency.h"

#define SESSION_TOKEN_LEN 64
/* 由 AIQB_MAX_SESSIONS 派生（见 concurrency.h）；默认 AIQB_CONCURRENCY=8 → 4096。 */
#define MAX_SESSIONS AIQB_MAX_SESSIONS

/* 调用方可读取的会话身份快照（值拷贝语义，无内部指针）。 */
typedef struct {
    int  user_id;
    char role[16];
    char name[64];
} SessionInfo;

/* 创建会话，token 写入调用方缓冲区（容量至少 SESSION_TOKEN_LEN+1）。
 * 返回 0 成功 / -1 失败（槽位耗尽或随机源失败）。 */
int session_create(int user_id, const char *role, const char *name,
                   char *token_out, size_t token_out_cap);

/* 校验 token，成功把身份拷贝进 *out 并返回 0；无效/过期返回 -1。
 * 保留旧 session_validate 的「过期惰性失效」副作用：命中已过期会话时，
 * 在写锁下置 active=false 后再返回 -1。 */
int session_lookup(const char *token, SessionInfo *out);

/* 销毁指定 token 的会话。 */
void session_destroy(const char *token);

/* 从 "Authorization: Bearer <token>" 提取 token（不变，直接返回 header 内偏移）。 */
const char *extract_bearer_token(const char *auth_header);

#endif /* AIQB_AUTH_H */
