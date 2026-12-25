#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/crypto.h>
#include "account_routes.h"
#include "release.h"
#include "json_input.h"
#include "accounts.h"
#include "audit.h"
#include "auth.h"
#include "teacher_api.h"

static enum MHD_Result respond(struct MHD_Connection *conn, int status,
                               cJSON *result, const char *message) {
    if (status >= 400) {
        int bad_password = cJSON_HasObjectItem(result, "code") && status == 401;
        cJSON_Delete(result);
        result = cJSON_CreateObject();
        const char *code = "INVALID_REQUEST";
        if (status == 401) code = bad_password ? "INVALID_OLD_PASSWORD" : "UNAUTHORIZED";
        if (status == 403) code = "FORBIDDEN";
        if (status == 404) code = "NOT_FOUND";
        if (status == 405) code = "METHOD_NOT_ALLOWED";
        if (status == 409) code = "CONFLICT";
        if (status == 500) code = "INTERNAL_ERROR";
        if (!message) {
            switch (status) {
                case 401: message = bad_password ? "用户名或密码错误" : "认证失败或会话已失效"; break;
                case 403: message = "仅管理员可执行此操作"; break;
                case 404: message = "用户或接口不存在"; break;
                case 405: message = "不支持此请求方法"; break;
                case 409: message = "不能禁用或降级当前管理员"; break;
                case 500: message = "服务器内部错误"; break;
                default: message = "请求参数不合法";
            }
        }
        cJSON_AddStringToObject(result, "error", message);
        cJSON_AddStringToObject(result, "code", code);
    }
    char *json = cJSON_PrintUnformatted(result);
    cJSON_Delete(result);
    if (!json) return MHD_NO;
    struct MHD_Response *resp = MHD_create_response_from_buffer(strlen(json), json, MHD_RESPMEM_MUST_COPY);
    cJSON_free(json);
    if (!resp) return MHD_NO;
    MHD_add_response_header(resp, "Content-Type", "application/json; charset=utf-8");
    MHD_add_response_header(resp, "Cache-Control", "no-store");
    enum MHD_Result ret = MHD_queue_response(conn, status, resp);
    MHD_destroy_response(resp);
    return ret;
}

static char *str(const cJSON *body, const char *key) {
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, key));
}

static int valid_role(const char *s) {
    return s && (!strcmp(s, "admin") || !strcmp(s, "teacher") || !strcmp(s, "student"));
}

static int valid_status(const char *s) {
    return s && (!strcmp(s, "active") || !strcmp(s, "disabled"));
}

/* 按 Unicode 码点计数，拒绝截断序列、过长编码、代理项和控制字符。 */
static int length(const char *text) {
    int count = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; count++) {
        unsigned c = *p++;
        if (c < 32 || c == 127) return -1;
        if (c < 128) continue;
        if (c < 0xc2 || c > 0xf4 || (c == 0xe0 && *p < 0xa0) ||
            (c == 0xed && *p >= 0xa0) || (c == 0xf0 && *p < 0x90) ||
            (c == 0xf4 && *p >= 0x90)) return -1;
        int tail = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        while (tail--) if ((*p++ & 0xc0) != 0x80) return -1;
    }
    return count;
}

static char *display_name(char *value) {
    if (!value) return NULL;
    while (isspace((unsigned char)*value)) value++;
    size_t n = strlen(value);
    while (n && isspace((unsigned char)value[n-1])) value[--n] = 0;
    int count = length(value);
    return count >= 1 && count <= 50 ? value : NULL;
}

static int strong(const char *password) {
    if (!password || length(password) < 8) return 0;
    int alpha = 0, digit = 0;
    for (const unsigned char *p = (const unsigned char *)password; *p; p++) {
        alpha |= isalpha(*p);
        digit |= isdigit(*p);
    }
    return alpha && digit;
}

#ifdef AQB_RELEASE
int release_credentials_valid(const char *username, const char *password) {
    int n = length(username);
    return n >= 1 && n <= 50 && !isspace((unsigned char)username[0]) &&
           !isspace((unsigned char)username[strlen(username)-1]) &&
           strong(password) && length(password) >= 12 && strcmp(password, username);
}
#endif

