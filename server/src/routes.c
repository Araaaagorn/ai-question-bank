#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <ctype.h>
#include <time.h>

#include <microhttpd.h>

#include "ai_client.h"
#include "ai_access.h"
#include "teacher_api.h"
#include "teacher_api_routes.h"
#include <openssl/crypto.h>
#include "auth.h"
#include "cJSON.h"
#include "config.h"
#include "db.h"
#include "db_pool.h"
#include "http_server.h"
#include "kv_store.h"
#include "ids.h"
#include "exams.h"
#include "export.h"
#include "routes.h"

/* ── 密码哈希（与 db.c 保持一致的算法和 salt） ── */
#include <openssl/sha.h>

static char *hash_password(const char *password, const char *salt) {
    if (password == NULL) password = "";
    if (salt == NULL) salt = "";

    size_t plen = strlen(password);
    size_t slen = strlen(salt);
    size_t total = plen + slen;
    char *input = malloc(total + 1);
    if (input == NULL) return NULL;

    memcpy(input, salt, slen);
    memcpy(input + slen, password, plen);
    input[total] = '\0';

    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256((unsigned char *)input, total, digest);
    free(input);

    char *hex = malloc(SHA256_DIGEST_LENGTH * 2 + 1);
    if (hex == NULL) return NULL;
    for (int i = 0; i < SHA256_DIGEST_LENGTH; i++) {
        sprintf(hex + i * 2, "%02x", digest[i]);
    }
    hex[SHA256_DIGEST_LENGTH * 2] = '\0';
    return hex;
}

/* ── JSON 工具 ── */

/* 从 JSON 对象中安全提取字符串值，返回 malloc 副本或 NULL */
static char *json_get_string(const cJSON *root, const char *key) {
    cJSON *item = cJSON_GetObjectItem(root, key);
    if (item == NULL || !cJSON_IsString(item)) return NULL;
    return strdup(item->valuestring);
}

/* ── 响应工具 ── */

static enum MHD_Result reply_json(struct MHD_Connection *conn, unsigned int code,
                                  const char *json) {
    struct MHD_Response *resp = MHD_create_response_from_buffer(
        strlen(json), (void *)json, MHD_RESPMEM_MUST_COPY);
    if (resp == NULL) return MHD_NO;
    MHD_add_response_header(resp, "Content-Type", "application/json; charset=utf-8");
    MHD_add_response_header(resp, "Cache-Control", "no-store");
    enum MHD_Result ret = MHD_queue_response(conn, code, resp);
    MHD_destroy_response(resp);
    return ret;
}

static enum MHD_Result reply_error(struct MHD_Connection *conn, unsigned int code,
                                   const char *msg) {
    cJSON *err = cJSON_CreateObject();
    if (err == NULL)
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                          "{\"error\":\"oom\"}");
    cJSON_AddStringToObject(err, "error", msg);
    char *body = cJSON_PrintUnformatted(err);
    enum MHD_Result ret = reply_json(conn, code, body);
    cJSON_free(body);
    cJSON_Delete(err);
    return ret;
}

/* ── 路由处理器 ── */

/* 检查密码强度：至少 8 位，包含字母和数字 */
static int validate_password(const char *pw) {
    if (pw == NULL) return 0;
    size_t len = strlen(pw);
    if (len < 8) return 0;
    int has_letter = 0, has_digit = 0;
    for (size_t i = 0; i < len; i++) {
        if (isalpha((unsigned char)pw[i])) has_letter = 1;
        if (isdigit((unsigned char)pw[i])) has_digit = 1;
    }
    return has_letter && has_digit;
}

/* POST /api/v1/auth/register */
static enum MHD_Result handle_register(struct MHD_Connection *conn,
                                       const char *body, size_t body_len,
                                       const AppConfig *cfg, sqlite3 *db) {
    (void)cfg;
    (void)body_len;
    if (body == NULL || body[0] == '\0')
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "请求体为空");

    cJSON *root = cJSON_Parse(body);
    if (root == NULL)
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "JSON 解析失败");

    char *username = json_get_string(root, "username");
    char *password = json_get_string(root, "password");
    char *confirm  = json_get_string(root, "confirm_password");
    char *req_role = json_get_string(root, "role");  /* 可选 */
    cJSON_Delete(root);

    if (username == NULL || password == NULL || confirm == NULL) {
        free(username);
        free(password);
        free(confirm);
        free(req_role);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST,
                           "缺少 username、password 或 confirm_password");
    }

    /* 检查用户名是否为空白 */
    if (strlen(username) == 0) {
        free(username);
        free(password);
        free(confirm);
        free(req_role);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "用户名不能为空");
    }

    /* 检查两次密码一致 */
    if (strcmp(password, confirm) != 0) {
        free(username);
        free(password);
        free(confirm);
        free(req_role);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "两次输入的密码不一致");
    }

    /* 检查密码强度 */
    if (!validate_password(password)) {
        free(username);
        free(password);
        free(confirm);
        free(req_role);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST,
                           "密码至少 8 位，且必须包含字母和数字");
    }

    /* 自助注册仅允许 student；teacher/admin 由管理员创建（防垂直越权）。 */
    if (req_role != NULL && strcmp(req_role, "student") != 0) {
        free(username);
        free(password);
        free(confirm);
        free(req_role);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST,
                           "自助注册仅支持学生角色，教师/管理员账号由管理员创建");
    }

    /* 哈希密码（与 login 使用相同 salt） */
    const char *salt = "ai-question-bank-demo-salt-2026";
    char *hash = hash_password(password, salt);
    free(password);
    free(confirm);
    if (hash == NULL) {
        free(username);
        free(req_role);
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "服务器内部错误");
    }

    int ret = db_create_user(db, username, hash, req_role);
    free(hash);
    free(req_role);

    if (ret == 1) {
        free(username);
        return reply_error(conn, MHD_HTTP_CONFLICT, "用户名已存在");
    }
    if (ret != 0) {
        free(username);
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "注册失败，请稍后重试");
    }

    /* 注册成功后自动登录，为其创建 session */
    char *user_json = db_query_user_by_username(db, username);
    if (user_json == NULL) {
        free(username);
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "注册成功但查询用户失败");
    }

    cJSON *u_root = cJSON_Parse(user_json);
    int    user_id = 0;
    char  *db_role = NULL;
    char  *db_name = NULL;
    if (u_root) {
        cJSON *id_item = cJSON_GetObjectItem(u_root, "id");
        if (id_item && cJSON_IsNumber(id_item)) user_id = id_item->valueint;
        db_role = json_get_string(u_root, "role");
        db_name = json_get_string(u_root, "name");
    }

    char token_buf[SESSION_TOKEN_LEN + 1];
    const char *token = NULL;
    if (session_create(db, user_id, db_role ? db_role : "student",
                       db_name ? db_name : username,
                       token_buf, sizeof(token_buf)) == 0)
        token = token_buf;

    cJSON *resp = cJSON_CreateObject();
    cJSON *user_obj = cJSON_CreateObject();
    if (token && resp && user_obj) {
        cJSON_AddStringToObject(resp, "token", token);
        cJSON_AddNumberToObject(user_obj, "id", user_id);
        cJSON_AddStringToObject(user_obj, "username", username);
        cJSON_AddStringToObject(user_obj, "name", db_name ? db_name : username);
        cJSON_AddStringToObject(user_obj, "role", db_role ? db_role : "student");
        cJSON_AddItemToObject(resp, "user", user_obj);

        char *out = cJSON_PrintUnformatted(resp);
        enum MHD_Result result = reply_json(conn, MHD_HTTP_CREATED, out);
        cJSON_free(out);
        cJSON_Delete(resp);
        free(user_json);
        free(username);
        free(db_role);
        free(db_name);
        return result;
    }

    cJSON_Delete(resp);
    free(user_json);
    free(username);
    free(db_role);
    free(db_name);
    return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "创建会话失败");
}

/* POST /api/v1/admin/users：管理员创建账号（teacher/admin/student）。 */
static enum MHD_Result handle_admin_create_user(struct MHD_Connection *conn,
                                                const char *body, size_t body_len,
                                                const AppConfig *cfg, sqlite3 *db) {
    (void)cfg;
    (void)body_len;
    const char *auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    SessionInfo s_info;
    if (session_lookup(db, extract_bearer_token(auth), &s_info) != 0)
        return reply_error(conn, MHD_HTTP_UNAUTHORIZED, "未登录或 token 已过期");
    SessionInfo *s = &s_info;
    if (strcmp(s->role, "admin") != 0)
        return reply_error(conn, MHD_HTTP_FORBIDDEN, "仅管理员可执行此操作");

    if (body == NULL || body[0] == '\0')
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "请求体为空");
    cJSON *root = cJSON_Parse(body);
    if (root == NULL)
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "JSON 解析失败");

    char *username = json_get_string(root, "username");
    char *password = json_get_string(root, "password");
    char *confirm  = json_get_string(root, "confirm_password");
    char *role     = json_get_string(root, "role");
    cJSON_Delete(root);

    if (username == NULL || password == NULL || confirm == NULL || role == NULL) {
        free(username); free(password); free(confirm); free(role);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST,
                           "缺少 username、password、confirm_password 或 role");
    }
    if (username[0] == '\0') {
        free(username); free(password); free(confirm); free(role);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "用户名不能为空");
    }
    if (strcmp(password, confirm) != 0) {
        free(username); free(password); free(confirm); free(role);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "两次输入的密码不一致");
    }
    if (!validate_password(password)) {
        free(username); free(password); free(confirm); free(role);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST,
                           "密码至少 8 位，且必须包含字母和数字");
    }
    if (strcmp(role, "student") != 0 && strcmp(role, "teacher") != 0 &&
        strcmp(role, "admin") != 0) {
        free(username); free(password); free(confirm); free(role);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST,
                           "角色值无效，仅支持 student/teacher/admin");
    }

    const char *salt = "ai-question-bank-demo-salt-2026";
    char *hash = hash_password(password, salt);
    free(password);
    free(confirm);
    if (hash == NULL) {
        free(username); free(role);
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "服务器内部错误");
    }

    int ret = db_create_user(db, username, hash, role);
    free(hash);
    free(role);
    if (ret == 1) {
        free(username);
        return reply_error(conn, MHD_HTTP_CONFLICT, "用户名已存在");
    }
    if (ret != 0) {
        free(username);
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "创建用户失败");
    }

    /* 管理员代他人创建，不自动登录，仅返回用户信息。 */
    char *user_json = db_query_user_by_username(db, username);
    if (user_json == NULL) {
        free(username);
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "创建成功但查询用户失败");
    }
    cJSON *u_root = cJSON_Parse(user_json);
    free(user_json);
    int user_id = 0; char *db_role = NULL; char *db_name = NULL;
    if (u_root) {
        cJSON *id_item = cJSON_GetObjectItem(u_root, "id");
        if (id_item && cJSON_IsNumber(id_item)) user_id = id_item->valueint;
        db_role = json_get_string(u_root, "role");
        db_name = json_get_string(u_root, "name");
    }

    cJSON *resp = cJSON_CreateObject();
    cJSON *user_obj = cJSON_CreateObject();
    if (resp && user_obj) {
        cJSON_AddNumberToObject(user_obj, "id", user_id);
        cJSON_AddStringToObject(user_obj, "username", username);
        cJSON_AddStringToObject(user_obj, "name", db_name ? db_name : username);
        cJSON_AddStringToObject(user_obj, "role", db_role ? db_role : "student");
        cJSON_AddItemToObject(resp, "user", user_obj);
        char *out = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        cJSON_Delete(u_root);
        free(username); free(db_role); free(db_name);
        enum MHD_Result result = reply_json(conn, MHD_HTTP_CREATED, out);
        cJSON_free(out);
        return result;
    }
    cJSON_Delete(resp);
    cJSON_Delete(user_obj);
    cJSON_Delete(u_root);
    free(username); free(db_role); free(db_name);
    return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "创建用户响应失败");
}

/* GET /api/v1/health
 * T2-D 可观测性：在原有 status/service 之上补充实例标识、运行时长、
 * MHD 线程模型、DB 连接池水位、有效会话数与 AI 转发在途请求。
 * 多实例部署时用 instance 字段区分是哪台进程应答的（nginx 轮询下会变化）。 */
static enum MHD_Result handle_health(struct MHD_Connection *conn,
                                     const AppConfig *cfg, sqlite3 *db) {
    cJSON *root = cJSON_CreateObject();
    cJSON *mhd = cJSON_CreateObject();
    cJSON *db_obj = cJSON_CreateObject();
    cJSON *ai = cJSON_CreateObject();
    if (root == NULL || mhd == NULL || db_obj == NULL || ai == NULL) {
        cJSON_Delete(root); cJSON_Delete(mhd); cJSON_Delete(db_obj); cJSON_Delete(ai);
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                          "{\"error\":\"oom\"}");
    }

    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddStringToObject(root, "service", "ai-question-bank");
    cJSON_AddStringToObject(root, "instance",
                            cfg->instance_id != NULL ? cfg->instance_id : "unknown");
    cJSON_AddNumberToObject(root, "uptime_s", (double)http_server_uptime_seconds());

    cJSON_AddStringToObject(mhd, "mode", cfg->mhd_mode);
    cJSON_AddNumberToObject(mhd, "threads", cfg->mhd_threads);
    cJSON_AddNumberToObject(mhd, "connection_limit", cfg->mhd_connection_limit);
    cJSON_AddItemToObject(root, "mhd", mhd);

    DbPoolStats pool;
    db_pool_stats(&pool);
    cJSON_AddNumberToObject(db_obj, "pool_size", pool.size);
    cJSON_AddNumberToObject(db_obj, "in_use", pool.in_use);
    cJSON_AddNumberToObject(db_obj, "waits", (double)pool.waits);
    cJSON_AddNumberToObject(db_obj, "acquire_failures", (double)pool.failures);
    cJSON_AddNumberToObject(db_obj, "busy_events", (double)pool.busy_events);
    cJSON_AddItemToObject(root, "db", db_obj);

    int sessions = session_count_active(db);
    cJSON_AddNumberToObject(root, "sessions_active", sessions < 0 ? 0 : sessions);

    AiClientStats ai_stats;
    ai_client_stats(&ai_stats);
    cJSON_AddNumberToObject(ai, "instances", cfg->ai_service_instance_count);
    cJSON_AddNumberToObject(ai, "handles", ai_stats.capacity);
    cJSON_AddNumberToObject(ai, "in_flight", ai_stats.in_flight);
    cJSON_AddNumberToObject(ai, "served", (double)ai_stats.served);
    cJSON_AddNumberToObject(ai, "busy_rejections", (double)ai_stats.lease_misses);
    cJSON_AddItemToObject(root, "ai", ai);

    char *body = cJSON_PrintUnformatted(root);
    enum MHD_Result ret = reply_json(conn, MHD_HTTP_OK, body);
    cJSON_free(body);
    cJSON_Delete(root);
    return ret;
}

