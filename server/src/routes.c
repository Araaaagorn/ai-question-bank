#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <limits.h>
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
#include "ai_platform.h"
#include "ai_queue.h"
#include "ai_ops.h"
#include <openssl/crypto.h>
#include "auth.h"
#include "cJSON.h"
#include "config.h"
#include "db.h"
#include "db_pool.h"
#include "http_server.h"
#include "kv_store.h"
#include "questions.h"
#include "submissions.h"
#include "conversations.h"
#include "exams.h"
#include "export.h"
#include "export_job.h"
#include "routes.h"

#include "audit.h"
#include "account_routes.h"

/* ── JSON 工具 ── */

/* 每次同步分发都建立、销毁独立上下文，绝不跨入下一次 MHD 回调。
 * 在统一 JSON 响应处采集真实 HTTP 状态，不以 MHD_YES 判断业务成功。
 * 题卷不读取请求体；AI 只提取服务端回执的公开字段。 */
typedef struct {
    sqlite3 *db;
    const char *module, *action, *method;
    int actor;
    char target[32];
} RouteAudit;

static _Thread_local RouteAudit *current_audit;

static void record_response(int status, const char *json) {
    RouteAudit *event = current_audit;
    if (!event) return;
    current_audit = NULL;
    int rc = event->action
        ? audit_record(event->db, event->actor, event->module, event->action,
                       event->target[0] ? event->target : NULL, status)
        : audit_chat(event->db, event->actor, event->method, status, json);
    if (rc) fprintf(stderr, "[audit] %s 事件记录失败\n", event->module);
}

/* ── 响应工具 ── */

static enum MHD_Result reply_json(struct MHD_Connection *conn, unsigned int code,
                                  const char *json) {
    record_response((int)code, json);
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

static int contains_null_escape(const char *body, size_t length);

/* 判断字符串是否以给定后缀结尾。dispatch_audited 依赖此工具函数。 */
static int str_ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t xlen = strlen(suffix);
    return slen >= xlen && strcmp(s + slen - xlen, suffix) == 0;
}

/* 新旧题目协议共用业务事务，只在 HTTP 边界处理鉴权、JSON 及兼容错误格式。 */
static enum MHD_Result handle_questions(struct MHD_Connection *conn,
                                        const char *url, const char *method,
                                        const char *body, size_t body_len,
                                        const AppConfig *cfg, sqlite3 *db) {
    const char *auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    SessionInfo user;
    if (session_lookup(db, extract_bearer_token(auth), &user) != 0)
        return reply_error(conn, 401, "未登录或 token 已过期");
    if (current_audit) current_audit->actor = user.user_id;
    if (access(cfg->db_path, R_OK) != 0) return reply_error(conn, 500, "query questions failed");
    int legacy = !strncmp(url, "/api/v1/questions", sizeof("/api/v1/questions") - 1);
    cJSON *input = NULL, *out = cJSON_CreateObject();
    if (!out) return MHD_NO;
    const char *code = "INVALID_REQUEST", *error = "请求格式不正确";
    int status = 400;
    if (!strcmp(method, "POST") || !strcmp(method, "PUT")) {
        const char *end = NULL;
        input = body ? cJSON_ParseWithLengthOpts(body, body_len + 1, &end, 1) : NULL;
        if (!cJSON_IsObject(input) || end != body + body_len || contains_null_escape(body, body_len))
            goto done;
    }
    status = submissions_handle(db, conn, &user, url, method, input, out, &code, &error);
    if (status>=400 && cJSON_GetObjectItemCaseSensitive(out,"safety")) {
        cJSON_AddStringToObject(out,"code",code); cJSON_AddStringToObject(out,"error",error);
        record_response(status,NULL);
        cJSON_Delete(input); return ai_reply(conn,status,out);
    }
    /* 审计兼容：新题创建返回的题目 id 不在 URL 中，从响应体补齐 target_id。 */
    if (current_audit && !current_audit->target[0] && out) {
        const cJSON *question = cJSON_GetObjectItem(out, "question");
        const cJSON *id = question ? cJSON_GetObjectItem(question, "id") : NULL;
        if (id && cJSON_IsNumber(id))
            snprintf(current_audit->target, sizeof(current_audit->target), "%d", id->valueint);
    }
done:
    cJSON_Delete(input);
    if (status == 405) {
        cJSON_Delete(out);
        struct MHD_Response *resp = MHD_create_response_from_buffer(
            sizeof("{\"error\":\"method not allowed\"}") - 1,
            (void *)"{\"error\":\"method not allowed\"}", MHD_RESPMEM_PERSISTENT);
        if (!resp) return MHD_NO;
        MHD_add_response_header(resp, "Content-Type", "application/json; charset=utf-8");
        MHD_add_response_header(resp, "Allow", "GET, POST, PUT, DELETE");
        enum MHD_Result ret = MHD_queue_response(conn, 405, resp);
        MHD_destroy_response(resp);
        return ret;
    }
    if (status >= 400) {
        cJSON_Delete(out);
        if (status == 500) {
            code = "SUBMISSION_STORE_FAILED";
            error = "题目或投稿存储失败";
        }
        if (legacy) return reply_error(conn, status, error);
        out = cJSON_CreateObject();
        if (!out || !cJSON_AddStringToObject(out, "error", error) ||
            !cJSON_AddStringToObject(out, "code", code)) {
            cJSON_Delete(out);
            return MHD_NO;
        }
    }
    char *json = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (!json) return MHD_NO;
    enum MHD_Result ret = reply_json(conn, status, json);
    cJSON_free(json);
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

    /* allow_answers=false 的非归属方：答案/解析被静默忽略（契约 §3.3）；
     * v1.1 起 AI 解答同策略（契约 §8.2）。 */
    options.include_answers = requested_answers && (privileged || allow_answers);
    options.include_analysis = requested_analysis && (privileged || allow_answers);
    options.include_ai = requested_ai && (privileged || allow_answers);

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

/* ── E2 批量异步导出作业（/api/v1/exports，docs/export.md §9）── */

static enum MHD_Result respond_export_job(struct MHD_Connection *conn, unsigned int status,
                                          cJSON *job /* 所有权移交 */) {
    cJSON *root = cJSON_CreateObject();
    if (root == NULL || cJSON_AddItemToObject(root, "export_job", job) == 0) {
        cJSON_Delete(root);
        cJSON_Delete(job);
        return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                "EXPORT_STORE_FAILED", "构造导出作业响应失败");
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                "EXPORT_STORE_FAILED", "构造导出作业响应失败");
    }
    enum MHD_Result ret = reply_json(conn, status, json);
    cJSON_free(json);
    return ret;
}