static int positive(const char *s, const char **rest) {
    if (!s || !isdigit((unsigned char)*s)) return 0;
    char *end = NULL;
    long n = strtol(s, &end, 10);
    if (n <= 0 || n > INT_MAX || (!rest && *end)) return 0;
    if (rest) *rest = end;
    return (int)n;
}

static const char *query(struct MHD_Connection *c, const char *key) {
    return MHD_lookup_connection_value(c, MHD_GET_ARGUMENT_KIND, key);
}

static int list_users(struct MHD_Connection *conn, sqlite3 *db, cJSON *out) {
    const char *role = query(conn, "role"), *status = query(conn, "status");
    const char *page = query(conn, "page"), *size = query(conn, "page_size");
    int p = page ? positive(page, NULL) : 1;
    int n = size ? positive(size, NULL) : 20;
    if (!p || !n || n > 100 || (role && !valid_role(role)) || (status && !valid_status(status)))
        return 400;
    return account_list(db, role, status, query(conn, "keyword"), p, n, out);
}

static int credentials(sqlite3 *db, const char *token, cJSON *input, int login,
                       cJSON *out, const char **error) {
    char *username = str(input, "username"), *password = str(input, "password");
    if (!username || !*username || !password) return 400;
    if (login) {
        int rc = account_login(db, username, password, out);
        if (rc == 401) *error = "用户名或密码错误";
        return rc;
    }
    char *confirm = str(input, "confirm_password"), *role = str(input, "role");
    if (!confirm || strcmp(password, confirm)) {
        *error = "两次输入的密码不一致";
        return 400;
    }
    if (!strong(password)) {
        *error = "密码至少 8 位，且必须包含字母和数字";
        return 400;
    }
    if (!token && !cJSON_HasObjectItem(input, "role")) role = "student";
    if (!token && (!role || strcmp(role, "student"))) {
        *error = "自助注册仅支持学生角色";
        return 400;
    }
    int n = length(username);
    if (!valid_role(role) || n < 1 || n > 50 || isspace((unsigned char)username[0]) ||
        isspace((unsigned char)username[strlen(username)-1])) return 400;
    char *name = token && cJSON_HasObjectItem(input, "name") ? display_name(str(input, "name")) : username;
    if (!name) return 400;
    int rc = account_create(db, token, username, name, role, password, out);
    if (rc == 409) *error = "用户名已存在";
    return rc;
}

static int edit_password(sqlite3 *db, const char *token, int id, int self,
                         cJSON *input, cJSON *out, const char **error) {
    const char *password = str(input, "new_password"), *old = str(input, "old_password");
    const char *confirm = str(input, "confirm_password");
    if (!strong(password)) {
        *error = "密码至少 8 位，且必须包含字母和数字";
        return 400;
    }
    if ((self && !old) || ((self || confirm) && (!confirm || strcmp(password, confirm)))) {
        *error = "请检查旧密码和确认密码";
        return 400;
    }
    return account_edit(db, token, id, self ? ACCOUNT_PASSWORD : ACCOUNT_RESET, password, old, NULL, out);
}

/* 头像仅接受预设标识。学科和简介为空字符串时清空，省略时保留。 */
static int valid_profile(const cJSON *input) {
    const cJSON *v;
    cJSON_ArrayForEach(v, input) {
        if (!cJSON_IsString(v)) return 0;
        const char *text = v->valuestring;
        if (!strcmp(v->string, "name")) continue;
        if (!strcmp(v->string, "avatar")) {
            if (strcmp(text, "books") && strcmp(text, "rocket") && strcmp(text, "seedling") &&
                strcmp(text, "star") && strcmp(text, "owl")) return 0;
            continue;
        }
        int limit = !strcmp(v->string, "subject") ? 50 : !strcmp(v->string, "bio") ? 160 : -1;
        int n = length(text);
        if (n < 0 || n > limit) return 0;
    }
    return 1;
}

