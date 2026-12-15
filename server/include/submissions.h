#ifndef AIQB_SUBMISSIONS_H
#define AIQB_SUBMISSIONS_H
#include <microhttpd.h>
#include "auth.h"
#include "cJSON.h"

int submissions_init(sqlite3 *db);

/* 入口统一控制写事务及响应，失败时不把部分结果交给调用者。 */
int submissions_handle(sqlite3 *db, struct MHD_Connection *conn, const SessionInfo *user,
                       const char *url, const char *method, const cJSON *body,
                       cJSON *output, const char **code, const char **error);
#endif