/* POST /api/v1/auth/login */
static enum MHD_Result handle_login(struct MHD_Connection *conn,
                                    const char *body, size_t body_len,
                                    const AppConfig *cfg, sqlite3 *db) {
    (void)cfg;
    (void)body_len;
    if (body == NULL || body[0] == '\0')
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "请求体为空");

    cJSON *root = cJSON_Parse(body);
    if (root == NULL)
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "JSON 解析失败");

    char *username = json_get_string(root, "username");
    char *password = json_get_string(root, "password");
    cJSON_Delete(root);

    if (username == NULL || password == NULL) {
        free(username);
        free(password);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST,
                           "缺少 username 或 password");
    }

    /* 查询数据库中存储的 password_hash */
    char *stored_hash = db_query_password_hash(db, username);
    if (stored_hash == NULL) {
        free(username);
        free(password);
        return reply_error(conn, MHD_HTTP_UNAUTHORIZED, "用户名或密码错误");
    }

    /* 对用户输入的密码做相同哈希计算后比较 */
    const char *salt = "ai-question-bank-demo-salt-2026";
    char *input_hash = hash_password(password, salt);

    int matched = (input_hash != NULL && strcmp(input_hash, stored_hash) == 0);

    free(stored_hash);
    free(input_hash);

    if (!matched) {
        free(username);
        free(password);
        return reply_error(conn, MHD_HTTP_UNAUTHORIZED, "用户名或密码错误");
    }

    /* 查询用户信息用于创建 session */
    char *user_json = db_query_user_by_username(db, username);
    if (user_json == NULL) {
        free(username);
        free(password);
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                           "查询用户信息失败");
    }

    /* 解析 user_json 提取 user_id、role、name */
    cJSON *u_root = cJSON_Parse(user_json);
    int    user_id = 0;
    char  *role = NULL;
    char  *name = NULL;
    if (u_root) {
        cJSON *id_item = cJSON_GetObjectItem(u_root, "id");
        if (id_item && cJSON_IsNumber(id_item)) user_id = id_item->valueint;
        role = json_get_string(u_root, "role");
        name = json_get_string(u_root, "name");
    }
    cJSON_Delete(u_root);

    char token_buf[SESSION_TOKEN_LEN + 1];
    const char *token = NULL;
    if (session_create(db, user_id, role ? role : "", name ? name : "",
                       token_buf, sizeof(token_buf)) == 0)
        token = token_buf;

    cJSON *resp = cJSON_CreateObject();
    cJSON *user_obj = cJSON_CreateObject();
    if (token && resp && user_obj) {
        cJSON_AddStringToObject(resp, "token", token);
        cJSON_AddNumberToObject(user_obj, "id", user_id);
        cJSON_AddStringToObject(user_obj, "username", username);
        cJSON_AddStringToObject(user_obj, "name", name ? name : "");
        cJSON_AddStringToObject(user_obj, "role", role ? role : "");
        cJSON_AddItemToObject(resp, "user", user_obj);

        char *out = cJSON_PrintUnformatted(resp);
        enum MHD_Result ret = reply_json(conn, MHD_HTTP_OK, out);
        cJSON_free(out);
        cJSON_Delete(resp);
        free(user_json);
        free(username);
        free(password);
        free(role);
        free(name);
        return ret;
    }

    cJSON_Delete(resp);
    free(user_json);
    free(username);
    free(password);
    free(role);
    free(name);
    return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "创建会话失败");
}

/* POST /api/v1/auth/logout */
static enum MHD_Result handle_logout(struct MHD_Connection *conn, sqlite3 *db) {
    const char *auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND,
                                                     "Authorization");
    const char *token = extract_bearer_token(auth);
    if (token != NULL) {
        session_destroy(db, token);
    }
    return reply_json(conn, MHD_HTTP_OK, "{\"status\":\"ok\"}");
}

/* GET /api/v1/auth/me */
static enum MHD_Result handle_me(struct MHD_Connection *conn, sqlite3 *db) {
    const char *auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND,
                                                     "Authorization");
    const char *token = extract_bearer_token(auth);
    SessionInfo s_info;
    if (session_lookup(db, token, &s_info) != 0) {
        return reply_error(conn, MHD_HTTP_UNAUTHORIZED, "未登录或 token 已过期");
    }
    SessionInfo *s = &s_info;

    cJSON *resp = cJSON_CreateObject();
    cJSON *user_obj = cJSON_CreateObject();
    if (resp == NULL || user_obj == NULL) {
        cJSON_Delete(resp);
        cJSON_Delete(user_obj);
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                          "{\"error\":\"oom\"}");
    }
    cJSON_AddNumberToObject(user_obj, "id", s->user_id);
    cJSON_AddStringToObject(user_obj, "name", s->name);
    cJSON_AddStringToObject(user_obj, "role", s->role);
    cJSON_AddItemToObject(resp, "user", user_obj);

    char *out = cJSON_PrintUnformatted(resp);
    enum MHD_Result ret = reply_json(conn, MHD_HTTP_OK, out);
    cJSON_free(out);
    cJSON_Delete(resp);
    return ret;
}


/* ── 固定题目接口（管理员与学生使用同一只读接口） ── */

static cJSON *kv_to_question(const char *key, sqlite3 *db) {
    char *json = kv_get_all(db, "qdata", key);
    if (json == NULL) return NULL;

    cJSON *arr = cJSON_Parse(json);
    cJSON_free(json);
    if (arr == NULL || !cJSON_IsArray(arr)) { cJSON_Delete(arr); return NULL; }

    /* 无数据 = 题目不存在 */
    int size = cJSON_GetArraySize(arr);
    if (size == 0) { cJSON_Delete(arr); return NULL; }

    cJSON *obj = cJSON_CreateObject();
    if (obj == NULL) { cJSON_Delete(arr); return NULL; }
    {
        int id_val;
        if (kv_str_to_int(key, &id_val) == 0 && id_val > 0)
            cJSON_AddNumberToObject(obj, "id", id_val);
        else
            cJSON_AddNumberToObject(obj, "id", 0);
    }

    for (int i = 0; i < size; i++) {
        cJSON *item = cJSON_GetArrayItem(arr, i);
        cJSON *name = cJSON_GetObjectItem(item, "name");
        cJSON *val  = cJSON_GetObjectItem(item, "value");
        if (name == NULL || val == NULL || !cJSON_IsString(name) || !cJSON_IsString(val))
            continue;
        const char *n = name->valuestring;
        const char *v = val->valuestring;
        /* 跳过内部字段 */
        if (strcmp(n, "seed_key") == 0 || strcmp(n, "teacher_id") == 0 ||
            strcmp(n, "submitted_by") == 0 || strcmp(n, "reviewed_by") == 0)
            continue;
        if (strcmp(n, "options") == 0 || strcmp(n, "knowledge_points") == 0) {
            cJSON *parsed = cJSON_Parse(v);
            cJSON_AddItemToObject(obj, n, parsed ? parsed : cJSON_CreateArray());
        } else {
            cJSON_AddStringToObject(obj, n, v);
        }
    }
    cJSON_Delete(arr);
    return obj;
}

/* ── 题目写操作辅助 ── */

/* 解析 /{prefix}{id} 的 id。
 * 成功返回正数；失败返回 0（已向 conn 发送 404 响应，body 为 not_found_json）。 */
static long long parse_path_id(struct MHD_Connection *conn, const char *url,
                               const char *prefix, const char *not_found_json) {
    const char *id_text = url + strlen(prefix);
    if (*id_text == '\0') {
        reply_json(conn, MHD_HTTP_NOT_FOUND, not_found_json);
        return 0;
    }
    for (const char *p = id_text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            reply_json(conn, MHD_HTTP_NOT_FOUND, not_found_json);
            return 0;
        }
    }
    errno = 0;
    char *end = NULL;
    long long id = strtoll(id_text, &end, 10);
    if (errno == ERANGE || end == id_text || *end != '\0' || id <= 0) {
        reply_json(conn, MHD_HTTP_NOT_FOUND, not_found_json);
        return 0;
    }
    return id;
}

/* 计算下一个题目 id：由 counters 表原子自增（并发安全）。失败返回 -1。 */
static int next_question_id(sqlite3 *db) {
    int id = 0;
    return id_next(db, "qdata", &id) == 0 ? id : -1;
}

/* 从已解析的请求体中校验并提取题目字段。
 * 规则对齐 docs/questions.md 与 tests 的 check_question：
 *   content 必填非空；type ∈ {single_choice, short_answer}；
 *   single_choice 的 options 为非空 {label,text} 数组且 answer 为某 label；
 *   short_answer 的 options 必须为空数组；knowledge_points 为字符串数组（可选）。
 * 成功返回 0；失败返回 -1（已向 conn 发送 400 响应）。
 * 输出参数均为 malloc 副本（analysis 可为 NULL），调用者负责释放。 */
static int extract_question_fields(struct MHD_Connection *conn,
                                   const cJSON *root,
                                   char **out_content,
                                   char **out_type,
                                   char **out_answer,
                                   char **out_analysis,
                                   char **out_options_json,
                                   char **out_kp_json) {
    *out_content = *out_type = *out_answer = *out_analysis = NULL;
    *out_options_json = *out_kp_json = NULL;

    char *content = json_get_string(root, "content");
    if (content == NULL || content[0] == '\0') {
        free(content);
        reply_error(conn, MHD_HTTP_BAD_REQUEST, "content 为必填非空字段");
        return -1;
    }

    char *type = json_get_string(root, "type");
    if (type == NULL || (strcmp(type, "single_choice") != 0 &&
                         strcmp(type, "short_answer") != 0)) {
        free(content);
        free(type);
        reply_error(conn, MHD_HTTP_BAD_REQUEST,
                    "type 仅支持 single_choice 或 short_answer");
        return -1;
    }

    char *answer = json_get_string(root, "answer");
    if (answer == NULL || answer[0] == '\0') {
        free(content);
        free(type);
        free(answer);
        reply_error(conn, MHD_HTTP_BAD_REQUEST, "answer 为必填非空字段");
        return -1;
    }

    char *analysis = json_get_string(root, "analysis");  /* 可选 */

    /* options：single_choice 必须为非空 {label,text} 数组；short_answer 必须为空数组 */
    cJSON *options = cJSON_GetObjectItem(root, "options");
    char *options_json = NULL;
    if (options != NULL) {
        if (!cJSON_IsArray(options)) {
            free(content); free(type); free(answer); free(analysis);
            reply_error(conn, MHD_HTTP_BAD_REQUEST, "options 必须为数组");
            return -1;
        }
        int n = cJSON_GetArraySize(options);
        if (strcmp(type, "single_choice") == 0) {
            if (n == 0) {
                free(content); free(type); free(answer); free(analysis);
                reply_error(conn, MHD_HTTP_BAD_REQUEST, "单选题至少需要 1 个选项");
                return -1;
            }
            int answer_in_options = 0;
            for (int i = 0; i < n; i++) {
                cJSON *item = cJSON_GetArrayItem(options, i);
                cJSON *label = item ? cJSON_GetObjectItem(item, "label") : NULL;
                cJSON *text  = item ? cJSON_GetObjectItem(item, "text") : NULL;
                if (!cJSON_IsObject(item) || label == NULL || !cJSON_IsString(label) ||
                    label->valuestring[0] == '\0' || text == NULL || !cJSON_IsString(text) ||
                    text->valuestring[0] == '\0') {
                    free(content); free(type); free(answer); free(analysis);
                    reply_error(conn, MHD_HTTP_BAD_REQUEST,
                                "每个选项需包含非空的 label 与 text");
                    return -1;
                }
                if (strcmp(label->valuestring, answer) == 0) answer_in_options = 1;
            }
            if (!answer_in_options) {
                free(content); free(type); free(answer); free(analysis);
                reply_error(conn, MHD_HTTP_BAD_REQUEST,
                            "answer 必须是某个选项的 label");
                return -1;
            }
        } else {
            if (n != 0) {
                free(content); free(type); free(answer); free(analysis);
                reply_error(conn, MHD_HTTP_BAD_REQUEST, "简答题 options 必须为空数组");
                return -1;
            }
        }
        options_json = cJSON_PrintUnformatted(options);
    } else if (strcmp(type, "single_choice") == 0) {
        free(content); free(type); free(answer); free(analysis);
        reply_error(conn, MHD_HTTP_BAD_REQUEST, "单选题必须提供 options");
        return -1;
    } else {
        options_json = strdup("[]");
    }

    /* knowledge_points：可选字符串数组 */
    cJSON *kp = cJSON_GetObjectItem(root, "knowledge_points");
    char *kp_json = NULL;
    if (kp != NULL) {
        if (!cJSON_IsArray(kp)) {
            free(content); free(type); free(answer); free(analysis);
            cJSON_free(options_json);
            reply_error(conn, MHD_HTTP_BAD_REQUEST, "knowledge_points 必须为数组");
            return -1;
        }
        for (int i = 0; i < cJSON_GetArraySize(kp); i++) {
            cJSON *item = cJSON_GetArrayItem(kp, i);
            if (!cJSON_IsString(item)) {
                free(content); free(type); free(answer); free(analysis);
                cJSON_free(options_json);
                reply_error(conn, MHD_HTTP_BAD_REQUEST,
                            "knowledge_points 必须为字符串数组");
                return -1;
            }
        }
        kp_json = cJSON_PrintUnformatted(kp);
    } else {
        kp_json = strdup("[]");
    }

    *out_content = content;
    *out_type = type;
    *out_answer = answer;
    *out_analysis = analysis;
    *out_options_json = options_json;
    *out_kp_json = kp_json;
    return 0;
}

