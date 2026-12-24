#include "audit.h"
#include "cJSON.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

/* 历史补录和触发器共用投影，避免将 CLI 的用户名、操作员和理由等自由文本带入新表。 */
#define IMPORT_EVENT "INSERT INTO audit_logs(actor_id,module,action,target_id,result,created_at,request_id) "
#define IMPORT_ACCESS IMPORT_EVENT \
    "SELECT NULL,'ai_access',CASE WHEN action IN('grant','revoke') THEN action ELSE 'unknown' END," \
    "CAST(user_id AS INTEGER),'success',CAST(created_at AS INTEGER),'ai_access:'||id FROM ai_access_audit "
#define IMPORT_TEACHER IMPORT_EVENT \
    "SELECT CAST(teacher_id AS INTEGER),'teacher_api'," \
    "CASE WHEN action IN('configure_or_enable','disable') THEN action ELSE 'unknown' END," \
    "CAST(teacher_id AS INTEGER),'success',CAST(created_at AS INTEGER),'teacher_api:'||id FROM teacher_ai_audit "

static int run(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

int audit_init(sqlite3 *db) {
    static const char schema[] =
        "CREATE TABLE IF NOT EXISTS audit_logs("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,actor_id INTEGER,module TEXT NOT NULL,action TEXT NOT NULL,"
        "target_id TEXT,result TEXT NOT NULL CHECK(result IN('success','failure')),"
        "created_at INTEGER NOT NULL DEFAULT (CAST(strftime('%s','now') AS INTEGER)),"
        "request_id TEXT NOT NULL UNIQUE,input_tokens INTEGER,output_tokens INTEGER);"
        "CREATE INDEX IF NOT EXISTS audit_time ON audit_logs(created_at DESC,id DESC);"
        "CREATE INDEX IF NOT EXISTS audit_actor ON audit_logs(actor_id,created_at DESC,id DESC);"
        "CREATE INDEX IF NOT EXISTS audit_module ON audit_logs(module,created_at DESC,id DESC);"
        "CREATE INDEX IF NOT EXISTS audit_action ON audit_logs(action,created_at DESC,id DESC);";
    static const char migrate[] =
        IMPORT_ACCESS "WHERE 1 ON CONFLICT(request_id) DO NOTHING;"
        IMPORT_TEACHER "WHERE 1 ON CONFLICT(request_id) DO NOTHING;"
        "CREATE TRIGGER IF NOT EXISTS audit_access_insert AFTER INSERT ON ai_access_audit BEGIN "
        IMPORT_ACCESS "WHERE id=NEW.id; END;"
        "CREATE TRIGGER IF NOT EXISTS audit_teacher_insert AFTER INSERT ON teacher_ai_audit BEGIN "
        IMPORT_TEACHER "WHERE id=NEW.id; END;";

    /* 同事务安装触发器并补录历史，多实例串行启动时只首次扫描旧表。 */
    if (!db || run(db, "BEGIN IMMEDIATE")) return -1;
    sqlite3_stmt *check = NULL;
    int ready = sqlite3_prepare_v2(db,
        "SELECT count(*) FROM sqlite_schema WHERE (type='table' AND name='audit_logs') "
        "OR (type='trigger' AND name IN('audit_access_insert','audit_teacher_insert'))",
        -1, &check, NULL) == SQLITE_OK && sqlite3_step(check) == SQLITE_ROW;
    int installed = ready && sqlite3_column_int(check, 0) == 3;
    sqlite3_finalize(check);
    if (!ready || run(db, schema) || (!installed && run(db, migrate)) || run(db, "COMMIT")) {
        if (!sqlite3_get_autocommit(db)) run(db, "ROLLBACK");
        return -1;
    }
    return 0;
}

static int valid_module(const char *module) {
    static const char *const modules[] = {
        "auth", "users", "questions", "exams", "exports", "ai", "teacher_api", "ai_access"
    };
    for (size_t i = 0; i < sizeof(modules) / sizeof(modules[0]); i++) {
        if (!strcmp(module, modules[i])) return 1;
    }
    return 0;
}

static int valid_action(const char *action) {
    size_t len = strlen(action);
    return len && len <= 64 && strspn(action, "abcdefghijklmnopqrstuvwxyz0123456789_") == len;
}

static sqlite3_int64 parse_number(const char *text, sqlite3_int64 max) {
    if (!text || !*text) return -1;
    sqlite3_int64 value = 0;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9' || value > (max - (*p - '0')) / 10) return -1;
        value = value * 10 + (*p - '0');
    }
    return value;
}

