#ifndef AIQB_ROUTES_H
#define AIQB_ROUTES_H

#include <stddef.h>

#include <microhttpd.h>
#include <sqlite3.h>

#include "config.h"

typedef struct {
    int ready;
    int user_id;
    char method[8];
    char path[96];
    char *payload;
    sqlite3_int64 charge_id;
    /* C2/C3：任务成功/失败后按这三项落 conversation_nodes。
     * message 与 payload 分开持有，payload 会被置零清洗，message 不承载密钥。 */
    int question_id;
    sqlite3_int64 parent_node_id;
    char *message;
} ChatProxyRequest;

/* Prepares an immutable internal request. Validation failures are replied to
 * immediately with ready=0. Caller owns payload and must cleanse before free. */
enum MHD_Result route_chat_prepare(struct MHD_Connection *conn, const char *url,
    const char *method, const char *body, size_t body_len, const AppConfig *cfg,
    sqlite3 *db, ChatProxyRequest *out);
int route_chat_rejected(int status, const char *response);

/* 请求分发：/api/v1/ 路径为 JSON API；其余路径 → 静态文件（web/ 目录）。
 * /api/v1/questions 系列需有效 Bearer token：
 *   POST 学生投稿按教师策略处理，PUT / DELETE 仅 teacher/admin。
 *   /questions/{id}/review 与 /submissions/{id}/review 共用审核事务，均仅 teacher。
 *   /submissions 本人可查、撤回和重提，教师和管理员按可见范围查询。
 * body / body_len 为 POST/PUT 请求体（GET/DELETE 请求时 body 为 NULL）。
 * db 为本请求独占连接（T1-A，db_acquire 借出；路由边界统一归还，契约 §3.5）。 */
enum MHD_Result route_dispatch(struct MHD_Connection *conn, const char *url,
                               const char *method, const char *body,
                               size_t body_len, const AppConfig *cfg,
                               sqlite3 *db);

#endif /* AIQB_ROUTES_H */