static void free_question_fields(char *content, char *type, char *answer,
                                 char *analysis, char *options_json,
                                 char *kp_json) {
    free(content);
    free(type);
    free(answer);
    free(analysis);
    cJSON_free(options_json);
    cJSON_free(kp_json);
}

/* POST /api/v1/questions：新增题目（任意登录角色，学生提交进入待审核） */
static enum MHD_Result handle_question_create(struct MHD_Connection *conn,
                                              const char *body, size_t body_len,
                                              const AppConfig *cfg,
                                              const SessionInfo *s, sqlite3 *db) {
    (void)cfg;
    (void)body_len;
    if (body == NULL || body[0] == '\0')
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "请求体为空");

    cJSON *root = cJSON_Parse(body);
    if (root == NULL)
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "JSON 解析失败");

    char *content, *type, *answer, *analysis, *options_json, *kp_json;
    if (extract_question_fields(conn, root, &content, &type, &answer,
                                &analysis, &options_json, &kp_json) != 0) {
        cJSON_Delete(root);
        return MHD_YES;
    }
    cJSON_Delete(root);

    int id = next_question_id(db);
    if (id <= 0) {
        free_question_fields(content, type, answer, analysis, options_json, kp_json);
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                           "create question failed");
    }

    char key[32];
    snprintf(key, sizeof(key), "%d", id);
    char uid[32];
    snprintf(uid, sizeof(uid), "%d", s->user_id);

    /* 学生提交进入待审核队列，教师/管理员提交直接生效（active）。 */
    const int is_student = (strcmp(s->role, "student") == 0);
    const char *status = is_student ? "pending" : "active";
    const char *owner_id = is_student ? "" : uid;

    if (kv_set(db, "qdata", key, "content", content) != 0 ||
        kv_set(db, "qdata", key, "options", options_json) != 0 ||
        kv_set(db, "qdata", key, "answer", answer) != 0 ||
        kv_set(db, "qdata", key, "analysis",
               analysis ? analysis : "") != 0 ||
        kv_set(db, "qdata", key, "type", type) != 0 ||
        kv_set(db, "qdata", key, "knowledge_points", kp_json) != 0 ||
        kv_set(db, "qdata", key, "teacher_id", owner_id) != 0 ||
        kv_set(db, "qdata", key, "status", status) != 0 ||
        kv_set(db, "qdata", key, "submitted_by", uid) != 0) {
        free_question_fields(content, type, answer, analysis, options_json, kp_json);
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                           "create question failed");
    }
    free_question_fields(content, type, answer, analysis, options_json, kp_json);

    cJSON *question = kv_to_question(key, db);
    if (question == NULL) {
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                           "create question failed");
    }
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        cJSON_Delete(question);
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "{\"error\":\"oom\"}");
    }
    cJSON_AddItemToObject(resp, "question", question);
    char *json = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    enum MHD_Result ret = reply_json(conn, MHD_HTTP_CREATED, json);
    cJSON_free(json);
    return ret;
}

/* PUT /api/v1/questions/{id}：修改题目（teacher/admin；部分更新，未提供字段保留） */
static enum MHD_Result handle_question_update(struct MHD_Connection *conn,
                                              const char *url, const char *body,
                                              size_t body_len, const AppConfig *cfg,
                                              sqlite3 *db) {
    (void)cfg;
    (void)body_len;
    long long id = parse_path_id(conn, url, "/api/v1/questions/",
                                 "{\"error\":\"question not found\"}");
    if (id == 0) return MHD_YES;

    char key[32];
    snprintf(key, sizeof(key), "%lld", id);

    /* 目标题目必须存在 */
    cJSON *old = kv_to_question(key, db);
    if (old == NULL) {
        return reply_error(conn, MHD_HTTP_NOT_FOUND, "question not found");
    }

    if (body == NULL || body[0] == '\0') {
        cJSON_Delete(old);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "请求体为空");
    }
    cJSON *root = cJSON_Parse(body);
    if (root == NULL) {
        cJSON_Delete(old);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "JSON 解析失败");
    }

    /* 合并：以旧题为基，请求体中出现的字段覆盖（id 不可修改） */
    cJSON *merged = cJSON_Duplicate(old, 1);
    cJSON_Delete(old);
    if (merged == NULL) {
        cJSON_Delete(root);
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "{\"error\":\"oom\"}");
    }
    cJSON_DeleteItemFromObject(merged, "id");

    static const char *editable[] = {
        "content", "answer", "analysis", "type",
        "options", "knowledge_points"
    };
    for (size_t i = 0; i < sizeof(editable) / sizeof(editable[0]); i++) {
        cJSON *item = cJSON_GetObjectItem(root, editable[i]);
        if (item != NULL) {
            cJSON_DeleteItemFromObject(merged, editable[i]);
            cJSON_AddItemToObject(merged, editable[i], cJSON_Duplicate(item, 1));
        }
    }
    /* 请求体必须包含至少一个可更新字段（空对象视为非法） */
    int has_field = 0;
    for (size_t i = 0; i < sizeof(editable) / sizeof(editable[0]); i++) {
        if (cJSON_GetObjectItem(root, editable[i]) != NULL) {
            has_field = 1;
            break;
        }
    }
    if (!has_field) {
        cJSON_Delete(root);
        cJSON_Delete(merged);
        return reply_error(conn, MHD_HTTP_BAD_REQUEST,
                           "请求体未包含任何可更新字段");
    }
    cJSON_Delete(root);

    /* 用合并后的完整负载做统一校验，保证 answer/options/type 一致 */
    char *content, *type, *answer, *analysis, *options_json, *kp_json;
    if (extract_question_fields(conn, merged, &content, &type, &answer,
                                &analysis, &options_json, &kp_json) != 0) {
        cJSON_Delete(merged);
        return MHD_YES;
    }
    cJSON_Delete(merged);

    if (kv_set(db, "qdata", key, "content", content) != 0 ||
        kv_set(db, "qdata", key, "options", options_json) != 0 ||
        kv_set(db, "qdata", key, "answer", answer) != 0 ||
        kv_set(db, "qdata", key, "analysis",
               analysis ? analysis : "") != 0 ||
        kv_set(db, "qdata", key, "type", type) != 0 ||
        kv_set(db, "qdata", key, "knowledge_points", kp_json) != 0) {
        free_question_fields(content, type, answer, analysis, options_json, kp_json);
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                           "update question failed");
    }
    free_question_fields(content, type, answer, analysis, options_json, kp_json);

    cJSON *question = kv_to_question(key, db);
    if (question == NULL) {
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                           "update question failed");
    }
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        cJSON_Delete(question);
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "{\"error\":\"oom\"}");
    }
    cJSON_AddItemToObject(resp, "question", question);
    char *json = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    enum MHD_Result ret = reply_json(conn, MHD_HTTP_OK, json);
    cJSON_free(json);
    return ret;
}

/* DELETE /api/v1/questions/{id}：删除题目（teacher/admin） */
static enum MHD_Result handle_question_delete(struct MHD_Connection *conn,
                                              const char *url,
                                              const AppConfig *cfg, sqlite3 *db) {
    (void)cfg;
    long long id = parse_path_id(conn, url, "/api/v1/questions/",
                                 "{\"error\":\"question not found\"}");
    if (id == 0) return MHD_YES;

    char key[32];
    snprintf(key, sizeof(key), "%lld", id);

    cJSON *question = kv_to_question(key, db);
    if (question == NULL) {
        return reply_error(conn, MHD_HTTP_NOT_FOUND, "question not found");
    }
    cJSON_Delete(question);

    if (kv_delete_key(db, "qdata", key) != 0) {
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                           "delete question failed");
    }

    /* 题目删除联动（docs/exams.md §11，口径 E）：从所有试卷移除该引用并重排 position。
     * 题目已删除成功，试卷侧清理失败只是可修复的最终一致数据，
     * 不回滚为 500，只记录固定分类日志（不含用户内容）。 */
    if (exams_purge_question(db, (int)id) != EXAMS_OK) {
        fprintf(stderr, "[exams] purge_question_failed (question_id=%d)\n", (int)id);
    }

    return reply_json(conn, MHD_HTTP_OK, "{\"status\":\"ok\"}");
}

/* 判断字符串是否以给定后缀结尾。 */
static int str_ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t xlen = strlen(suffix);
    return slen >= xlen && strcmp(s + slen - xlen, suffix) == 0;
}

/* 解析 /api/v1/questions/{id}/review 中的题目 id。
 * 成功返回正数；失败返回 0（已向 conn 发送 404 响应）。 */
static long long parse_review_question_id(struct MHD_Connection *conn,
                                          const char *url) {
    static const char prefix[] = "/api/v1/questions/";
    static const char suffix[] = "/review";
    const size_t plen = sizeof(prefix) - 1;
    const size_t slen = sizeof(suffix) - 1;

    if (strncmp(url, prefix, plen) != 0) {
        reply_json(conn, MHD_HTTP_NOT_FOUND, "{\"error\":\"question not found\"}");
        return 0;
    }
    size_t ulen = strlen(url);
    if (ulen <= plen + slen || strcmp(url + ulen - slen, suffix) != 0) {
        reply_json(conn, MHD_HTTP_NOT_FOUND, "{\"error\":\"question not found\"}");
        return 0;
    }

    const char *id_start = url + plen;
    size_t id_len = ulen - plen - slen;
    char idbuf[32];
    if (id_len >= sizeof(idbuf)) {
        reply_json(conn, MHD_HTTP_NOT_FOUND, "{\"error\":\"question not found\"}");
        return 0;
    }
    memcpy(idbuf, id_start, id_len);
    idbuf[id_len] = '\0';
    for (size_t i = 0; i < id_len; i++) {
        if (!isdigit((unsigned char)idbuf[i])) {
            reply_json(conn, MHD_HTTP_NOT_FOUND, "{\"error\":\"question not found\"}");
            return 0;
        }
    }

    errno = 0;
    char *end = NULL;
    long long id = strtoll(idbuf, &end, 10);
    if (errno == ERANGE || end == idbuf || *end != '\0' || id <= 0) {
        reply_json(conn, MHD_HTTP_NOT_FOUND, "{\"error\":\"question not found\"}");
        return 0;
    }
    return id;
}

/* POST /api/v1/questions/{id}/review：审核待审核题目（仅 teacher）。 */
static enum MHD_Result handle_question_review(struct MHD_Connection *conn,
                                              const char *url, const char *body,
                                              size_t body_len, const AppConfig *cfg,
                                              const SessionInfo *s, sqlite3 *db) {
    (void)cfg;
    (void)body_len;
    long long id = parse_review_question_id(conn, url);
    if (id == 0) return MHD_YES;

    if (body == NULL || body[0] == '\0')
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "请求体为空");
    cJSON *root = cJSON_Parse(body);
    if (root == NULL)
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "JSON 解析失败");
    char *action = json_get_string(root, "action");
    cJSON_Delete(root);
    if (action == NULL)
        return reply_error(conn, MHD_HTTP_BAD_REQUEST, "缺少 action 字段");
    const int approve = (strcmp(action, "approve") == 0);
    const int reject = (strcmp(action, "reject") == 0);
    free(action);
    if (!approve && !reject)
        return reply_error(conn, MHD_HTTP_BAD_REQUEST,
                           "action 仅支持 approve 或 reject");

    char key[32];
    snprintf(key, sizeof(key), "%lld", id);

    cJSON *question = kv_to_question(key, db);
    if (question == NULL)
        return reply_error(conn, MHD_HTTP_NOT_FOUND, "question not found");
    cJSON *status_item = cJSON_GetObjectItem(question, "status");
    const char *status = (status_item && cJSON_IsString(status_item))
                             ? status_item->valuestring : "";
    const int is_pending = (strcmp(status, "pending") == 0);
    cJSON_Delete(question);
    if (!is_pending)
        return reply_error(conn, MHD_HTTP_CONFLICT, "题目不在待审核状态");

    char reviewer[32];
    snprintf(reviewer, sizeof(reviewer), "%d", s->user_id);

    int failed;
    /* 先写归属/审核人，最后再改 status，压缩“已生效但归属缺失”的中间态窗口。
     * 注意：多次 kv_set 仍是独立 autocommit，非事务；单线程下无并发竞态，但极端
     * 磁盘/DB 故障可能部分写入。TODO：为 kv_store 增加事务包装，升级多线程时需加锁。 */
    if (approve) {
        failed = kv_set(db, "qdata", key, "teacher_id", reviewer) != 0 ||
                 kv_set(db, "qdata", key, "reviewed_by", reviewer) != 0 ||
                 kv_set(db, "qdata", key, "status", "active") != 0;
    } else {
        failed = kv_set(db, "qdata", key, "reviewed_by", reviewer) != 0 ||
                 kv_set(db, "qdata", key, "status", "rejected") != 0;
    }
    if (failed)
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                           "review question failed");

    cJSON *updated = kv_to_question(key, db);
    if (updated == NULL)
        return reply_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                           "review question failed");
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        cJSON_Delete(updated);
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, "{\"error\":\"oom\"}");
    }
    cJSON_AddItemToObject(resp, "question", updated);
    char *json = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    enum MHD_Result ret = reply_json(conn, MHD_HTTP_OK, json);
    cJSON_free(json);
    return ret;
}

