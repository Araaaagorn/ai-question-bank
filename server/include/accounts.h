#ifndef AIQB_ACCOUNTS_H
#define AIQB_ACCOUNTS_H

#include <sqlite3.h>
#include "cJSON.h"

typedef enum {
    ACCOUNT_NAME, ACCOUNT_ROLE, ACCOUNT_STATUS, ACCOUNT_PASSWORD, ACCOUNT_RESET
} AccountChange;

/* 调用方已验证请求格式，服务层在写事务内再次鉴权。返回 HTTP 状态码。
 * 成功时写入调用方的空 JSON 对象，不返回密码、摘要或其他会话信息。 */
int account_login(sqlite3 *db, const char *username, const char *password, cJSON *response);
int account_create(sqlite3 *db, const char *admin_token, const char *username,
                   const char *name, const char *role, const char *password, cJSON *response);
int account_edit(sqlite3 *db, const char *token, int id, AccountChange change,
                 const char *value, const char *old_password, cJSON *response);
int account_get(sqlite3 *db, int id, cJSON *response);
int account_list(sqlite3 *db, const char *role, const char *status, const char *keyword,
                 int page, int page_size, cJSON *response);

#endif
