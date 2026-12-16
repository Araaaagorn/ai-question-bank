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
} ChatProxyRequest;

/* Prepares an immutable internal request. Validation failures are replied to
 * immediately with ready=0. Caller owns payload and must cleanse before free. */
enum MHD_Result route_chat_prepare(struct MHD_Connection *conn, const char *url,
    const char *method, const char *body, size_t body_len, const AppConfig *cfg,
    sqlite3 *db, ChatProxyRequest *out);
int route_chat_rejected(int status, const char *response);

/* 请求分发：/api/v1/ 路径为 JSON API；其余路径 → 静态文件（web/ 目录）。
 * /api/v1/questions 系列需有效 Bearer token：
 *   GET 列表/详情：任意登录角色；POST 新增：任意登录角色（学生提交进入待审核）；
 *   PUT 修改 / DELETE 删除 / POST 审核（/api/v1/questions/{id}/review）：仅 teacher/admin。
 * body / body_len 为 POST/PUT 请求体（GET/DELETE 请求时 body 为 NULL）。
 * db 为本请求独占连接（T1-A，db_acquire 借出；路由边界统一归还，契约 §3.5）。 */
enum MHD_Result route_dispatch(struct MHD_Connection *conn, const char *url,
                               const char *method, const char *body,
                               size_t body_len, const AppConfig *cfg,
                               sqlite3 *db);

#endif /* AIQB_ROUTES_H */