static enum MHD_Result handle_questions(struct MHD_Connection *conn,
                                        const char *url, const char *method,
                                        const char *body, size_t body_len,
                                        const AppConfig *cfg, sqlite3 *db) {
    const char *auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    SessionInfo s_info;
    if (session_lookup(db, extract_bearer_token(auth), &s_info) != 0) {
        return reply_json(conn, MHD_HTTP_UNAUTHORIZED,
                          "{\"error\":\"未登录或 token 已过期\"}");
    }
    SessionInfo *s = &s_info;

    /* PUT/DELETE 仅教师/管理员；审核仅教师；POST 新增对任意登录角色开放。 */
    const int is_review = (strcmp(method, "POST") == 0 &&
                           strncmp(url, "/api/v1/questions/",
                                   sizeof("/api/v1/questions/") - 1) == 0 &&
                           str_ends_with(url, "/review"));
    if ((strcmp(method, "PUT") == 0 || strcmp(method, "DELETE") == 0) &&
        strcmp(s->role, "teacher") != 0 && strcmp(s->role, "admin") != 0) {
        return reply_error(conn, MHD_HTTP_FORBIDDEN,
                           "仅教师或管理员可执行此操作");
    }
    if (is_review && strcmp(s->role, "teacher") != 0) {
        return reply_error(conn, MHD_HTTP_FORBIDDEN, "仅教师可执行审核");
    }

    if (strcmp(method, "GET") == 0) {
        /* 读接口不创建空数据库；数据库丢失应是 500，不能伪装成空列表或 404。 */
        if (access(cfg->db_path, R_OK) != 0) {
            return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                              "{\"error\":\"query questions failed\"}");
        }

        if (strcmp(url, "/api/v1/questions") == 0) {
            /* 列表：默认只返回 active；pending/rejected 仅教师/管理员可查。 */
            const char *status_filter =
                MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "status");
            const char *want_status = "active";
            if (status_filter != NULL && strcmp(status_filter, "active") != 0) {
                if (strcmp(s->role, "teacher") != 0 && strcmp(s->role, "admin") != 0) {
                    return reply_error(conn, MHD_HTTP_FORBIDDEN,
                                       "仅教师或管理员可执行此操作");
                }
                if (strcmp(status_filter, "pending") == 0) {
                    want_status = "pending";
                } else if (strcmp(status_filter, "rejected") == 0) {
                    want_status = "rejected";
                } else {
                    return reply_error(conn, MHD_HTTP_BAD_REQUEST,
                                       "status 仅支持 active/pending/rejected");
                }
            }

            int count;
            char **keys = kv_list_keys(db, "qdata", &count);
            if (keys == NULL) {
                return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                  "{\"error\":\"query questions failed\"}");
            }

            cJSON *root = cJSON_CreateObject();
            cJSON *arr  = cJSON_AddArrayToObject(root, "questions");
            for (int i = 0; i < count; i++) {
                char *st = kv_get(db, "qdata", keys[i], "status");
                int match = (st != NULL) ? (strcmp(st, want_status) == 0)
                                         : (strcmp(want_status, "active") == 0);
                free(st);
                if (!match) continue;
                cJSON *q = kv_to_question(keys[i], db);
                if (q) cJSON_AddItemToArray(arr, q);
            }
            kv_free_str_array(keys);

            char *json = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
            enum MHD_Result ret = reply_json(conn, MHD_HTTP_OK, json);
            cJSON_free(json);
            return ret;
        } else {
            /* 单题查询 */
            long long id = parse_path_id(conn, url, "/api/v1/questions/",
                                 "{\"error\":\"question not found\"}");
            if (id == 0) return MHD_YES;

            char key[32];
            snprintf(key, sizeof(key), "%lld", id);

            cJSON *question = kv_to_question(key, db);
            if (question == NULL) {
                return reply_json(conn, MHD_HTTP_NOT_FOUND,
                                  "{\"error\":\"question not found\"}");
            }

            /* 详情可见性：active 对所有登录角色可见；pending/rejected
             * 仅 teacher/admin 或提交人本人可见，否则按 404 处理（不泄露存在性）。 */
            char *status = kv_get(db, "qdata", key, "status");
            int is_active = (status == NULL || strcmp(status, "active") == 0);
            int is_staff = (strcmp(s->role, "teacher") == 0 ||
                            strcmp(s->role, "admin") == 0);
            int is_owner = 0;
            if (!is_active && !is_staff) {
                char *submitted = kv_get(db, "qdata", key, "submitted_by");
                if (submitted != NULL) {
                    is_owner = (atoi(submitted) == s->user_id);
                    free(submitted);
                }
            }
            free(status);
            if (!is_active && !is_staff && !is_owner) {
                cJSON_Delete(question);
                return reply_json(conn, MHD_HTTP_NOT_FOUND,
                                  "{\"error\":\"question not found\"}");
            }

            cJSON *root = cJSON_CreateObject();
            cJSON_AddItemToObject(root, "question", question);
            char *json = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
            enum MHD_Result ret = reply_json(conn, MHD_HTTP_OK, json);
            cJSON_free(json);
            return ret;
        }
    }

    if (strcmp(method, "POST") == 0 &&
        strcmp(url, "/api/v1/questions") == 0) {
        return handle_question_create(conn, body, body_len, cfg, s, db);
    }

    if (is_review) {
        return handle_question_review(conn, url, body, body_len, cfg, s, db);
    }

    if (strcmp(method, "PUT") == 0 &&
        strncmp(url, "/api/v1/questions/", sizeof("/api/v1/questions/") - 1) == 0) {
        return handle_question_update(conn, url, body, body_len, cfg, db);
    }

    if (strcmp(method, "DELETE") == 0 &&
        strncmp(url, "/api/v1/questions/", sizeof("/api/v1/questions/") - 1) == 0) {
        return handle_question_delete(conn, url, cfg, db);
    }

    /* 其余方法 → 405 */
    struct MHD_Response *resp = MHD_create_response_from_buffer(
        sizeof("{\"error\":\"method not allowed\"}") - 1,
        (void *)"{\"error\":\"method not allowed\"}", MHD_RESPMEM_PERSISTENT);
    if (resp == NULL) return MHD_NO;
    MHD_add_response_header(resp, "Content-Type", "application/json; charset=utf-8");
    MHD_add_response_header(resp, "Allow", "GET, POST, PUT, DELETE");
    enum MHD_Result ret = MHD_queue_response(conn, MHD_HTTP_METHOD_NOT_ALLOWED, resp);
    MHD_destroy_response(resp);
    return ret;
}


/* ── 试卷接口（F03）：读、创建、元数据写、状态切换 ── */

static unsigned int exams_http_status(ExamsError error) {
    switch (error) {
        case EXAMS_NOT_FOUND: return MHD_HTTP_NOT_FOUND;
        case EXAMS_INVALID_REQUEST:
        case EXAMS_INVALID_LAYOUT:
        case EXAMS_INVALID_QUESTION: return MHD_HTTP_BAD_REQUEST;
        case EXAMS_ARCHIVED: return MHD_HTTP_CONFLICT;
        case EXAMS_STORE_FAILED: return MHD_HTTP_INTERNAL_SERVER_ERROR;
        default: return MHD_HTTP_INTERNAL_SERVER_ERROR;
    }
}

static const char *exams_code_of(ExamsError error) {
    switch (error) {
        case EXAMS_NOT_FOUND: return "EXAM_NOT_FOUND";
        case EXAMS_INVALID_REQUEST: return "EXAM_INVALID_REQUEST";
        case EXAMS_INVALID_LAYOUT: return "EXAM_INVALID_LAYOUT";
        case EXAMS_INVALID_QUESTION: return "EXAM_INVALID_QUESTION";
        case EXAMS_ARCHIVED: return "EXAM_ARCHIVED";
        case EXAMS_STORE_FAILED: return "EXAM_STORE_FAILED";
        default: return "EXAM_STORE_FAILED";
    }
}

static enum MHD_Result reply_exam_error(struct MHD_Connection *conn,
                                        unsigned int status, const char *code,
                                        const char *message) {
    cJSON *root = cJSON_CreateObject();
    if (root == NULL ||
        cJSON_AddStringToObject(root, "error", message) == NULL ||
        cJSON_AddStringToObject(root, "code", code) == NULL) {
        cJSON_Delete(root);
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                          "{\"error\":\"服务器内部错误\",\"code\":\"INTERNAL_ERROR\"}");
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL)
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                          "{\"error\":\"服务器内部错误\",\"code\":\"INTERNAL_ERROR\"}");
    enum MHD_Result ret = reply_json(conn, status, json);
    cJSON_free(json);
    return ret;
}

static enum MHD_Result reply_exam_not_allowed(struct MHD_Connection *conn,
                                              const char *allow) {
    cJSON *root = cJSON_CreateObject();
    if (root == NULL ||
        cJSON_AddStringToObject(root, "error", "请求方法不支持") == NULL ||
        cJSON_AddStringToObject(root, "code", "METHOD_NOT_ALLOWED") == NULL) {
        cJSON_Delete(root);
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                          "{\"error\":\"服务器内部错误\",\"code\":\"INTERNAL_ERROR\"}");
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) return MHD_NO;
    struct MHD_Response *resp = MHD_create_response_from_buffer(
        strlen(json), json, MHD_RESPMEM_MUST_COPY);
    cJSON_free(json);
    if (resp == NULL) return MHD_NO;
    MHD_add_response_header(resp, "Content-Type", "application/json; charset=utf-8");
    MHD_add_response_header(resp, "Allow", allow);
    MHD_add_response_header(resp, "Cache-Control", "no-store");
    enum MHD_Result ret = MHD_queue_response(conn, MHD_HTTP_METHOD_NOT_ALLOWED, resp);
    MHD_destroy_response(resp);
    return ret;
}

/* 解析请求体为 JSON 对象，且字段都在 allowed 内；失败返回 NULL（已回复 400）。 */
static cJSON *exams_parse_body(struct MHD_Connection *conn, const char *body,
                               size_t body_len, const char **allowed,
                               size_t allowed_count) {
    (void)body_len;
    if (body == NULL || body[0] == '\0') {
        reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXAM_INVALID_REQUEST",
                         "请求体为空");
        return NULL;
    }
    cJSON *root = cJSON_Parse(body);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXAM_INVALID_REQUEST",
                         "JSON 解析失败");
        return NULL;
    }
    for (cJSON *item = root->child; item != NULL; item = item->next) {
        int ok = 0;
        for (size_t i = 0; i < allowed_count; i++) {
            if (strcmp(item->string, allowed[i]) == 0) { ok = 1; break; }
        }
        if (!ok) {
            cJSON_Delete(root);
            reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXAM_INVALID_REQUEST",
                             "请求包含不允许的字段");
            return NULL;
        }
    }
    return root;
}

/* 读取整卷详情；失败时按错误码回复（不存在 → 404，存储异常 → 500）并返回 NULL。
 * 悬空引用等存储异常必须与「不存在 / 不可见」区分（docs/exams.md §4.2、§8）。 */
static cJSON *exam_detail_or_reply(struct MHD_Connection *conn, sqlite3 *db,
                                   int exam_id) {
    cJSON *detail = NULL;
    ExamsError err = exams_get(db, exam_id, &detail);
    if (err == EXAMS_OK) return detail;

    reply_exam_error(conn, exams_http_status(err), exams_code_of(err),
                     err == EXAMS_NOT_FOUND ? "exam not found" : "读取试卷失败");
    return NULL;
}

/* 写操作前置校验：整卷必须能读回，否则拒绝写入，
 * 避免「已写入但响应 500」的半成功（docs/exams.md §5）。 */
static int exam_readable_or_reply(struct MHD_Connection *conn, sqlite3 *db,
                                  int exam_id) {
    cJSON *detail = exam_detail_or_reply(conn, db, exam_id);
    if (detail == NULL) return 0;
    cJSON_Delete(detail);
    return 1;
}

/* 读取并返回 {"exam":{...}}。 */
static enum MHD_Result respond_exam_detail(struct MHD_Connection *conn,
                                           int exam_id, const AppConfig *cfg,
                                           unsigned int status, sqlite3 *db) {
    (void)cfg;
    cJSON *detail = exam_detail_or_reply(conn, db, exam_id);
    if (detail == NULL) return MHD_YES;
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL || cJSON_AddItemToObject(resp, "exam", detail) == 0) {
        cJSON_Delete(resp);
        cJSON_Delete(detail);
        return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                "EXAM_STORE_FAILED", "读取试卷失败");
    }
    char *json = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    enum MHD_Result ret = reply_json(conn, status, json);
    cJSON_free(json);
    return ret;
}

/* 鉴权用：读取试卷创建者（只读元数据，不内联题目）。
 * 悬空引用不影响鉴权，所有者因此仍能删除需要修复的试卷（docs/exams.md §11）。
 * 失败时已回复（404 / 500）并返回 0；成功返回 1 并写 *owner。 */