static enum MHD_Result reply_export_job_error(struct MHD_Connection *conn,
                                              ExportJobError err) {
    switch (err) {
        case EXPORT_JOB_NOT_FOUND:
            return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_JOB_NOT_FOUND",
                                    "导出作业不存在或已过期");
        case EXPORT_JOB_EXAM_NOT_FOUND:
            return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_NOT_FOUND",
                                    "exam not found");
        case EXPORT_JOB_FORBIDDEN:
            return reply_exam_error(conn, MHD_HTTP_FORBIDDEN, "EXPORT_FORBIDDEN",
                                    "该试卷不允许导出");
        case EXPORT_JOB_ITEM_NOT_READY:
            return reply_exam_error(conn, MHD_HTTP_CONFLICT, "EXPORT_ITEM_NOT_READY",
                                    "该卷尚未导出成功");
        case EXPORT_JOB_INVALID_REQUEST:
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXPORT_INVALID_REQUEST",
                                    "导出作业请求参数非法");
        default:
            return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                    "EXPORT_STORE_FAILED", "导出作业存储失败");
    }
}

static enum MHD_Result handle_export_job_create(struct MHD_Connection *conn,
                                                const char *body, size_t body_len,
                                                const AppConfig *cfg,
                                                const SessionInfo *s, sqlite3 *db) {
    (void)body_len; /* body 由框架保证 NUL 结尾，按字符串解析。 */
    if (body == NULL || body[0] == '\0') {
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXPORT_INVALID_REQUEST",
                                "请求体为空");
    }
    cJSON *root = cJSON_ParseWithOpts(body, NULL, 1);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXPORT_INVALID_REQUEST",
                                "JSON 解析失败");
    }

    /* 字段白名单：exam_ids / format / options / answers / analysis / ai（契约 §9.2）。 */
    static const char *allowed[] = { "exam_ids", "format", "options", "answers",
                                     "analysis", "ai" };
    for (cJSON *item = root->child; item != NULL; item = item->next) {
        int known = 0;
        for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++) {
            if (item->string != NULL && strcmp(item->string, allowed[i]) == 0) {
                known = 1;
                break;
            }
        }
        if (!known) {
            cJSON_Delete(root);
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXPORT_INVALID_REQUEST",
                                    "请求体仅允许 exam_ids/format/options/answers/analysis/ai");
        }
    }

    const cJSON *ids = cJSON_GetObjectItem(root, "exam_ids");
    const cJSON *format = cJSON_GetObjectItem(root, "format");
    if (!cJSON_IsArray(ids) || !cJSON_IsString(format)) {
        cJSON_Delete(root);
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXPORT_INVALID_REQUEST",
                                "exam_ids 必须为数组，format 必须为字符串");
    }

    /* 去重 + 升序排序，去重后 1..20 卷（契约 §9.2）。 */
    int raw_count = cJSON_GetArraySize(ids);
    int exam_ids[EXPORT_JOB_MAX_ITEMS];
    int count = 0;
    for (int i = 0; i < raw_count; i++) {
        const cJSON *id = cJSON_GetArrayItem(ids, i);
        if (!cJSON_IsNumber(id) || id->valueint <= 0 ||
            (double)id->valueint != id->valuedouble) {
            cJSON_Delete(root);
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXPORT_INVALID_REQUEST",
                                    "exam_ids 必须为正整数");
        }
        int value = id->valueint;
        int dup = 0;
        for (int j = 0; j < count; j++) {
            if (exam_ids[j] == value) {
                dup = 1;
                break;
            }
        }
        if (dup) continue;
        if (count >= EXPORT_JOB_MAX_ITEMS) {
            cJSON_Delete(root);
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXPORT_INVALID_REQUEST",
                                    "exam_ids 去重后最多 20 个");
        }
        exam_ids[count++] = value;
    }
    if (count < 1) {
        cJSON_Delete(root);
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXPORT_INVALID_REQUEST",
                                "exam_ids 不能为空");
    }
    for (int i = 1; i < count; i++) {
        int key = exam_ids[i];
        int j = i - 1;
        while (j >= 0 && exam_ids[j] > key) {
            exam_ids[j + 1] = exam_ids[j];
            j--;
        }
        exam_ids[j + 1] = key;
    }

    const char *format_text = (format->valuestring != NULL) ? format->valuestring : "";
    if (!export_format_supported(format_text)) {
        cJSON_Delete(root);
        return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXPORT_UNSUPPORTED_FORMAT",
                                "仅支持 pdf / markdown / latex / docx");
    }

    /* 选项字段：可选布尔，缺省值与 §3.1 查询参数一致（1/1/1/0）。 */
    static const char *bool_fields[] = { "options", "answers", "analysis", "ai" };
    static const int bool_defaults[] = { 1, 1, 1, 0 };
    int values[4];
    for (int i = 0; i < 4; i++) {
        const cJSON *flag = cJSON_GetObjectItem(root, bool_fields[i]);
        if (flag == NULL) {
            values[i] = bool_defaults[i];
            continue;
        }
        if (!cJSON_IsBool(flag)) {
            cJSON_Delete(root);
            return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST, "EXPORT_INVALID_REQUEST",
                                    "options/answers/analysis/ai 必须为布尔值");
        }
        values[i] = cJSON_IsTrue(flag) ? 1 : 0;
    }

    ExportOptions options = { values[0], values[1], values[2], values[3] };
    char base_dir[512];
    export_job_base_dir(cfg->db_path, base_dir, sizeof base_dir);

    cJSON *job = NULL;
    ExportJobError err = export_job_create(db, s->user_id, s->role, exam_ids, count,
                                           format_text, &options, base_dir, &job);
    cJSON_Delete(root);
    if (err != EXPORT_JOB_OK) return reply_export_job_error(conn, err);
    return respond_export_job(conn, MHD_HTTP_CREATED, job);
}