static int recorded(sqlite3 *db, const char *id) {
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM audit_logs WHERE request_id=?1", -1, &s, NULL) != SQLITE_OK)
        return -1;
    int rc = sqlite3_bind_text(s, 1, id, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_step(s);
    sqlite3_finalize(s);
    return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
}

static int insert_event(sqlite3 *db, int actor, const char *module, const char *action,
                        const char *target, int success, const char *request_id,
                        sqlite3_int64 input, sqlite3_int64 output) {
    /* 已有回执仅查唯一索引。并发首次观察同一终态时，唯一约束仍保证只写一条。 */
    if (request_id) {
        int seen = recorded(db, request_id);
        if (seen != 0) return seen > 0 ? 0 : -1;
    }
    static const char sql[] =
        "INSERT INTO audit_logs(actor_id,module,action,target_id,result,request_id,input_tokens,output_tokens) "
        "VALUES(NULLIF(?1,0),?2,?3,?4,?5,COALESCE(?6,lower(hex(randomblob(16)))),NULLIF(?7,-1),NULLIF(?8,-1)) "
        "ON CONFLICT(request_id) DO NOTHING";
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK) return -1;
    int ok = sqlite3_bind_int(s, 1, actor > 0 ? actor : 0) == SQLITE_OK &&
        sqlite3_bind_text(s, 2, module, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(s, 3, action, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(s, 4, target, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(s, 5, success ? "success" : "failure", -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_text(s, 6, request_id, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_int64(s, 7, input) == SQLITE_OK && sqlite3_bind_int64(s, 8, output) == SQLITE_OK &&
        sqlite3_step(s) == SQLITE_DONE;
    sqlite3_finalize(s);
    return ok ? 0 : -1;
}

int audit_record(sqlite3 *db, int actor_id, const char *module, const char *action,
                 const char *target_id, int http_status) {
    if (!db || !module || !valid_module(module) || !action || !valid_action(action) ||
        (target_id && (strlen(target_id) > 19 || parse_number(target_id, LLONG_MAX) <= 0))) return -1;
    return insert_event(db, actor_id, module, action, target_id,
                        http_status >= 200 && http_status < 300, NULL, -1, -1);
}

static int valid_job_id(const char *id) {
    if (!id || strlen(id) != 36 || id[14] != '4' || !strchr("89ab", id[19])) return 0;
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (id[i] != '-') return 0;
        } else if (!strchr("0123456789abcdef", id[i])) return 0;
    }
    return 1;
}

static sqlite3_int64 tokens(const cJSON *usage, const char *name) {
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(usage, name);
    if (!cJSON_IsNumber(n) || !(n->valuedouble >= 0 && n->valuedouble <= 9007199254740991.0))
        return -1;
    sqlite3_int64 value = (sqlite3_int64)n->valuedouble;
    return (double)value == n->valuedouble ? value : -1;
}

int audit_chat(sqlite3 *db, int actor_id, const char *method, int http_status,
               const char *response_json) {
    if (!db || !method) return -1;
    int submit = !strcmp(method, "POST");
    if (http_status < 200 || http_status >= 300) {
        /* 查询超时、过期、无权限均不代表任务失败。 */
        return submit ? audit_record(db, actor_id, "ai", "submit", NULL, http_status) : 0;
    }
    cJSON *root = response_json ? cJSON_ParseWithOpts(response_json, NULL, 1) : NULL;
    const char *job = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "job_id"));
    const char *state = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "status"));
    int rc = -1;
    if (!valid_job_id(job) || !state) goto done;
    if (!strcmp(state, "queued") || !strcmp(state, "running")) {
        rc = 0;
        if (submit) {
            char id[sizeof("submit:") + 36];
            snprintf(id, sizeof(id), "submit:%s", job);
            rc = insert_event(db, actor_id, "ai", "submit", job, 1, id, -1, -1);
        }
    } else if (!strcmp(state, "succeeded") || !strcmp(state, "failed") || !strcmp(state, "cancelled")) {
        cJSON *usage = cJSON_GetObjectItemCaseSensitive(root, "usage");
        rc = insert_event(db, actor_id, "ai", state, job, !strcmp(state, "succeeded"), job,
                          tokens(usage, "input_tokens"), tokens(usage, "output_tokens"));
    }