static int exam_owner(struct MHD_Connection *conn, sqlite3 *db, int exam_id,
                      int *owner) {
    if (owner != NULL) *owner = 0;
    ExamsError err = exams_meta_get(db, exam_id, owner, NULL, 0);
    if (err == EXAMS_OK) return 1;

    reply_exam_error(conn, exams_http_status(err), exams_code_of(err),
                     err == EXAMS_NOT_FOUND ? "exam not found" : "读取试卷失败");
    return 0;
}

/* 处理 /api/v1/exams/{id}（无 /questions 后缀）。 */
static enum MHD_Result handle_exam_item(struct MHD_Connection *conn, int exam_id,
                                        const char *method, const char *body,
                                        size_t body_len, const AppConfig *cfg,
                                        const SessionInfo *s, sqlite3 *db) {
    if (strcmp(method, "GET") == 0) {
        /* 存在性与可见性只看元数据：悬空引用不影响可见性判定，
         * 也不会让不可见角色（如 student 读 archived 卷）看到 500（§4.2）。 */
        int owner = 0;
        char exam_status[16];
        ExamsError merr = exams_meta_get(db, exam_id, &owner, exam_status,
                                         sizeof(exam_status));
        if (merr != EXAMS_OK) {
            return reply_exam_error(conn, exams_http_status(merr), exams_code_of(merr),
                                    merr == EXAMS_NOT_FOUND ? "exam not found"
                                                            : "读取试卷失败");
        }
        int visible = (strcmp(s->role, "admin") == 0);
        if (!visible && strcmp(s->role, "teacher") == 0)
            visible = (owner == s->user_id);
        if (!visible && strcmp(s->role, "student") == 0)
            visible = (strcmp(exam_status, "active") == 0);
        if (!visible)
            return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXAM_NOT_FOUND",
                                    "exam not found");
        return respond_exam_detail(conn, exam_id, cfg, MHD_HTTP_OK, db);
    }

    /* 写操作：角色门槛先于资源存在性（student 一律 403）。 */
    if (strcmp(s->role, "teacher") != 0 && strcmp(s->role, "admin") != 0) {
        return reply_exam_error(conn, MHD_HTTP_FORBIDDEN, "EXAM_FORBIDDEN",
                                "仅教师或管理员可操作试卷");
    }

    if (strcmp(method, "DELETE") == 0) {
        int owner = 0;
        if (!exam_owner(conn, db, exam_id, &owner)) return MHD_YES;
        if (strcmp(s->role, "teacher") == 0 && owner != s->user_id)
            return reply_exam_error(conn, MHD_HTTP_FORBIDDEN, "EXAM_FORBIDDEN",
                                    "不能操作他人的试卷");
        ExamsError err = exams_delete(db, exam_id);
        if (err != EXAMS_OK)
            return reply_exam_error(conn, exams_http_status(err), exams_code_of(err),
                                    "删除试卷失败");
        return reply_json(conn, MHD_HTTP_OK, "{\"status\":\"ok\"}");
    }

    if (strcmp(method, "PUT") == 0) {
        int owner = 0;
        if (!exam_owner(conn, db, exam_id, &owner)) return MHD_YES;
        if (strcmp(s->role, "teacher") == 0 && owner != s->user_id)
            return reply_exam_error(conn, MHD_HTTP_FORBIDDEN, "EXAM_FORBIDDEN",
                                    "不能操作他人的试卷");
        static const char *allowed[] = { "name", "description" };
        cJSON *root = exams_parse_body(conn, body, body_len, allowed, 2);
        if (root == NULL) return MHD_YES;
        cJSON *name = cJSON_GetObjectItem(root, "name");
        cJSON *desc = cJSON_GetObjectItem(root, "description");
        if (name == NULL && desc == NULL) {
            cJSON_Delete(root);
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXAM_INVALID_REQUEST",
                                    "请求体未包含任何可更新字段");
        }
        if ((name != NULL && !cJSON_IsString(name)) ||
            (desc != NULL && !cJSON_IsString(desc))) {
            cJSON_Delete(root);
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXAM_INVALID_REQUEST",
                                    "name/description 字段类型不正确");
        }
        if (!exam_readable_or_reply(conn, db, exam_id)) {
            cJSON_Delete(root);
            return MHD_YES;
        }
        ExamsError err = exams_update_meta(db, exam_id,
                                           name ? name->valuestring : NULL,
                                           desc ? desc->valuestring : NULL);
        cJSON_Delete(root);
        if (err != EXAMS_OK)
            return reply_exam_error(conn, exams_http_status(err), exams_code_of(err),
                                    "修改试卷失败");
        return respond_exam_detail(conn, exam_id, cfg, MHD_HTTP_OK, db);
    }

    if (strcmp(method, "PATCH") == 0) {
        int owner = 0;
        if (!exam_owner(conn, db, exam_id, &owner)) return MHD_YES;
        if (strcmp(s->role, "teacher") == 0 && owner != s->user_id)
            return reply_exam_error(conn, MHD_HTTP_FORBIDDEN, "EXAM_FORBIDDEN",
                                    "不能操作他人的试卷");
        static const char *allowed[] = { "status" };
        cJSON *root = exams_parse_body(conn, body, body_len, allowed, 1);
        if (root == NULL) return MHD_YES;
        cJSON *status = cJSON_GetObjectItem(root, "status");
        if (!cJSON_IsString(status)) {
            cJSON_Delete(root);
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXAM_INVALID_REQUEST",
                                    "status 字段类型不正确");
        }
        if (!exam_readable_or_reply(conn, db, exam_id)) {
            cJSON_Delete(root);
            return MHD_YES;
        }
        ExamsError err = exams_set_status(db, exam_id, status->valuestring);
        cJSON_Delete(root);
        if (err != EXAMS_OK)
            return reply_exam_error(conn, exams_http_status(err), exams_code_of(err),
                                    "切换状态失败");
        return respond_exam_detail(conn, exam_id, cfg, MHD_HTTP_OK, db);
    }

    return reply_exam_not_allowed(conn, "GET, PUT, PATCH, DELETE");
}

/* 解析完整的正十进制 id（必须到 '\0' 为止）；成功返回 0 并写 *out。
 * 尾随 '/' 或额外路径段一律视为非法，由调用方映射为 404（docs/exams.md §4.2）。 */
static int parse_leading_id(const char *text, long long *out) {
    if (text == NULL || *text == '\0') return -1;
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') return -1;
    }
    errno = 0;
    char *end = NULL;
    long long id = strtoll(text, &end, 10);
    if (errno == ERANGE || end == text || id <= 0) return -1;
    if (*end != '\0') return -1;
    *out = id;
    return 0;
}

/* 校验当前会话是否为该试卷的写操作主体；不满足时已回复并返回 0。 */
static int exam_writable(struct MHD_Connection *conn, const AppConfig *cfg,
                         int exam_id, const SessionInfo *s, sqlite3 *db) {
    (void)cfg;
    if (strcmp(s->role, "teacher") != 0 && strcmp(s->role, "admin") != 0) {
        reply_exam_error(conn, MHD_HTTP_FORBIDDEN, "EXAM_FORBIDDEN",
                         "仅教师或管理员可操作试卷");
        return 0;
    }
    int owner = 0;
    if (!exam_owner(conn, db, exam_id, &owner)) return 0;
    if (strcmp(s->role, "teacher") == 0 && owner != s->user_id) {
        reply_exam_error(conn, MHD_HTTP_FORBIDDEN, "EXAM_FORBIDDEN",
                         "不能操作他人的试卷");
        return 0;
    }
    /* 编排类写操作都要能回读整卷：读不回来即拒绝写入，避免「已写入但 500」（§5）。 */
    if (!exam_readable_or_reply(conn, db, exam_id)) return 0;
    return 1;
}

/* /api/v1/exams/{id}/questions：整体替换 / 追加单题 */
static enum MHD_Result handle_exam_questions(struct MHD_Connection *conn,
                                             int exam_id, const char *method,
                                             const char *body, size_t body_len,
                                             const AppConfig *cfg, const SessionInfo *s,
                                             sqlite3 *db) {
    if (!exam_writable(conn, cfg, exam_id, s, db)) return MHD_YES;

    if (strcmp(method, "PUT") == 0) {
        static const char *allowed[] = { "questions" };
        cJSON *root = exams_parse_body(conn, body, body_len, allowed, 1);
        if (root == NULL) return MHD_YES;
        cJSON *questions = cJSON_GetObjectItem(root, "questions");
        if (!cJSON_IsArray(questions)) {
            cJSON_Delete(root);
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXAM_INVALID_REQUEST",
                                    "questions 必须为数组");
        }
        ExamsError err = exams_set_questions(db, exam_id, questions);
        cJSON_Delete(root);
        if (err != EXAMS_OK)
            return reply_exam_error(conn, exams_http_status(err), exams_code_of(err),
                                    "更新题目编排失败");
        return respond_exam_detail(conn, exam_id, cfg, MHD_HTTP_OK, db);
    }

    if (strcmp(method, "POST") == 0) {
        static const char *allowed[] = { "question_id", "score" };
        cJSON *root = exams_parse_body(conn, body, body_len, allowed, 2);
        if (root == NULL) return MHD_YES;
        cJSON *qid = cJSON_GetObjectItem(root, "question_id");
        cJSON *score = cJSON_GetObjectItem(root, "score");
        if (!cJSON_IsNumber(qid) || qid->valueint <= 0 ||
            (double)qid->valueint != qid->valuedouble || !cJSON_IsNumber(score)) {
            cJSON_Delete(root);
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXAM_INVALID_REQUEST",
                                    "question_id/score 字段不正确");
        }
        ExamsError err = exams_append_question(db, exam_id, qid->valueint,
                                               score->valuedouble);
        cJSON_Delete(root);
        if (err != EXAMS_OK)
            return reply_exam_error(conn, exams_http_status(err), exams_code_of(err),
                                    "追加题目失败");
        return respond_exam_detail(conn, exam_id, cfg, MHD_HTTP_CREATED, db);
    }

    return reply_exam_not_allowed(conn, "PUT, POST");
}

/* /api/v1/exams/{id}/questions/{qid}：移除单题 */
static enum MHD_Result handle_exam_question_item(struct MHD_Connection *conn,
                                                 int exam_id, int qid,
                                                 const char *method,
                                                 const AppConfig *cfg,
                                                 const SessionInfo *s, sqlite3 *db) {
    if (!exam_writable(conn, cfg, exam_id, s, db)) return MHD_YES;

    if (strcmp(method, "DELETE") == 0) {
        ExamsError err = exams_remove_question(db, exam_id, qid);
        if (err != EXAMS_OK)
            return reply_exam_error(conn, exams_http_status(err), exams_code_of(err),
                                    "移除题目失败");
        return respond_exam_detail(conn, exam_id, cfg, MHD_HTTP_OK, db);
    }
    return reply_exam_not_allowed(conn, "DELETE");
}

/* ── 试卷导出（F09）：四格式文件 + 导出策略 ── */

static int export_query_flag(struct MHD_Connection *conn, const char *name,
                             int fallback, int *out) {
    const char *value = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, name);
    if (value == NULL) {
        *out = fallback;
        return 0;
    }
    if (strcmp(value, "1") == 0 || strcasecmp(value, "true") == 0) {
        *out = 1;
        return 0;
    }
    if (strcmp(value, "0") == 0 || strcasecmp(value, "false") == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

static char *export_asprintf(const char *fmt, ...) {
    va_list ap;
    va_list copy;
    va_start(ap, fmt);
    va_copy(copy, ap);
    int needed = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (needed < 0) {
        va_end(copy);
        return NULL;
    }
    char *text = malloc((size_t)needed + 1);
    if (text != NULL) (void)vsnprintf(text, (size_t)needed + 1, fmt, copy);
    va_end(copy);
    return text;
}

/* 卷名清洗：丢弃控制字符与响应头危险字符，按 UTF-8 边界截断到 60 字节。 */
static char *export_safe_name(const char *name) {
    size_t len = (name != NULL) ? strlen(name) : 0;
    char *out = malloc(len + 1);
    if (out == NULL) return NULL;
    size_t used = 0;
    for (size_t i = 0; i < len && used < 60;) {
        unsigned char ch = (unsigned char)name[i];
        size_t step = 1;
        if ((ch & 0xF8) == 0xF0) step = 4;
        else if ((ch & 0xF0) == 0xE0) step = 3;
        else if ((ch & 0xE0) == 0xC0) step = 2;
        if (i + step > len) break;
        if (ch < 0x20 || ch == 0x7F || ch == '"' || ch == '\\' || ch == '/' ||
            ch == ';' || ch == '%') {
            out[used++] = '_';
            i += 1;
            continue;
        }
        if (used + step > 60) break;
        memcpy(out + used, name + i, step);
        used += step;
        i += step;
    }
    out[used] = '\0';
    return out;
}

/* RFC 5987 percent-encoding（filename* 用）。 */
static char *export_percent_encode(const char *text) {
    static const char hex[] = "0123456789ABCDEF";
    size_t len = strlen(text);
    char *out = malloc(len * 3 + 1);
    if (out == NULL) return NULL;
    size_t used = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)text[i];
        int plain = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' ||
                    ch == '_' || ch == '~';
        if (plain) {
            out[used++] = (char)ch;
        } else {
            out[used++] = '%';
            out[used++] = hex[ch >> 4];
            out[used++] = hex[ch & 0x0F];
        }
    }
    out[used] = '\0';
    return out;
}