static enum MHD_Result handle_export_jobs(struct MHD_Connection *conn, const char *url,
                                          const char *method, const char *body,
                                          size_t body_len, const AppConfig *cfg,
                                          sqlite3 *db) {
    (void)body_len; /* body 按字符串解析，长度不参与校验。 */
    const char *auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    SessionInfo s_info;
    if (session_lookup(db, extract_bearer_token(auth), &s_info) != 0) {
        return reply_exam_error(conn, MHD_HTTP_UNAUTHORIZED, "UNAUTHORIZED",
                                "未登录或 token 已过期");
    }
    SessionInfo *s = &s_info;
    if (current_audit) current_audit->actor = s_info.user_id;

    char path[256];
    size_t path_len = 0;
    while (url[path_len] != '\0' && url[path_len] != '?') path_len++;
    if (path_len >= sizeof path) {
        return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_JOB_NOT_FOUND",
                                "导出作业不存在或已过期");
    }
    memcpy(path, url, path_len);
    path[path_len] = '\0';

    char base_dir[512];
    export_job_base_dir(cfg->db_path, base_dir, sizeof base_dir);

    /* 集合路径：POST /api/v1/exports 创建批量导出作业。 */
    if (strcmp(path, "/api/v1/exports") == 0) {
        if (strcmp(method, "POST") != 0) {
            return reply_exam_not_allowed(conn, "POST");
        }
        return handle_export_job_create(conn, body, body_len, cfg, s, db);
    }

    const char prefix[] = "/api/v1/exports/";
    if (strncmp(path, prefix, sizeof prefix - 1) != 0) {
        return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_JOB_NOT_FOUND",
                                "导出作业不存在或已过期");
    }
    const char *rest = path + sizeof prefix - 1;
    size_t id_len = 0;
    while (rest[id_len] != '\0' && rest[id_len] != '/') id_len++;
    /* job_id 固定 32 位十六进制（不泄露存在性，兼防路径注入）。 */
    if (id_len != EXPORT_JOB_ID_LEN) {
        return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_JOB_NOT_FOUND",
                                "导出作业不存在或已过期");
    }
    char job_id[EXPORT_JOB_ID_LEN + 1];
    memcpy(job_id, rest, EXPORT_JOB_ID_LEN);
    job_id[EXPORT_JOB_ID_LEN] = '\0';
    if (!export_job_id_valid(job_id)) {
        return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_JOB_NOT_FOUND",
                                "导出作业不存在或已过期");
    }
    rest += EXPORT_JOB_ID_LEN;

    /* 进度查询：GET /api/v1/exports/{job_id}（轮询即推进）。 */
    if (*rest == '\0') {
        if (strcmp(method, "GET") != 0) {
            return reply_exam_not_allowed(conn, "GET");
        }
        cJSON *job = NULL;
        ExportJobError err =
            export_job_get(db, s->user_id, s->role, job_id, base_dir, &job);
        if (err != EXPORT_JOB_OK) return reply_export_job_error(conn, err);
        return respond_export_job(conn, MHD_HTTP_OK, job);
    }

    /* 失败卷重试：POST /api/v1/exports/{job_id}/retry。 */
    if (strcmp(rest, "/retry") == 0) {
        if (strcmp(method, "POST") != 0) {
            return reply_exam_not_allowed(conn, "POST");
        }
        int select_ids[EXPORT_JOB_MAX_ITEMS];
        int select_count = 0;
        if (body != NULL && body[0] != '\0') {
            cJSON *root = cJSON_ParseWithOpts(body, NULL, 1);
            if (root == NULL || !cJSON_IsObject(root)) {
                cJSON_Delete(root);
                return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                        "EXPORT_INVALID_REQUEST", "JSON 解析失败");
            }
            static const char *retry_allowed[] = { "exam_ids" };
            for (cJSON *item = root->child; item != NULL; item = item->next) {
                if (item->string == NULL ||
                    strcmp(item->string, retry_allowed[0]) != 0) {
                    cJSON_Delete(root);
                    return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                            "EXPORT_INVALID_REQUEST",
                                            "请求体仅允许 exam_ids");
                }
            }
            const cJSON *ids = cJSON_GetObjectItem(root, "exam_ids");
            if (!cJSON_IsArray(ids)) {
                cJSON_Delete(root);
                return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                        "EXPORT_INVALID_REQUEST", "exam_ids 必须为数组");
            }
            int n = cJSON_GetArraySize(ids);
            for (int i = 0; i < n; i++) {
                const cJSON *id = cJSON_GetArrayItem(ids, i);
                if (!cJSON_IsNumber(id) || id->valueint <= 0 ||
                    (double)id->valueint != id->valuedouble ||
                    select_count >= EXPORT_JOB_MAX_ITEMS) {
                    cJSON_Delete(root);
                    return reply_exam_error(conn, MHD_HTTP_BAD_REQUEST,
                                            "EXPORT_INVALID_REQUEST",
                                            "exam_ids 必须为正整数且不超过 20 个");
                }
                select_ids[select_count++] = id->valueint;
            }
            cJSON_Delete(root);
        }
        cJSON *job = NULL;
        ExportJobError err =
            export_job_retry(db, s->user_id, s->role, job_id,
                             select_count > 0 ? select_ids : NULL, select_count,
                             base_dir, &job);
        if (err != EXPORT_JOB_OK) return reply_export_job_error(conn, err);
        return respond_export_job(conn, MHD_HTTP_OK, job);
    }

    /* 单卷下载：GET /api/v1/exports/{job_id}/files/{exam_id}（下载时卷级复核）。 */
    if (strncmp(rest, "/files/", 7) == 0 && rest[7] != '\0' &&
        strchr(rest + 7, '/') == NULL) {
        if (strcmp(method, "GET") != 0) {
            return reply_exam_not_allowed(conn, "GET");
        }
        const char *exam_text = rest + 7;
        errno = 0;
        char *end = NULL;
        long long parsed = strtoll(exam_text, &end, 10);
        if (errno == ERANGE || *end != '\0' || parsed <= 0 || parsed > INT_MAX) {
            return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_NOT_FOUND",
                                    "exam not found");
        }
        int exam_id = (int)parsed;

        ExportBuffer buffer = { NULL, 0 };
        char format[24];
        ExportJobError err = export_job_download(db, s->user_id, s->role, job_id,
                                                 exam_id, base_dir, &buffer, format,
                                                 sizeof format);
        if (err != EXPORT_JOB_OK) return reply_export_job_error(conn, err);

        const char *extension = export_format_extension(format);
        const char *content_type = export_format_content_type(format);
        char *disposition = NULL;
        cJSON *exam = NULL;
        if (exams_get(db, exam_id, &exam) == EXAMS_OK) {
            disposition = export_disposition(exam, exam_id, extension);
            cJSON_Delete(exam);
        }
        if (disposition == NULL) {
            disposition = export_asprintf("attachment; filename=\"exam-%d.%s\"", exam_id,
                                          extension != NULL ? extension : "bin");
        }
        if (disposition == NULL || content_type == NULL) {
            free(disposition);
            export_buffer_free(&buffer);
            return reply_exam_error(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                                    "EXPORT_STORE_FAILED", "构造文件响应失败");
        }
        enum MHD_Result ret = reply_export_file(conn, &buffer, content_type, disposition);
        free(disposition);
        return ret;
    }

    return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXPORT_JOB_NOT_FOUND",
                            "导出作业不存在或已过期");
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
    if (current_audit) current_audit->actor = s_info.user_id;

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
            if (current_audit) snprintf(current_audit->target, sizeof(current_audit->target), "%d", id);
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
            if (parse_leading_id(id_buf, &exam_id) != 0 || exam_id <= 0 || exam_id > INT_MAX)
                return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXAM_NOT_FOUND",
                                        "exam not found");
            if (q[10] == '\0') {
                return handle_exam_questions(conn, (int)exam_id, method, body,
                                             body_len, cfg, s, db);
            }
            const char *qid_start = q + 11; /* 跳过 "/questions/" */
            long long qid = 0;
            if (parse_leading_id(qid_start, &qid) != 0 || qid <= 0 || qid > INT_MAX)
                return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXAM_NOT_FOUND",
                                        "exam not found");
            return handle_exam_question_item(conn, (int)exam_id, (int)qid, method,
                                             cfg, s, db);
        }
        long long exam_id_plain = parse_path_id(conn, url, "/api/v1/exams/",
                                                "{\"error\":\"exam not found\",\"code\":\"EXAM_NOT_FOUND\"}");
        if (exam_id_plain == 0) return MHD_YES;
        if (exam_id_plain > INT_MAX)
            return reply_exam_error(conn, MHD_HTTP_NOT_FOUND, "EXAM_NOT_FOUND", "exam not found");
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