done:
    cJSON_Delete(root);
    return rc;
}

struct filters {
    const char *module;
    const char *action;
    sqlite3_int64 actor, from, to, page, size;
};

static int parse_filters(struct MHD_Connection *conn, struct filters *f) {
    const char *actor = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "actor_id");
    const char *from = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "from");
    const char *to = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "to");
    const char *page = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "page");
    const char *size = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "page_size");
    f->module = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "module");
    f->action = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "action");
    f->actor = actor ? parse_number(actor, INT_MAX) : 0;
    f->from = from ? parse_number(from, 253402300799LL) : -1;
    f->to = to ? parse_number(to, 253402300799LL) : -1;
    f->page = page ? parse_number(page, INT_MAX) : 1;
    f->size = size ? parse_number(size, 100) : 20;
    return (!f->module || valid_module(f->module)) && (!f->action || valid_action(f->action)) &&
        (!actor || f->actor > 0) && (!from || f->from >= 0) && (!to || f->to >= 0) &&
        (!from || !to || f->from <= f->to) && f->page > 0 && f->size > 0;
}

/* 只选择固定 SQL 子句，筛选值一律绑定。避免 (? IS NULL OR ...) 使索引失效。 */
static int prepare_list(sqlite3 *db, const struct filters *f, int count, sqlite3_stmt **s) {
    char sql[512];
    /* 无筛选时省去 WHERE，保留 SQLite 的 count(*) 快速路径。 */
    int filtered = f->actor || f->module || f->action || f->from >= 0 || f->to >= 0;
    int len = snprintf(sql, sizeof(sql), "SELECT %s FROM audit_logs%s%s%s%s%s%s%s",
        count ? "count(*)" :
            "id,actor_id,module,action,target_id,result,created_at,request_id,input_tokens,output_tokens",
        filtered ? " WHERE 1" : "",
        f->actor ? " AND actor_id=?1" : "", f->module ? " AND module=?2" : "",
        f->action ? " AND action=?3" : "", f->from >= 0 ? " AND created_at>=?4" : "",
        f->to >= 0 ? " AND created_at<=?5" : "",
        count ? "" : " ORDER BY created_at DESC,id DESC LIMIT ?6 OFFSET ?7");
    if (len < 0 || (size_t)len >= sizeof(sql) ||
        sqlite3_prepare_v2(db, sql, -1, s, NULL) != SQLITE_OK) return -1;
    if ((f->actor && sqlite3_bind_int64(*s, 1, f->actor) != SQLITE_OK) ||
        (f->module && sqlite3_bind_text(*s, 2, f->module, -1, SQLITE_STATIC) != SQLITE_OK) ||
        (f->action && sqlite3_bind_text(*s, 3, f->action, -1, SQLITE_STATIC) != SQLITE_OK) ||
        (f->from >= 0 && sqlite3_bind_int64(*s, 4, f->from) != SQLITE_OK) ||
        (f->to >= 0 && sqlite3_bind_int64(*s, 5, f->to) != SQLITE_OK) ||
        (!count && (sqlite3_bind_int64(*s, 6, f->size) != SQLITE_OK ||
                    sqlite3_bind_int64(*s, 7, (f->page - 1) * f->size) != SQLITE_OK))) return -1;
    return 0;
}