static char *export_disposition(const cJSON *exam, int exam_id,
                                const char *extension) {
    const cJSON *name = cJSON_GetObjectItem(exam, "name");
    const char *exam_name = (cJSON_IsString(name) && name->valuestring != NULL &&
                             name->valuestring[0])
                                ? name->valuestring
                                : "";
    char *safe = export_safe_name(exam_name);
    if (safe == NULL) return NULL;
    char *full = (safe[0] != '\0')
                     ? export_asprintf("exam-%d-%s.%s", exam_id, safe, extension)
                     : export_asprintf("exam-%d.%s", exam_id, extension);
    free(safe);
    if (full == NULL) return NULL;
    char *encoded = export_percent_encode(full);
    free(full);
    if (encoded == NULL) return NULL;
    char *disposition = export_asprintf(
        "attachment; filename=\"exam-%d.%s\"; filename*=UTF-8''%s",
        exam_id, extension, encoded);
    free(encoded);
    return disposition;
}

static enum MHD_Result reply_export_file(struct MHD_Connection *conn,
                                         ExportBuffer *buffer,
                                         const char *content_type,
                                         const char *disposition) {
    struct MHD_Response *resp = MHD_create_response_from_buffer(
        buffer->len, buffer->data, MHD_RESPMEM_MUST_FREE);
    if (resp == NULL) {
        export_buffer_free(buffer);
        return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                "EXPORT_STORE_FAILED", "构造文件响应失败");
    }
    buffer->data = NULL;
    buffer->len = 0;
    MHD_add_response_header(resp, "Content-Type", content_type);
    if (disposition != NULL) {
        MHD_add_response_header(resp, "Content-Disposition", disposition);
    }
    MHD_add_response_header(resp, "Cache-Control", "no-store");
    MHD_add_response_header(resp, "X-Content-Type-Options", "nosniff");
    enum MHD_Result ret = MHD_queue_response(conn, MHD_HTTP_OK, resp);
    MHD_destroy_response(resp);
    return ret;
}

static enum MHD_Result respond_export_policy(struct MHD_Connection *conn,
                                             const AppConfig *cfg, int exam_id,
                                             sqlite3 *db) {
    (void)cfg;
    int allow_export = 1;
    int allow_answers = 1;
    if (export_policy_get(db, exam_id, &allow_export, &allow_answers) != EXPORT_OK) {
        return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                "EXPORT_STORE_FAILED", "读取导出策略失败");
    }

    static const char *formats[] = { "pdf", "markdown", "latex", "docx" };
    cJSON *root = cJSON_CreateObject();
    int ok = (root != NULL);
    cJSON *policy = ok ? cJSON_AddObjectToObject(root, "export_policy") : NULL;
    if (ok && policy == NULL) ok = 0;
    if (ok) ok = cJSON_AddBoolToObject(policy, "allow_export",
                                       allow_export ? 1 : 0) != NULL;
    if (ok) ok = cJSON_AddBoolToObject(policy, "allow_answers",
                                       allow_answers ? 1 : 0) != NULL;
    cJSON *caps = ok ? cJSON_AddObjectToObject(root, "capabilities") : NULL;
    if (ok && caps == NULL) ok = 0;
    cJSON *list = ok ? cJSON_AddArrayToObject(caps, "formats") : NULL;
    if (ok && list == NULL) ok = 0;
    for (size_t i = 0; ok && i < sizeof formats / sizeof formats[0]; i++) {
        if (cJSON_AddItemToArray(list, cJSON_CreateString(formats[i])) == 0) ok = 0;
    }
    if (ok) ok = cJSON_AddBoolToObject(caps, "ai_answer",
                                       export_ai_available() ? 1 : 0) != NULL;

    char *json = ok ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    if (json == NULL) {
        return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                "EXPORT_STORE_FAILED", "读取导出策略失败");
    }
    enum MHD_Result ret = reply_json(conn, MHD_HTTP_OK, json);
    cJSON_free(json);
    return ret;
}

static enum MHD_Result handle_export_policy_put(struct MHD_Connection *conn,
                                                int exam_id, const char *body,
                                                size_t body_len,
                                                const AppConfig *cfg, sqlite3 *db) {
    (void)body_len;
    if (body == NULL || body[0] == '\0') {
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                "EXPORT_INVALID_REQUEST", "请求体为空");
    }
    cJSON *root = cJSON_ParseWithOpts(body, NULL, 1);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                "EXPORT_INVALID_REQUEST", "JSON 解析失败");
    }

    static const char *allowed[] = { "allow_export", "allow_answers" };
    int has_field = 0;
    for (cJSON *item = root->child; item != NULL; item = item->next) {
        int known = 0;
        for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++) {
            if (item->string != NULL && strcmp(item->string, allowed[i]) == 0) {
                known = 1;
                break;
            }
        }
        if (!known || !cJSON_IsBool(item)) {
            cJSON_Delete(root);
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                    "EXPORT_INVALID_REQUEST",
                                    "allow_export/allow_answers 必须为布尔值");
        }
        has_field = 1;
    }
    if (!has_field) {
        cJSON_Delete(root);
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                "EXPORT_INVALID_REQUEST",
                                "请求体未包含任何可更新字段");
    }

    int allow_export = 1;
    int allow_answers = 1;
    if (export_policy_get(db, exam_id, &allow_export, &allow_answers) != EXPORT_OK) {
        cJSON_Delete(root);
        return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                "EXPORT_STORE_FAILED", "读取导出策略失败");
    }
    cJSON *export_field = cJSON_GetObjectItem(root, "allow_export");
    cJSON *answer_field = cJSON_GetObjectItem(root, "allow_answers");
    if (export_field != NULL) allow_export = cJSON_IsTrue(export_field) ? 1 : 0;
    if (answer_field != NULL) allow_answers = cJSON_IsTrue(answer_field) ? 1 : 0;
    cJSON_Delete(root);

    ExportError err = export_policy_set(db, exam_id, allow_export, allow_answers);
    if (err != EXPORT_OK) {
        unsigned int status =
            (err == EXPORT_NOT_FOUND) ? MHD_HTTP_NOT_FOUND
                                      : MHD_HTTP_INTERNAL_SERVER_ERROR;
        return reply_exam_error(conn, status, export_error_code(err),
                                "保存导出策略失败");
    }
    return respond_export_policy(conn, cfg, exam_id, db);
}

static enum MHD_Result handle_exam_export(struct MHD_Connection *conn,
                                          int exam_id, const char *format,
                                          const cJSON *exam, int privileged,
                                          int allow_export, int allow_answers,
                                          const AppConfig *cfg, sqlite3 *db) {
    (void)cfg;
    if (!export_format_supported(format)) {
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                "EXPORT_UNSUPPORTED_FORMAT",
                                "仅支持 pdf / markdown / latex / docx");
    }
    if (!privileged && !allow_export) {
        return reply_exam_error(conn, MHD_HTTP_FORBIDDEN, "EXPORT_FORBIDDEN",
                                "该试卷不允许导出");
    }

    ExportOptions options = { 1, 1, 1, 0 };
    int requested_answers = 1;
    int requested_analysis = 1;
    int requested_ai = 0;
    if (export_query_flag(conn, "options", 1, &options.include_options) != 0 ||
        export_query_flag(conn, "answers", 1, &requested_answers) != 0 ||
        export_query_flag(conn, "analysis", 1, &requested_analysis) != 0 ||
        export_query_flag(conn, "ai", 0, &requested_ai) != 0) {
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                "EXPORT_INVALID_REQUEST",
                                "options/answers/analysis/ai 只接受 0 或 1");
    }
    if (requested_ai && !export_ai_available()) {
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                "EXPORT_OPTION_UNSUPPORTED",
                                "AI 解答尚未接入，暂不支持 ai=1");
    }

    options.include_answers = requested_answers && (privileged || allow_answers);
    options.include_analysis = requested_analysis && (privileged || allow_answers);
    options.include_ai = requested_ai;

    ExportBuffer buffer = { NULL, 0 };
    ExportError err = export_render(db, exam, format, &options, &buffer);
    if (err != EXPORT_OK) {
        unsigned int status;
        switch (err) {
            case EXPORT_TOO_LARGE: status = 413; break;
            case EXPORT_UNSUPPORTED_FORMAT:
            case EXPORT_OPTION_UNSUPPORTED:
            case EXPORT_INVALID_REQUEST: status = MHD_HTTP_BAD_REQUEST; break;
            default: status = MHD_HTTP_INTERNAL_SERVER_ERROR; break;
        }
        return reply_exam_error(conn, status, export_error_code(err), "导出渲染失败");
    }

    const char *extension = export_format_extension(format);
    const char *content_type = export_format_content_type(format);
    char *disposition = export_disposition(exam, exam_id, extension);
    if (disposition == NULL) {
        export_buffer_free(&buffer);
        return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                "EXPORT_STORE_FAILED", "构造文件响应失败");
    }
    enum MHD_Result ret = reply_export_file(conn, &buffer, content_type, disposition);
    free(disposition);
    return ret;
}

/* /api/v1/exams/{id}/export/{format} 与 /api/v1/exams/{id}/export-policy。 */
static enum MHD_Result handle_exports(struct MHD_Connection *conn, const char *url,
                                      const char *method, const char *body,
                                      size_t body_len, const AppConfig *cfg,
                                      const SessionInfo *s, sqlite3 *db) {
    char path[256];
    size_t path_len = 0;
    while (url[path_len] != '\0' && url[path_len] != '?') path_len++;
    if (path_len >= sizeof path) {
        return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_NOT_FOUND",
                                "exam not found");
    }
    memcpy(path, url, path_len);
    path[path_len] = '\0';

    const char prefix[] = "/api/v1/exams/";
    const char *id_text = path + sizeof prefix - 1;
    const char *rest = id_text;
    while (*rest != '\0' && *rest != '/') {
        if (*rest < '0' || *rest > '9') {
            return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_NOT_FOUND",
                                    "exam not found");
        }
        rest++;
    }
    if (rest == id_text || (*rest != '\0' && *rest != '/')) {
        return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_NOT_FOUND",
                                "exam not found");
    }
    errno = 0;
    char *end = NULL;
    long long parsed = strtoll(id_text, &end, 10);
    if (errno == ERANGE || end != rest || parsed <= 0 || parsed > 2147483647LL) {
        return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_NOT_FOUND",
                                "exam not found");
    }
    int exam_id = (int)parsed;

    int owner = 0;
    char exam_status[16];
    ExamsError meta_err = exams_meta_get(db, exam_id, &owner, exam_status,
                                         sizeof(exam_status));
    if (meta_err == EXAMS_NOT_FOUND || meta_err == EXAMS_INVALID_REQUEST) {
        return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_NOT_FOUND",
                                "exam not found");
    }
    if (meta_err != EXAMS_OK) {
        return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                "EXPORT_STORE_FAILED", "读取试卷失败");
    }

    int visible = (strcmp(s->role, "admin") == 0);
    int privileged = (strcmp(s->role, "admin") == 0) ||
                     (strcmp(s->role, "teacher") == 0 && owner == s->user_id);
    if (!visible) {
        if (strcmp(s->role, "teacher") == 0) {
            visible = (owner == s->user_id);
        } else if (strcmp(s->role, "student") == 0) {
            visible = (strcmp(exam_status, "active") == 0);
        }
    }
    if (!visible) {
        return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_NOT_FOUND",
                                "exam not found");
    }

    int allow_export = 1;
    int allow_answers = 1;
    if (export_policy_get(db, exam_id, &allow_export, &allow_answers) != EXPORT_OK) {
        return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                "EXPORT_STORE_FAILED", "读取导出策略失败");
    }

    enum MHD_Result ret;
    if (strcmp(rest, "/export-policy") == 0) {
        if (strcmp(method, "GET") == 0) {
            ret = respond_export_policy(conn, cfg, exam_id, db);
        } else if (strcmp(method, "PUT") == 0) {
            if (!privileged) {
                ret = reply_exam_error(conn, MHD_HTTP_FORBIDDEN,
                                       "EXPORT_FORBIDDEN",
                                       "仅试卷创建者或管理员可修改导出策略");
            } else {
                ret = handle_export_policy_put(conn, exam_id, body, body_len, cfg, db);
            }
        } else {
            ret = reply_exam_not_allowed(conn, "GET, PUT");
        }
    } else if (strncmp(rest, "/export/", 8) == 0 && rest[8] != '\0' &&
               strchr(rest + 8, '/') == NULL) {
        if (strcmp(method, "GET") != 0) {
            ret = reply_exam_not_allowed(conn, "GET");
        } else {
            cJSON *exam = NULL;
            ExamsError read_err = exams_get(db, exam_id, &exam);
            if (read_err == EXAMS_NOT_FOUND) {
                ret = reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_NOT_FOUND",
                                       "exam not found");
            } else if (read_err != EXAMS_OK) {
                ret = reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                       "EXPORT_STORE_FAILED", "读取试卷失败");
            } else {
                ret = handle_exam_export(conn, exam_id, rest + 8, exam, privileged,
                                         allow_export, allow_answers, cfg, db);
                cJSON_Delete(exam);
            }
        }
    } else {
        ret = reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_NOT_FOUND",
                               "exam not found");
    }

    return ret;
}