static int write_account(sqlite3 *db, const char *path, const char *method, const char *token,
                         int actor, cJSON *input, cJSON *out, const char **error) {
    if (!strcmp(method, "POST") && (!strcmp(path, "/auth/login") || !strcmp(path, "/auth/register") ||
                                   !strcmp(path, "/admin/users")))
        return credentials(db, token, input, !strcmp(path, "/auth/login"), out, error);
    if (!strcmp(path, "/me/profile") && !strcmp(method, "PUT")) {
        char *name = display_name(str(input, "name"));
        if (!name || !valid_profile(input)) {
            *error = "请检查显示名、内置头像及资料长度，学科限 50 字，简介限 160 字";
            return 400;
        }
        return account_edit(db, token, actor, ACCOUNT_NAME, name, NULL, input, out);
    }
    if (!strcmp(path, "/me/password") && !strcmp(method, "PUT"))
        return edit_password(db, token, actor, 1, input, out, error);
    if (strncmp(path, "/admin/users/", 13)) return 405;
    const char *rest = NULL;
    int id = positive(path + 13, &rest);
    if (!id) return 404;
    if (!strcmp(rest, "/password") && !strcmp(method, "PUT"))
        return edit_password(db, token, id, 0, input, out, error);
    if (*rest || strcmp(method, "PATCH")) return 405;
    if (!input->child || input->child->next) return 400;
    char *role = str(input, "role"), *status = str(input, "status");
    if (valid_role(role)) return account_edit(db, token, id, ACCOUNT_ROLE, role, NULL, NULL, out);
    if (valid_status(status)) return account_edit(db, token, id, ACCOUNT_STATUS, status, NULL, NULL, out);
    const cJSON *hours = cJSON_GetObjectItemCaseSensitive(input, "freeze_hours");
    if (cJSON_IsNumber(hours) && hours->valuedouble == 24) {
        int rc = account_edit(db, token, id, ACCOUNT_FREEZE, "disabled", NULL, NULL, out);
        if (rc == 409) *error = "只能冻结其他已启用的账号";
        return rc;
    }
    return 400;
}

enum MHD_Result account_route(struct MHD_Connection *conn, const char *path,
                              const char *method, const char *body, size_t len, sqlite3 *db) {
    SessionInfo actor = {0};
    const char *token = NULL;
    if (strncmp(path, "/auth/", 6)) {
        token = extract_bearer_token(MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization"));
        if (session_lookup(db, token, &actor)) return respond(conn, 401, NULL, NULL);
        if (!strncmp(path, "/admin/", 7) && strcmp(actor.role, "admin"))
            return respond(conn, 403, NULL, NULL);
    }
    int get = !strcmp(method, "GET");
    if (!strcmp(path, "/admin/audit-logs"))
        return get ? audit_handle_list(conn, db) : respond(conn, 405, NULL, NULL);
    if (!strcmp(path, "/admin/usage-stats")) {
        if (!get) return respond(conn, 405, NULL, NULL);
        cJSON *stats = NULL;
        if (teacher_api_usage(db, 0, &stats)) {
            cJSON_Delete(stats);
            return respond(conn, 500, NULL, NULL);
        }
        return respond(conn, 200, stats, NULL);
    }
    cJSON *out = cJSON_CreateObject();
    if (!out) return respond(conn, 500, NULL, NULL);
    const char *error = NULL;
    int status = 405;
    if (get) {
        if (!strcmp(path, "/me/profile")) status = account_profile(db, actor.user_id, out);
        else if (!strcmp(path, "/admin/users")) status = list_users(conn, db, out);
        else if (!strncmp(path, "/admin/users/", 13)) {
            int id = positive(path + 13, NULL);
            status = id ? account_get(db, id, out) : 404;
        }
    } else {
        /* cJSON 使用 C 字符串，禁止 NUL 截断及重复键带来的歧义。 */
        cJSON *input = body && len && !memchr(body, 0, len) && !contains_null_escape(body, len)
            ? cJSON_ParseWithLengthOpts(body, len + 1, NULL, 1) : NULL;
        int valid = cJSON_IsObject(input);
        cJSON *item;
        /* 自助注册兼容旧客户端的附加属性（例如 ai_access），权限始终由服务端决定。 */
        int fields = 0;
        cJSON_ArrayForEach(item, input) {
            if (++fields > 32 || !item->string ||
                cJSON_GetObjectItemCaseSensitive(input, item->string) != item) {
                valid = 0;
                break;
            }
        }
        status = valid ? write_account(db, path, method, token, actor.user_id, input, out, &error) : 400;
        cJSON_ArrayForEach(item, input)
            if (cJSON_IsString(item)) OPENSSL_cleanse(item->valuestring, strlen(item->valuestring));
        cJSON_Delete(input);
    }
    return respond(conn, status, out, error);
}