static int add_row(cJSON *logs, sqlite3_stmt *s) {
    cJSON *row = cJSON_CreateObject();
    if (!row || !cJSON_AddItemToArray(logs, row)) {
        cJSON_Delete(row);
        return -1;
    }
    for (int i = 0; i < sqlite3_column_count(s); i++) {
        const char *name = sqlite3_column_name(s, i);
        if (!name) return -1;
        int type = sqlite3_column_type(s, i);
        if (type == SQLITE_NULL) {
            if (!cJSON_AddNullToObject(row, name)) return -1;
        } else if (type == SQLITE_INTEGER) {
            if (!cJSON_AddNumberToObject(row, name, (double)sqlite3_column_int64(s, i))) return -1;
        } else if (type == SQLITE_TEXT) {
            const char *value = (const char *)sqlite3_column_text(s, i);
            if (!value || !cJSON_AddStringToObject(row, name, value)) return -1;
        } else return -1;
    }
    return 0;
}

static int list_logs(sqlite3 *db, const struct filters *f, cJSON *root) {
    cJSON *logs = cJSON_AddArrayToObject(root, "logs");
    if (!logs || !db || run(db, "BEGIN")) return -1;
    sqlite3_stmt *s = NULL;
    if (prepare_list(db, f, 1, &s) || sqlite3_step(s) != SQLITE_ROW) goto fail;
    sqlite3_int64 total = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s);
    s = NULL;
    if (total > (f->page - 1) * f->size) {
        if (prepare_list(db, f, 0, &s)) goto fail;
        int rc;
        while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
            if (add_row(logs, s)) goto fail;
        }
        if (rc != SQLITE_DONE) goto fail;
        sqlite3_finalize(s);
        s = NULL;
    }
    if (run(db, "COMMIT")) goto fail;
    return cJSON_AddNumberToObject(root, "total", (double)total) &&
        cJSON_AddNumberToObject(root, "page", (double)f->page) &&
        cJSON_AddNumberToObject(root, "page_size", (double)f->size) ? 0 : -1;
fail:
    sqlite3_finalize(s);
    if (!sqlite3_get_autocommit(db)) run(db, "ROLLBACK");
    return -1;
}

static enum MHD_Result reply(struct MHD_Connection *conn, unsigned status, const char *json) {
    struct MHD_Response *response =
        MHD_create_response_from_buffer(strlen(json), (void *)json, MHD_RESPMEM_MUST_COPY);
    if (!response) return MHD_NO;
    enum MHD_Result result = MHD_NO;
    if (MHD_add_response_header(response, "Content-Type", "application/json; charset=utf-8") == MHD_YES &&
        MHD_add_response_header(response, "Cache-Control", "no-store") == MHD_YES)
        result = MHD_queue_response(conn, status, response);
    MHD_destroy_response(response);
    return result;
}

enum MHD_Result audit_handle_list(struct MHD_Connection *conn, sqlite3 *db) {
    struct filters f;
    if (!parse_filters(conn, &f))
        return reply(conn, 400, "{\"error\":\"审计筛选或分页参数无效\"}");
    cJSON *root = cJSON_CreateObject();
    char *json = root && !list_logs(db, &f, root) ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    if (!json) {
        fprintf(stderr, "[audit] query failed\n");
        return reply(conn, 500, "{\"error\":\"审计日志查询失败\"}");
    }
    enum MHD_Result result = reply(conn, 200, json);
    cJSON_free(json);
    return result;
}