static enum MHD_Result handle_exams(struct MHD_Connection *conn, const char *url,
                                    const char *method, const char *body,
                                    size_t body_len, const AppConfig *cfg, sqlite3 *db) {
    const char *auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    SessionInfo s_info;
    if (session_lookup(db, extract_bearer_token(auth), &s_info) != 0) {
        return reply_exam_error(conn, MHD_HTTP_UNAUTHORIZED, "UNAUTHORIZED",
                                "未登录或 token 已过期");
    }
    SessionInfo *s = &s_info;

    /* 集合路径：/api/v1/exams */
    if (strcmp(url, "/api/v1/exams") == 0) {
        if (strcmp(method, "GET") == 0) {
            int count = 0;
            char **ids = NULL;
            ExamsError err = exams_list(db, s->user_id, s->role, &count, &ids);
            if (err != EXAMS_OK) {
                return reply_exam_error(conn, exams_http_status(err), exams_code_of(err),
                                        "试卷列表读取失败");
            }
            cJSON *root = cJSON_CreateObject();
            cJSON *arr = root != NULL ? cJSON_AddArrayToObject(root, "exams") : NULL;
            int ok = (arr != NULL);
            for (int i = 0; ok && i < count; i++) {
                int id = 0;
                if (kv_str_to_int(ids[i], &id) != 0 || id <= 0) { ok = 0; break; }
                cJSON *detail = NULL;
                ExamsError derr = exams_get(db, id, &detail);
                if (derr != EXAMS_OK) {
                    /* 单卷存储异常（如悬空引用）只隔离该卷：不返回半截详情，
                     * 也不让整张列表 500（docs/exams.md §4.1、§11）。 */
                    fprintf(stderr,
                            "[exams] list_skip_broken_exam (exam_id=%d, reason=%s)\n",
                            id, exams_error_name(derr));
                    continue;
                }
                cJSON *item = cJSON_Duplicate(detail, 1);
                cJSON_Delete(detail);
                if (item == NULL) { ok = 0; break; }
                cJSON *qs = cJSON_GetObjectItem(item, "questions");
                int qcount = cJSON_IsArray(qs) ? cJSON_GetArraySize(qs) : 0;
                cJSON_DeleteItemFromObject(item, "questions");
                if (cJSON_AddNumberToObject(item, "question_count", qcount) == NULL) ok = 0;
                cJSON_AddItemToArray(arr, item);
            }
            kv_free_str_array(ids);
            if (!ok) {
                cJSON_Delete(root);
                return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                        "EXAM_STORE_FAILED", "试卷列表读取失败");
            }
            char *json = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
            enum MHD_Result ret = reply_json(conn, MHD_HTTP_OK, json);
            cJSON_free(json);
            return ret;
        }
        if (strcmp(method, "POST") == 0) {
            if (strcmp(s->role, "teacher") != 0 && strcmp(s->role, "admin") != 0) {
                return reply_exam_error(conn, MHD_HTTP_FORBIDDEN, "EXAM_FORBIDDEN",
                                        "仅教师或管理员可创建试卷");
            }
            static const char *allowed[] = { "name", "description" };
            cJSON *root = exams_parse_body(conn, body, body_len, allowed, 2);
            if (root == NULL) return MHD_YES;
            cJSON *name = cJSON_GetObjectItem(root, "name");
            cJSON *desc = cJSON_GetObjectItem(root, "description");
            if (!cJSON_IsString(name) || (desc != NULL && !cJSON_IsString(desc))) {
                cJSON_Delete(root);
                return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXAM_INVALID_REQUEST",
                                        "name/description 字段类型不正确");
            }
            int id = 0;
            ExamsError err = exams_create(db, name->valuestring,
                                          desc ? desc->valuestring : NULL,
                                          s->user_id, &id);
            cJSON_Delete(root);
            if (err != EXAMS_OK)
                return reply_exam_error(conn, exams_http_status(err), exams_code_of(err),
                                        "创建试卷失败");
            return respond_exam_detail(conn, id, cfg, MHD_HTTP_CREATED, db);
        }
        return reply_exam_not_allowed(conn, "GET, POST");
    }

    /* 导出子路径：/api/v1/exams/{id}/export... */
    if (strncmp(url, "/api/v1/exams/", sizeof("/api/v1/exams/") - 1) == 0) {
        const char *after_prefix = url + sizeof("/api/v1/exams/") - 1;
        const char *query = strchr(after_prefix, '?');
        const char *export_hit = strstr(after_prefix, "/export");
        if (export_hit != NULL && (query == NULL || export_hit < query)) {
            return handle_exports(conn, url, method, body, body_len, cfg, s, db);
        }
    }

    /* 项路径：/api/v1/exams/{id} 及题目编排子路径 */
    if (strncmp(url, "/api/v1/exams/", sizeof("/api/v1/exams/") - 1) == 0) {
        const char *id_start = url + sizeof("/api/v1/exams/") - 1;
        const char *q = strstr(id_start, "/questions");
        long long exam_id = 0;
        if (q != NULL && (q[10] == '\0' || q[10] == '/')) {
            /* /{id}/questions 或 /{id}/questions/{qid} */
            char id_buf[32];
            size_t id_len = (size_t)(q - id_start);
            if (id_len == 0 || id_len >= sizeof(id_buf))
                return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXAM_NOT_FOUND",
                                        "exam not found");
            memcpy(id_buf, id_start, id_len);
            id_buf[id_len] = '\0';
            if (parse_leading_id(id_buf, &exam_id) != 0 || exam_id <= 0)
                return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXAM_NOT_FOUND",
                                        "exam not found");
            if (q[10] == '\0') {
                return handle_exam_questions(conn, (int)exam_id, method, body,
                                             body_len, cfg, s, db);
            }
            const char *qid_start = q + 11; /* 跳过 "/questions/" */
            long long qid = 0;
            if (parse_leading_id(qid_start, &qid) != 0 || qid <= 0)
                return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXAM_NOT_FOUND",
                                        "exam not found");
            return handle_exam_question_item(conn, (int)exam_id, (int)qid, method,
                                             cfg, s, db);
        }
        long long exam_id_plain = parse_path_id(conn, url, "/api/v1/exams/",
                                                "{\"error\":\"exam not found\",\"code\":\"EXAM_NOT_FOUND\"}");
        if (exam_id_plain == 0) return MHD_YES;
        return handle_exam_item(conn, (int)exam_id_plain, method, body, body_len, cfg, s, db);
    }

    return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXAM_NOT_FOUND", "exam not found");
}

/* ── Pi 异步解答接口：由 C 验证身份和读取题目，Node 执行模型任务 ── */
static enum MHD_Result chat_error(struct MHD_Connection *conn, unsigned int status,
                                  const char *code, const char *message) {
    cJSON *root = cJSON_CreateObject();
    if (root == NULL || cJSON_AddStringToObject(root, "error", message) == NULL ||
        cJSON_AddStringToObject(root, "code", code) == NULL) {
        cJSON_Delete(root);
        return reply_json(conn, 500, "{\"error\":\"服务器内部错误\",\"code\":\"INTERNAL_ERROR\"}");
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) return reply_json(conn, 500, "{\"error\":\"服务器内部错误\",\"code\":\"INTERNAL_ERROR\"}");
    enum MHD_Result ret = reply_json(conn, status, json);
    cJSON_free(json);
    return ret;
}

static int chat_uuid_valid(const char *value) {
    if (value == NULL || strlen(value) != 36) return 0;
    for (size_t i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (value[i] != '-') return 0;
        } else if (!((value[i] >= '0' && value[i] <= '9') ||
                     (value[i] >= 'a' && value[i] <= 'f'))) return 0;
    }
    return value[14] == '4' && strchr("89ab", value[19]) != NULL;
}

static enum MHD_Result chat_method_error(struct MHD_Connection *conn, const char *allowed) {
    const char *json = "{\"error\":\"请求方法不支持\",\"code\":\"METHOD_NOT_ALLOWED\"}";
    struct MHD_Response *response = MHD_create_response_from_buffer(strlen(json), (void *)json, MHD_RESPMEM_PERSISTENT);
    if (response == NULL) return MHD_NO;
    MHD_add_response_header(response, "Content-Type", "application/json; charset=utf-8");
    MHD_add_response_header(response, "Allow", allowed);
    MHD_add_response_header(response, "Cache-Control", "no-store");
    enum MHD_Result ret = MHD_queue_response(conn, 405, response);
    MHD_destroy_response(response);
    return ret;
}

static enum MHD_Result handle_ai_access(struct MHD_Connection *conn, const char *method, const AppConfig *cfg, sqlite3 *db) {
    (void)cfg;
    const char *authorization = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    SessionInfo s_info;
    if (session_lookup(db, extract_bearer_token(authorization), &s_info) != 0)
        return chat_error(conn, 401, "UNAUTHORIZED", "未登录或 token 已过期");
    SessionInfo *session = &s_info;
    if (strcmp(method, "GET") != 0) return chat_method_error(conn, "GET");
    AiAccess access;
    time_t now = time(NULL);
    if (now < 0 || ai_access_get(db, session->user_id, (sqlite3_int64)now, &access) != 0)
        return chat_error(conn, 503, "AI_ACCESS_UNAVAILABLE", "AI 授权暂时无法核验，请稍后重试");
    cJSON *root = cJSON_CreateObject();
    cJSON *value = root != NULL ? cJSON_AddObjectToObject(root, "ai_access") : NULL;
    int valid = value != NULL && cJSON_AddBoolToObject(value, "allowed", access.status == AI_ACCESS_ACTIVE) != NULL &&
        cJSON_AddStringToObject(value, "status", ai_access_status_name(access.status)) != NULL;
    if (valid && access.has_expiry) {
        char timestamp[32]; struct tm utc;
        time_t expiry = (time_t)access.expires_at;
        valid = (sqlite3_int64)expiry == access.expires_at && gmtime_r(&expiry, &utc) != NULL &&
            strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc) > 0;
        if (valid) valid = cJSON_AddStringToObject(value, "expires_at", timestamp) != NULL;
    } else if (valid) valid = cJSON_AddNullToObject(value, "expires_at") != NULL;
    char *json = valid ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    if (json == NULL) return chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
    enum MHD_Result result = reply_json(conn, 200, json);
    cJSON_free(json); return result;
}

static int chat_contains_null_escape(const char *body, size_t length) {
    for (size_t i = 0; i + 1 < length; i++) {
        if (body[i] != '\\') continue;
        if (i + 5 < length && memcmp(body + i + 1, "u0000", 5) == 0) return 1;
        i++; /* 跳过完整转义；\\\\u0000 是普通文字，不是 NUL。 */
    }
    return 0;
}

static int chat_text_valid(cJSON *value) {
    if (!cJSON_IsString(value)) return 0;
    size_t characters = 0;
    int nonspace = 0;
    for (const unsigned char *p = (const unsigned char *)value->valuestring; *p; p++) {
        if ((*p & 0xc0) != 0x80) characters++;
        if (!isspace(*p)) nonspace = 1;
    }
    return nonspace && characters <= 4000;
}

static int chat_fields_valid(cJSON *root) {
    if (!cJSON_IsObject(root)) return 0;
    for (cJSON *field = root->child; field != NULL; field = field->next) {
        if (strcmp(field->string, "question_id") != 0 && strcmp(field->string, "message") != 0 &&
            strcmp(field->string, "conversation_id") != 0 && strcmp(field->string, "mode") != 0 &&
            strcmp(field->string, "student_answer") != 0) return 0;
        for (cJSON *previous = root->child; previous != field; previous = previous->next) {
            if (strcmp(previous->string, field->string) == 0) return 0;
        }
    }
    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "question_id");
    cJSON *message = cJSON_GetObjectItemCaseSensitive(root, "message");
    cJSON *conversation = cJSON_GetObjectItemCaseSensitive(root, "conversation_id");
    cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "mode");
    cJSON *answer = cJSON_GetObjectItemCaseSensitive(root, "student_answer");
    if (!cJSON_IsNumber(id) || id->valueint <= 0 || (double)id->valueint != id->valuedouble ||
        !chat_text_valid(message)) return 0;
    if (mode != NULL && (!cJSON_IsString(mode) ||
        (strcmp(mode->valuestring, "solve") != 0 && strcmp(mode->valuestring, "hint") != 0 &&
         strcmp(mode->valuestring, "review") != 0))) return 0;
    if (answer != NULL && !chat_text_valid(answer)) return 0;
    if (mode != NULL && ((strcmp(mode->valuestring, "review") == 0) != (answer != NULL))) return 0;
    return conversation == NULL || (cJSON_IsString(conversation) && chat_uuid_valid(conversation->valuestring));
}