static int contains_null_escape(const char *body, size_t length) {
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
            strcmp(field->string, "student_answer") != 0 &&
            strcmp(field->string, "parent_node_id") != 0) return 0;
        for (cJSON *previous = root->child; previous != field; previous = previous->next) {
            if (strcmp(previous->string, field->string) == 0) return 0;
        }
    }
    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "question_id");
    cJSON *message = cJSON_GetObjectItemCaseSensitive(root, "message");
    cJSON *conversation = cJSON_GetObjectItemCaseSensitive(root, "conversation_id");
    cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "mode");
    cJSON *answer = cJSON_GetObjectItemCaseSensitive(root, "student_answer");
    cJSON *parent = cJSON_GetObjectItemCaseSensitive(root, "parent_node_id");
    if (!cJSON_IsNumber(id) || id->valueint <= 0 || (double)id->valueint != id->valuedouble ||
        !chat_text_valid(message)) return 0;
    /* 分叉起点：正整数节点 id；跨用户/跨题/跨会话由 conversation_history 返回 404。 */
    if (parent != NULL && (!cJSON_IsNumber(parent) || parent->valuedouble < 1 ||
        (double)(sqlite3_int64)parent->valuedouble != parent->valuedouble)) return 0;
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
    /* HTTP 守护进程异步路径绕过 dispatch_audited，需在此建立聊天审计上下文，
     * 使 401/403 等拒绝经 reply_json 落库 ai/submit 事件。 */
    RouteAudit chat_audit = {.db = db, .module = "ai", .method = method};
    if (!current_audit) current_audit = &chat_audit;
    const char *authorization = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    SessionInfo s_info;
    if (session_lookup(db, extract_bearer_token(authorization), &s_info) != 0)
        return chat_error(conn, 401, "UNAUTHORIZED", "未登录或 token 已过期");
    SessionInfo *session = &s_info;
    if (current_audit) current_audit->actor = s_info.user_id;
    const int submit = strcmp(url, "/api/v1/chat") == 0;
    if ((submit && strcmp(method, "POST") != 0) ||
        (!submit && strcmp(method, "GET") != 0 && strcmp(method, "DELETE") != 0)) {
        if (current_audit == &chat_audit) current_audit = NULL;
        return chat_method_error(conn, submit ? "POST" : "GET, DELETE");
    }
    if (cfg->ai_streams) {
        if (current_audit == &chat_audit) current_audit=NULL;
        return ai_queue_public(conn,url,method,body,body_len,cfg,db,&s_info);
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
            contains_null_escape(body, body_len)) {
            cJSON_Delete(input);
            return chat_error(conn, 400, "INVALID_REQUEST", "请求字段或格式不正确");
        }
        int question_id = cJSON_GetObjectItemCaseSensitive(input, "question_id")->valueint;
        cJSON *conversation = cJSON_GetObjectItemCaseSensitive(input, "conversation_id");
        cJSON *parent_field = cJSON_GetObjectItemCaseSensitive(input, "parent_node_id");
        sqlite3_int64 parent_node = parent_field != NULL ? (sqlite3_int64)parent_field->valuedouble : 0;
        if (parent_node > 0 && conversation == NULL) {
            cJSON_Delete(input);
            return chat_error(conn, 400, "INVALID_REQUEST", "分叉需要同时提供 conversation_id");
        }
        /* 消息单独持有一份：payload 回包后会被清洗，落库仍需原文。 */
        char *owned_message = strdup(cJSON_GetObjectItemCaseSensitive(input, "message")->valuestring);
        if (owned_message == NULL) {
            cJSON_Delete(input); return chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
        }
        if (db == NULL || access(cfg->db_path, R_OK) != 0) {
            free(owned_message); cJSON_Delete(input);
            return chat_error(conn, 500, "INTERNAL_ERROR", "题目读取失败");
        }
        cJSON *source = NULL;
        if (question_read(db, question_id, &source, NULL, NULL) == 500) {
            free(owned_message); cJSON_Delete(input);
            return chat_error(conn, 500, "INTERNAL_ERROR", "题目读取失败");
        }
        cJSON *status = source != NULL ? cJSON_GetObjectItemCaseSensitive(source, "status") : NULL;
        if (source == NULL || (cJSON_IsString(status) && strcmp(status->valuestring, "active") != 0)) {
            free(owned_message); cJSON_Delete(source); cJSON_Delete(input);
            return chat_error(conn, 404, "QUESTION_NOT_FOUND", "题目不存在或不可用");
        }
        /* C3：分叉只继承根到父节点这一条路径，且必须先通过归属校验。
         * 校验失败一律 404（不泄露节点是否存在），路径过长返回 409。 */
        cJSON *history = NULL;
        if (parent_node > 0) {
            int history_status = 0;
            history = conversation_history(db, session->user_id, conversation->valuestring,
                                           question_id, parent_node, &history_status);
            if (history == NULL) {
                free(owned_message); cJSON_Delete(source); cJSON_Delete(input);
                if (history_status == 409)
                    return chat_error(conn, 409, "CONVERSATION_TOO_LONG",
                                      "该分支上下文过长，请从更近的节点继续追问");
                return chat_error(conn, 404, "NODE_NOT_FOUND", "分支节点不存在或不属于当前会话");
            }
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
        if (valid && conversation != NULL && cJSON_AddStringToObject(request, "conversation_id", conversation->valuestring) == NULL) valid = 0;
        /* 只在分叉时传 history：线性追问继续用 Pi 自己的会话上下文，行为不变。 */
        if (valid && history != NULL) {
            if (!cJSON_AddItemToObject(request, "history", history)) valid = 0;
            else history = NULL;
        }
        const char *teaching_fields[] = { "mode", "student_answer" };
        for (size_t i = 0; valid && i < sizeof(teaching_fields) / sizeof(teaching_fields[0]); i++) {
            cJSON *value = cJSON_GetObjectItemCaseSensitive(input, teaching_fields[i]);
            if (value != NULL && cJSON_AddStringToObject(request, teaching_fields[i], value->valuestring) == NULL) valid = 0;
        }
        cJSON *parameters=NULL,*safety=NULL; const char *parameter_error=NULL;
        int owner=0; cJSON *owner_question=NULL;
        int owner_status=question_read(db,question_id,&owner_question,NULL,&owner); cJSON_Delete(owner_question);
        cJSON *metadata=NULL;
        const char *base_model=getenv("AI_MODEL"); if (!base_model || !*base_model) base_model="deepseek-flash";
        if (teacher_mode && owner_status==200 && !teacher_api_metadata(cfg,db,owner,&metadata)) {
            const char *m=ai_text(metadata,"model"); if (m) base_model=m;
        }
        int config_status=ai_parameters(db,owner,question_id,base_model,ai_text(source,"type"),&parameters,&parameter_error);
        cJSON_Delete(metadata);
        char *safety_input=cJSON_PrintUnformatted(input);
        int verdict=safety_input ? ai_moderate(safety_input,"chat",&safety) : -1;
        free(safety_input); cJSON_Delete(safety);
        if (config_status!=200 || verdict!=0) {
            cJSON_Delete(parameters); cJSON_Delete(request); cJSON_Delete(source); cJSON_Delete(input);
            return chat_error(conn,config_status!=200 ? (unsigned)config_status : verdict<0 ? 503 : 422,
                config_status!=200 ? parameter_error : verdict<0 ? "MODERATION_UNAVAILABLE" : verdict==1 ? "CONTENT_FLAGGED" : "CONTENT_BLOCKED",
                "AI配置或内容检查未通过");
        }
        if (cJSON_GetObjectItemCaseSensitive(parameters,"cost_models")) {
            cJSON_Delete(parameters); cJSON_Delete(request); cJSON_Delete(source); cJSON_Delete(input);
            return chat_error(conn,503,"AI_COST_ROUTING_REQUIRES_STREAMS","成本选模须启用持久化队列");
        }
        if (parameters && !cJSON_AddItemToObject(request,"parameters",parameters)) { cJSON_Delete(parameters); valid=0; }
        if (valid && teacher_mode) {
            cJSON *access=NULL;
            const char *code=teacher_api_resolve(cfg,db,session->user_id,session->role,question_id,1,&execution,&access);
            if (code) {
                cJSON_Delete(history); free(owned_message);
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
                    record_response(429, NULL);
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
            cJSON_Delete(history); free(owned_message);
            if (teacher_api_refund(db,execution.charge_id)) fprintf(stderr,"[teacher-api] refund failed\n");
            teacher_api_clear(&execution); return chat_error(conn,500,"INTERNAL_ERROR","题目读取失败");
        }
        out->question_id = question_id;
        out->parent_node_id = parent_node;
        out->message = owned_message;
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
    /* 异步执行器经 proxy_response 直接回包，不经 reply_json；在此归还审计上下文。 */
    if (current_audit == &chat_audit) current_audit = NULL;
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
    free(request.message);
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

/* ── 对话树、通知与个人中心（工作包 C） ── */

/* 所有入口共用：取 Bearer 会话，失败直接 401。 */
static int conversation_session(struct MHD_Connection *conn, sqlite3 *db,
                                const char *method, SessionInfo *out) {
    if (db == NULL) return -1;
    const char *auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    if (session_lookup(db, extract_bearer_token(auth), out) != 0) return -1;
    if (current_audit) current_audit->actor = out->user_id;
    (void)method;
    return 0;
}

static enum MHD_Result conversation_json(struct MHD_Connection *conn, unsigned int status,
                                         cJSON *root) {
    if (root == NULL) return chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) return chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
    enum MHD_Result result = reply_json(conn, status, json);
    cJSON_free(json);
    return result;
}

/* 严格解析 JSON 对象请求体：拒绝尾随内容与 \u0000。 */
static cJSON *conversation_body(const char *body, size_t body_len) {
    if (body == NULL) return NULL;
    const char *end = NULL;
    cJSON *input = cJSON_ParseWithLengthOpts(body, body_len + 1, &end, 1);
    if (!cJSON_IsObject(input) || end != body + body_len || contains_null_escape(body, body_len)) {
        cJSON_Delete(input);
        return NULL;
    }
    return input;
}

/* GET /conversations/{uuid}/nodes
 * PUT /conversation-nodes/{id}
 * GET|POST /notifications[/read]
 * GET /me/quota, GET /me/activity */
static enum MHD_Result handle_conversations(struct MHD_Connection *conn, const char *url,
                                            const char *method, const char *body,
                                            size_t body_len, const AppConfig *cfg, sqlite3 *db) {
    static const char conversations_prefix[] = "/api/v1/conversations/";
    static const char nodes_prefix[] = "/api/v1/conversation-nodes/";

    SessionInfo s_info;
    if (conversation_session(conn, db, method, &s_info) != 0)
        return chat_error(conn, 401, "UNAUTHORIZED", "未登录或 token 已过期");
    const int user_id = s_info.user_id;

    if (strncmp(url, conversations_prefix, sizeof(conversations_prefix) - 1) == 0) {
        if (strcmp(method, "GET") != 0) return chat_error(conn, 405, "METHOD_NOT_ALLOWED", "仅支持 GET");
        const char *conversation = url + sizeof(conversations_prefix) - 1;
        const char *suffix = strstr(conversation, "/nodes");
        char id[37];
        if (suffix == NULL || strcmp(suffix, "/nodes") != 0 ||
            (size_t)(suffix - conversation) != 36)
            return chat_error(conn, 404, "CONVERSATION_NOT_FOUND", "会话不存在或已过期");
        /* 先截断再校验：url 里 uuid 后面紧跟 /nodes，不能直接拿整段做格式判断。 */
        memcpy(id, conversation, 36);
        id[36] = '\0';
        if (!chat_uuid_valid(id))
            return chat_error(conn, 404, "CONVERSATION_NOT_FOUND", "会话不存在或已过期");
        int status = 0;
        cJSON *tree = conversation_tree(db, user_id, id, &status);
        if (tree == NULL)
            return status == 404
                ? chat_error(conn, 404, "CONVERSATION_NOT_FOUND", "会话不存在或已过期")
                : chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
        return conversation_json(conn, 200, tree);
    }

    if (strncmp(url, nodes_prefix, sizeof(nodes_prefix) - 1) == 0) {
        if (strcmp(method, "PUT") != 0) return chat_error(conn, 405, "METHOD_NOT_ALLOWED", "仅支持 PUT");
        const char *raw = url + sizeof(nodes_prefix) - 1;
        char *end = NULL;
        errno = 0;
        long long node_id = strtoll(raw, &end, 10);
        if (errno || end == raw || *end != '\0' || node_id <= 0)
            return chat_error(conn, 404, "NODE_NOT_FOUND", "节点不存在");
        cJSON *input = conversation_body(body, body_len);
        cJSON *value = input != NULL ? cJSON_GetObjectItemCaseSensitive(input, "is_recommended") : NULL;
        if (value == NULL || !cJSON_IsBool(value)) {
            cJSON_Delete(input);
            return chat_error(conn, 400, "INVALID_REQUEST", "is_recommended 必须是布尔值");
        }
        int status = 0;
        int flag = cJSON_IsTrue(value) ? 1 : 0;
        int rc = conversation_recommend(db, user_id, (sqlite3_int64)node_id, flag, &status);
        cJSON_Delete(input);
        if (rc != 0) {
            if (status == 400) return chat_error(conn, 400, "NODE_NOT_ASSISTANT", "只有助手回复可以设为推荐");
            return chat_error(conn, 404, "NODE_NOT_FOUND", "节点不存在");
        }
        cJSON *root = cJSON_CreateObject();
        if (root == NULL) return chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
        cJSON_AddNumberToObject(root, "id", (double)node_id);
        cJSON_AddBoolToObject(root, "is_recommended", flag != 0);
        return conversation_json(conn, 200, root);
    }

    if (strcmp(url, "/api/v1/notifications") == 0) {
        if (strcmp(method, "GET") != 0) return chat_error(conn, 405, "METHOD_NOT_ALLOWED", "仅支持 GET");
        int status = 0;
        cJSON *list = notifications_list(db, user_id, 0, 50, &status);
        if (list == NULL) return chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
        return conversation_json(conn, 200, list);
    }

    if (strcmp(url, "/api/v1/notifications/read") == 0) {
        if (strcmp(method, "POST") != 0) return chat_error(conn, 405, "METHOD_NOT_ALLOWED", "仅支持 POST");
        cJSON *input = conversation_body(body, body_len);
        if (input == NULL) return chat_error(conn, 400, "INVALID_REQUEST", "请求格式不正确");
        int updated = 0, status = 0;
        int rc = notifications_mark(db, user_id, input, &updated, &status);
        cJSON_Delete(input);
        if (rc != 0)
            return status == 401 ? chat_error(conn, 401, "UNAUTHORIZED", "未登录或 token 已过期")
                                 : chat_error(conn, 400, "INVALID_REQUEST", "ids 最多 100 条，或使用 all");
        cJSON *root = cJSON_CreateObject();
        if (root == NULL) return chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
        cJSON_AddNumberToObject(root, "updated", updated);
        return conversation_json(conn, 200, root);
    }

    if (strcmp(url, "/api/v1/me/quota") == 0) {
        if (strcmp(method, "GET") != 0) return chat_error(conn, 405, "METHOD_NOT_ALLOWED", "仅支持 GET");
        int status = 0;
        cJSON *quota = me_quota(db, user_id, cfg, &status);
        if (quota == NULL) return chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
        return conversation_json(conn, 200, quota);
    }

    if (strcmp(url, "/api/v1/me/activity") == 0) {
        if (strcmp(method, "GET") != 0) return chat_error(conn, 405, "METHOD_NOT_ALLOWED", "仅支持 GET");
        int status = 0;
        cJSON *activity = me_activity(db, user_id, 20, &status);
        if (activity == NULL) return chat_error(conn, 500, "INTERNAL_ERROR", "服务器内部错误");
        return conversation_json(conn, 200, activity);
    }

    return chat_error(conn, 404, "NOT_FOUND", "接口不存在");
}

/* ── 路由分发入口 ── */

typedef enum MHD_Result (*RouteHandler)(struct MHD_Connection *, const char *, const char *,
                                        const char *, size_t, const AppConfig *, sqlite3 *);

static enum MHD_Result dispatch_audited(RouteHandler handler, struct MHD_Connection *conn,
                                        const char *url, const char *method, const char *body,
                                        size_t len, const AppConfig *cfg, sqlite3 *db) {
    RouteAudit event = {.db = db, .method = method};
    if (handler == handle_chat) {
        event.module = "ai";
        current_audit = &event;
    } else if (!strcmp(method, "POST") || !strcmp(method, "PUT") ||
               !strcmp(method, "PATCH") || !strcmp(method, "DELETE")) {
        int question = handler == handle_questions;
        int exports = handler == handle_export_jobs;
        event.module = exports ? "exports" : (question ? "questions" : "exams");
        const char *suffix = url + strlen(exports ? "/api/v1/exports"
                                     : (question ? "/api/v1/questions" : "/api/v1/exams"));
        if (*suffix == '/' && isdigit((unsigned char)suffix[1])) {
            char *end = NULL;
            errno = 0;
            long long id = strtoll(suffix + 1, &end, 10);
            if (!errno && id > 0 && (!*end || *end == '/'))
                snprintf(event.target, sizeof(event.target), "%lld", id);
        }
        if (question && str_ends_with(suffix, "/review")) event.action = "review";
        else if (question && str_ends_with(suffix, "/ai-answer"))
            event.action = !strcmp(method, "DELETE") ? "revoke_ai_answer" : "publish_ai_answer";
        else if (exports && str_ends_with(suffix, "/retry")) event.action = "retry";
        else if (!question && !exports && strstr(suffix, "/questions"))
            event.action = !strcmp(method, "POST") ? "append_question" :
                           !strcmp(method, "DELETE") ? "remove_question" : "set_questions";
        else if (!question && strstr(suffix, "/export")) event.action = "export_policy";
        else if (!strcmp(method, "POST")) event.action = "create";
        else if (!strcmp(method, "DELETE")) event.action = "delete";
        else if (!strcmp(method, "PATCH")) event.action = "status";
        else event.action = "update";
        current_audit = &event;
    }
    enum MHD_Result result = handler(conn, url, method, body, len, cfg, db);
    /* 405 等自定义响应未经过 reply_json。 */
    if (current_audit) record_response(result == MHD_NO ? 500 : 405, NULL);
    return result;
}

enum MHD_Result route_dispatch(struct MHD_Connection *conn, const char *url,
                               const char *method, const char *body,
                               size_t body_len, const AppConfig *cfg,
                               sqlite3 *db /* 每请求独占连接，替换原 cfg.db（契约 §3.5） */) {
    if (!strncmp(url,"/internal/v1/queue",18))
        return ai_queue_internal(conn,url,method,body,body_len,cfg,db);
    if (!strncmp(url,"/internal/v1/ops",16) || !strcmp(url,"/api/v1/admin/health-stats"))
        return ai_ops_route(conn,url,method,body,body_len,cfg,db);
    if (!strcmp(url,"/api/v1/admin/platform-config") || !strncmp(url,"/api/v1/admin/moderation-reviews",32) ||
        !strcmp(url,"/api/v1/teacher/ai-config") || !strcmp(url,"/api/v1/teacher/duplicate-policy") ||
        (!strncmp(url,"/api/v1/questions/",18) && strstr(url,"/ai-config")))
        return ai_platform_route(conn,url,method,body,body_len,cfg,db);
    if (!strcmp(url,"/api/v1/ai/quotas") || !strcmp(url,"/api/v1/donations") ||
        !strcmp(url,"/api/v1/teacher/donation-usage") ||
        !strcmp(url,"/api/v1/teacher/ai-api") || !strcmp(url,"/api/v1/teacher/ai-usage") ||
        (!strcmp(url,"/api/v1/ai/access") && cfg->ai_routing_mode && !strcmp(cfg->ai_routing_mode,"teacher")))
        return teacher_api_route(conn,url,method,body,body_len,cfg,db);
    /* GET /api/v1/health */
    if (strcmp(method, "GET") == 0 &&
        strncmp(url, "/api/v1/health", 14) == 0 &&
        (url[14] == '\0' || url[14] == '?')) {
        return handle_health(conn, cfg, db);
    }

    if (!strcmp(url, "/api/v1/auth/login") || !strcmp(url, "/api/v1/auth/register") ||
        !strcmp(url, "/api/v1/me/profile") || !strcmp(url, "/api/v1/me/password") ||
        !strcmp(url, "/api/v1/admin/users") || !strcmp(url, "/api/v1/admin/audit-logs") ||
        !strcmp(url, "/api/v1/admin/usage-stats") ||
        !strncmp(url, "/api/v1/admin/users/", sizeof("/api/v1/admin/users/") - 1))
        return account_route(conn, url + sizeof("/api/v1") - 1, method, body, body_len, db);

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
    if (!strcmp(url, "/api/v1/submission-teachers") ||
        !strcmp(url, "/api/v1/teacher/submission-policy") ||
        !strcmp(url, "/api/v1/submissions") ||
        !strncmp(url, "/api/v1/submissions/", sizeof("/api/v1/submissions/") - 1) ||
        strcmp(url, "/api/v1/questions") == 0 ||
        strncmp(url, "/api/v1/questions/", sizeof("/api/v1/questions/") - 1) == 0) {
        return dispatch_audited(handle_questions, conn, url, method, body, body_len, cfg, db);
    }

    if (!strncmp(url, "/api/v1/conversations/", sizeof("/api/v1/conversations/") - 1) ||
        !strncmp(url, "/api/v1/conversation-nodes/", sizeof("/api/v1/conversation-nodes/") - 1) ||
        strcmp(url, "/api/v1/notifications") == 0 ||
        strcmp(url, "/api/v1/notifications/read") == 0 ||
        strcmp(url, "/api/v1/me/quota") == 0 ||
        strcmp(url, "/api/v1/me/activity") == 0)
        return handle_conversations(conn, url, method, body, body_len, cfg, db);

    if (strcmp(url, "/api/v1/chat") == 0 ||
        strncmp(url, "/api/v1/chat/", sizeof("/api/v1/chat/") - 1) == 0) {
        return dispatch_audited(handle_chat, conn, url, method, body, body_len, cfg, db);
    }

    /* 试卷接口：读、创建、元数据写、状态切换（F03） */
    if (strcmp(url, "/api/v1/exams") == 0 ||
        strncmp(url, "/api/v1/exams/", sizeof("/api/v1/exams/") - 1) == 0) {
        return dispatch_audited(handle_exams, conn, url, method, body, body_len, cfg, db);
    }

    /* E2 批量异步导出作业（docs/export.md §9）：创建 / 进度 / 重试 / 下载 */
    if (strcmp(url, "/api/v1/exports") == 0 ||
        strncmp(url, "/api/v1/exports/", sizeof("/api/v1/exports/") - 1) == 0) {
        return dispatch_audited(handle_export_jobs, conn, url, method, body, body_len, cfg, db);
    }

    /* 其他 /api/ 路径 → 404 */
    if (strncmp(url, "/api/", 5) == 0) {
        return reply_json(conn, MHD_HTTP_NOT_FOUND,
                          "{\"error\":\"api not found\"}");
    }

    return serve_static(conn, url, cfg);
}