enum MHD_Result route_chat_prepare(struct MHD_Connection *conn, const char *url,
                                    const char *method, const char *body,
                                    size_t body_len, const AppConfig *cfg, sqlite3 *db, ChatProxyRequest *out) {
    memset(out, 0, sizeof(*out));
    const char *authorization = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    SessionInfo s_info;
    if (session_lookup(db, extract_bearer_token(authorization), &s_info) != 0)
        return chat_error(conn, 401, "UNAUTHORIZED", "未登录或 token 已过期");
    SessionInfo *session = &s_info;
    const int submit = strcmp(url, "/api/v1/chat") == 0;
    if ((submit && strcmp(method, "POST") != 0) ||
        (!submit && strcmp(method, "GET") != 0 && strcmp(method, "DELETE") != 0)) {
        return chat_method_error(conn, submit ? "POST" : "GET, DELETE");
    }
    char path[96] = "/internal/v1/jobs";
    char *payload = NULL;
    TeacherExecution execution={0};
    const int teacher_mode=cfg->ai_routing_mode && !strcmp(cfg->ai_routing_mode,"teacher");
    if (submit) {
        if (!teacher_mode) {
        AiAccess entitlement;
        time_t now = time(NULL);
        if (now < 0 || ai_access_get(db, session->user_id, (sqlite3_int64)now, &entitlement) != 0)
            return chat_error(conn, 503, "AI_ACCESS_UNAVAILABLE", "AI 授权暂时无法核验，请稍后重试");
        if (entitlement.status != AI_ACCESS_ACTIVE)
            return chat_error(conn, 403, ai_access_error_code(entitlement.status), "当前账号未获有效 AI 授权，请联系平台负责人");
        }
        const char *media_type = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Content-Type");
        if (media_type == NULL || strncasecmp(media_type, "application/json", 16) != 0 ||
            (media_type[16] != '\0' && media_type[16] != ';')) {
            return chat_error(conn, 415, "UNSUPPORTED_MEDIA_TYPE", "请使用 application/json");
        }
        const char *parse_end = NULL;
        cJSON *input = body != NULL ? cJSON_ParseWithLengthOpts(body, body_len + 1, &parse_end, 1) : NULL;
        if (!chat_fields_valid(input) || parse_end != body + body_len ||
            chat_contains_null_escape(body, body_len)) {
            cJSON_Delete(input);
            return chat_error(conn, 400, "INVALID_REQUEST", "请求字段或格式不正确");
        }
        int question_id = cJSON_GetObjectItemCaseSensitive(input, "question_id")->valueint;
        char key[32]; snprintf(key, sizeof(key), "%d", question_id);
        if (db == NULL || access(cfg->db_path, R_OK) != 0) {
            cJSON_Delete(input); return chat_error(conn, 500, "INTERNAL_ERROR", "题目读取失败");
        }
        cJSON *source = kv_to_question(key, db);
        cJSON *status = source != NULL ? cJSON_GetObjectItemCaseSensitive(source, "status") : NULL;
        if (source == NULL || (cJSON_IsString(status) && strcmp(status->valuestring, "active") != 0)) {
            cJSON_Delete(source); cJSON_Delete(input);
            return chat_error(conn, 404, "QUESTION_NOT_FOUND", "题目不存在或不可用");
        }
        cJSON *request = cJSON_CreateObject();
        cJSON *question = request != NULL ? cJSON_AddObjectToObject(request, "question") : NULL;
        const char *fields[] = { "id", "content", "options", "knowledge_points", "type" };
        int valid = question != NULL && cJSON_AddNumberToObject(request, "user_id", session->user_id) != NULL;
        for (size_t i = 0; valid && i < sizeof(fields) / sizeof(fields[0]); i++) {
            cJSON *value = cJSON_GetObjectItemCaseSensitive(source, fields[i]);
            cJSON *copy = value != NULL ? cJSON_Duplicate(value, 1) : NULL;
            if (copy == NULL || !cJSON_AddItemToObject(question, fields[i], copy)) {
                cJSON_Delete(copy); valid = 0;
            }
        }
        cJSON *message = cJSON_GetObjectItemCaseSensitive(input, "message");
        if (valid && cJSON_AddStringToObject(request, "message", message->valuestring) == NULL) valid = 0;
        cJSON *conversation = cJSON_GetObjectItemCaseSensitive(input, "conversation_id");
        if (valid && conversation != NULL && cJSON_AddStringToObject(request, "conversation_id", conversation->valuestring) == NULL) valid = 0;
        const char *teaching_fields[] = { "mode", "student_answer" };
        for (size_t i = 0; valid && i < sizeof(teaching_fields) / sizeof(teaching_fields[0]); i++) {
            cJSON *value = cJSON_GetObjectItemCaseSensitive(input, teaching_fields[i]);
            if (value != NULL && cJSON_AddStringToObject(request, teaching_fields[i], value->valuestring) == NULL) valid = 0;
        }
        if (valid && teacher_mode) {
            cJSON *access=NULL;
            const char *code=teacher_api_resolve(cfg,db,session->user_id,session->role,question_id,1,&execution,&access);
            if (code) {
                cJSON_Delete(request); cJSON_Delete(source); cJSON_Delete(input);
                teacher_api_clear(&execution);
                if (!strcmp(code,"AI_QUOTA_EXCEEDED") && access) {
                    cJSON_AddStringToObject(access,"error","本周期AI使用次数已用完"); cJSON_AddStringToObject(access,"code",code);
                    char *error=cJSON_PrintUnformatted(access); cJSON_Delete(access);
                    if (!error) return chat_error(conn,500,"INTERNAL_ERROR","服务器内部错误");
                    struct MHD_Response *response=MHD_create_response_from_buffer(strlen(error),error,MHD_RESPMEM_MUST_COPY);
                    cJSON_free(error); if (!response) return MHD_NO;
                    char retry[32]; time_t current=time(NULL);
                    snprintf(retry,sizeof(retry),"%lld",(long long)(86400-((current+28800)%86400)));
                    MHD_add_response_header(response,"Content-Type","application/json; charset=utf-8");
                    MHD_add_response_header(response,"Cache-Control","no-store"); MHD_add_response_header(response,"Retry-After",retry);
                    enum MHD_Result ret=MHD_queue_response(conn,429,response); MHD_destroy_response(response); return ret;
                }
                cJSON_Delete(access);
                return chat_error(conn,(unsigned int)teacher_api_error_status(code),code,"教师API不可用或无调用资格");
            }
            cJSON_Delete(access);
            cJSON *private_config=cJSON_AddObjectToObject(request,"execution");
            valid=private_config && cJSON_AddStringToObject(private_config,"api_key",execution.api_key) &&
                cJSON_AddStringToObject(private_config,"model",execution.model) &&
                cJSON_AddNumberToObject(private_config,"teacher_id",execution.teacher_id) &&
                cJSON_AddNumberToObject(private_config,"version",execution.version);
        }
        if (valid) payload = cJSON_PrintUnformatted(request);
        teacher_api_clear_request(request);
        cJSON_Delete(request); cJSON_Delete(source); cJSON_Delete(input);
        if (payload == NULL) {
            if (teacher_api_refund(db,execution.charge_id)) fprintf(stderr,"[teacher-api] refund failed\n");
            teacher_api_clear(&execution); return chat_error(conn,500,"INTERNAL_ERROR","题目读取失败");
        }
    } else {
        const char *job_id = url + sizeof("/api/v1/chat/") - 1;
        if (!chat_uuid_valid(job_id)) return chat_error(conn, 404, "JOB_NOT_FOUND", "任务不存在或已过期");
        snprintf(path, sizeof(path), "/internal/v1/jobs/%s", job_id);
    }
    out->ready = 1;
    out->payload = payload;
    out->user_id = session->user_id;
    out->charge_id = execution.charge_id;
    snprintf(out->method, sizeof(out->method), "%s", method);
    snprintf(out->path, sizeof(out->path), "%s", path);
    teacher_api_clear(&execution);
    return MHD_YES;
}

int route_chat_rejected(int status, const char *response) {
    if (!response) return 0;
    cJSON *answer = cJSON_Parse(response);
    cJSON *code = cJSON_GetObjectItemCaseSensitive(answer, "code");
    int rejected = status == 400 || status == 404 || status == 409 ||
        status == 413 || status == 415 || (status == 503 &&
        cJSON_IsString(code) && !strcmp(code->valuestring, "AI_BUSY"));
    cJSON_Delete(answer);
    return rejected;
}

/* Synchronous entry point retained for direct dispatch callers. The HTTP
 * daemon routes chat through the asynchronous executor. */
static enum MHD_Result handle_chat(struct MHD_Connection *conn, const char *url,
    const char *method, const char *body, size_t body_len,
    const AppConfig *cfg, sqlite3 *db) {
    ChatProxyRequest request;
    enum MHD_Result result = route_chat_prepare(conn, url, method, body, body_len,
                                                cfg, db, &request);
    if (!request.ready) return result;
    char *response = NULL;
    int status = ai_service_request(cfg, request.method, request.path,
                                    request.user_id, request.payload, &response);
    if (request.payload) OPENSSL_cleanse(request.payload, strlen(request.payload));
    cJSON_free(request.payload);
    if (request.charge_id && route_chat_rejected(status, response) &&
        teacher_api_refund(db, request.charge_id))
        fprintf(stderr, "[teacher-api] refund failed\n");
    if (!response) return chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
    result = reply_json(conn, (unsigned int)status, response);
    free(response);
    return result;
}

/* ── 静态文件服务 ── */

static const char *content_type_for(const char *path) {
    const char *ext = strrchr(path, '.');
    if (ext == NULL) return "application/octet-stream";
    if (strcmp(ext, ".html") == 0) return "text/html; charset=utf-8";
    if (strcmp(ext, ".css") == 0)  return "text/css; charset=utf-8";
    if (strcmp(ext, ".js") == 0)   return "application/javascript; charset=utf-8";
    if (strcmp(ext, ".json") == 0) return "application/json; charset=utf-8";
    if (strcmp(ext, ".png") == 0)  return "image/png";
    if (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0) return "image/jpeg";
    if (strcmp(ext, ".svg") == 0)  return "image/svg+xml";
    return "application/octet-stream";
}

static enum MHD_Result serve_static(struct MHD_Connection *conn, const char *url,
                                    const AppConfig *cfg) {
    if (strstr(url, "..") != NULL) {
        return reply_json(conn, MHD_HTTP_FORBIDDEN, "{\"error\":\"forbidden\"}");
    }

    char rel[512];
    const char *p = (*url == '/') ? url + 1 : url;
    if (p[0] == '\0') p = "index.html";
    snprintf(rel, sizeof(rel), "%s", p);
    /* 去掉可能存在的 query 参数 */
    char *q = strchr(rel, '?');
    if (q != NULL) *q = '\0';

    char path[2048];
    snprintf(path, sizeof(path), "%s/%s", cfg->web_root, rel);

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return reply_json(conn, MHD_HTTP_NOT_FOUND, "{\"error\":\"not found\"}");
    }
    long sz;
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0) {
        fclose(f);
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                          "{\"error\":\"read failed\"}");
    }
    rewind(f);
    char *data = malloc((size_t)sz + 1);
    if (data == NULL) {
        fclose(f);
        return reply_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                          "{\"error\":\"oom\"}");
    }
    size_t rd = fread(data, 1, (size_t)sz, f);
    fclose(f);
    data[rd] = '\0';

    struct MHD_Response *resp = MHD_create_response_from_buffer(rd, data,
                                         MHD_RESPMEM_MUST_COPY);
    MHD_add_response_header(resp, "Content-Type", content_type_for(path));
    enum MHD_Result ret = MHD_queue_response(conn, MHD_HTTP_OK, resp);
    MHD_destroy_response(resp);
    free(data);
    return ret;
}

/* ── 路由分发入口 ── */

enum MHD_Result route_dispatch(struct MHD_Connection *conn, const char *url,
                               const char *method, const char *body,
                               size_t body_len, const AppConfig *cfg,
                               sqlite3 *db /* 每请求独占连接，替换原 cfg.db（契约 §3.5） */) {
    if (!strcmp(url,"/api/v1/teacher/ai-api") ||
        (!strcmp(url,"/api/v1/ai/access") && cfg->ai_routing_mode && !strcmp(cfg->ai_routing_mode,"teacher")))
        return teacher_api_route(conn,url,method,body,body_len,cfg,db);
    /* GET /api/v1/health */
    if (strcmp(method, "GET") == 0 &&
        strncmp(url, "/api/v1/health", 14) == 0 &&
        (url[14] == '\0' || url[14] == '?')) {
        return handle_health(conn, cfg, db);
    }

    /* POST /api/v1/auth/login */
    if (strcmp(method, "POST") == 0 &&
        strcmp(url, "/api/v1/auth/login") == 0) {
        return handle_login(conn, body, body_len, cfg, db);
    }

    /* POST /api/v1/auth/register */
    if (strcmp(method, "POST") == 0 &&
        strcmp(url, "/api/v1/auth/register") == 0) {
        return handle_register(conn, body, body_len, cfg, db);
    }

    /* POST /api/v1/admin/users：管理员创建账号（teacher/admin/student） */
    if (strcmp(method, "POST") == 0 &&
        strcmp(url, "/api/v1/admin/users") == 0) {
        return handle_admin_create_user(conn, body, body_len, cfg, db);
    }

    /* POST /api/v1/auth/logout */
    if (strcmp(method, "POST") == 0 &&
        strcmp(url, "/api/v1/auth/logout") == 0) {
        return handle_logout(conn, db);
    }

    /* GET /api/v1/auth/me */
    if (strcmp(method, "GET") == 0 &&
        strcmp(url, "/api/v1/auth/me") == 0) {
        return handle_me(conn, db);
    }

    /* GET /api/v1/ai/access：统一 AI 授权查询（来自 PR #14） */
    if (strcmp(url, "/api/v1/ai/access") == 0) return handle_ai_access(conn, method, cfg, db);

    /* 题目接口：GET 列表/详情只读（非 active 详情按提交人/教师收口）；POST 新增开放给所有登录角色（学生进待审核）；PUT/DELETE 仅 teacher/admin；审核仅 teacher。 */
    if (strcmp(url, "/api/v1/questions") == 0 ||
        strncmp(url, "/api/v1/questions/", sizeof("/api/v1/questions/") - 1) == 0) {
        return handle_questions(conn, url, method, body, body_len, cfg, db);
    }

    if (strcmp(url, "/api/v1/chat") == 0 ||
        strncmp(url, "/api/v1/chat/", sizeof("/api/v1/chat/") - 1) == 0) {
        return handle_chat(conn, url, method, body, body_len, cfg, db);
    }

    /* 试卷接口：读、创建、元数据写、状态切换（F03） */
    if (strcmp(url, "/api/v1/exams") == 0 ||
        strncmp(url, "/api/v1/exams/", sizeof("/api/v1/exams/") - 1) == 0) {
        return handle_exams(conn, url, method, body, body_len, cfg, db);
    }

    /* 其他 /api/ 路径 → 404 */
    if (strncmp(url, "/api/", 5) == 0) {
        return reply_json(conn, MHD_HTTP_NOT_FOUND,
                          "{\"error\":\"api not found\"}");
    }

    return serve_static(conn, url, cfg);
}
