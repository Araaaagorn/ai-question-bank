#define _POSIX_C_SOURCE 200809L
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "questions.h"
#include "kv_store.h"

static const char *const names[] = {
    "content", "type", "answer", "analysis", "options", "knowledge_points"
};

static const char *str(const cJSON *q, const char *name) {
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(q, name));
}

/* 仅拷贝公开题目字段。客户端不能借题目对象指定身份、状态或审批结果。 */
static cJSON *merge(const cJSON *input, const cJSON *base, int *changed) {
    cJSON *q = cJSON_CreateObject();
    if (!q) return NULL;
    for (int i = 0; i < 6; ++i) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(input, names[i]);
        if (v) *changed = 1;
        else v = cJSON_GetObjectItemCaseSensitive(base, names[i]);
        cJSON *item = v ? cJSON_Duplicate(v, 1) :
            (i >= 4 ? cJSON_CreateArray() : cJSON_CreateString(""));
        if (!item || !cJSON_AddItemToObject(q, names[i], item)) {
            cJSON_Delete(item);
            cJSON_Delete(q);
            return NULL;
        }
    }
    return q;
}

cJSON *question_fields(const cJSON *source) {
    int ignored = 0;
    return merge(source, NULL, &ignored);
}

static const char *validate(const cJSON *q) {
    const char *type = str(q, "type"), *answer = str(q, "answer");
    if (!str(q, "content") || !*str(q, "content")) return "content 为必填非空字段";
    if (!type || (strcmp(type, "single_choice") && strcmp(type, "short_answer")))
        return "type 仅支持 single_choice 或 short_answer";
    if (!answer || !*answer) return "answer 为必填非空字段";
    if (!str(q, "analysis")) return "analysis 必须为字符串";
    const cJSON *options = cJSON_GetObjectItemCaseSensitive(q, "options");
    if (!cJSON_IsArray(options)) return "options 必须为数组";
    if (!strcmp(type, "short_answer") && options->child) return "简答题 options 必须为空数组";
    if (!strcmp(type, "single_choice")) {
        int found = 0;
        const cJSON *option;
        cJSON_ArrayForEach(option, options) {
            const char *label = str(option, "label"), *text = str(option, "text");
            if (!cJSON_IsObject(option) || !label || !*label || !text || !*text)
                return "每个选项需包含非空的 label 与 text";
            if (!strcmp(label, answer)) found = 1;
        }
        if (!found) return "answer 必须是某个选项的 label";
    }
    const cJSON *points = cJSON_GetObjectItemCaseSensitive(q, "knowledge_points"), *point;
    if (!cJSON_IsArray(points)) return "knowledge_points 必须为数组";
    cJSON_ArrayForEach(point, points)
        if (!cJSON_IsString(point)) return "knowledge_points 必须为字符串数组";
    return NULL;
}

int question_prepare(const cJSON *input, const cJSON *base, cJSON **out, const char **error) {
    int changed = 0;
    if (!cJSON_IsObject(input)) {
        *error = "请提供题目对象";
        return 400;
    }
    cJSON *q = merge(input, base, &changed);
    if (!q) return 500;
    const char *problem = changed ? validate(q) : "请求体未包含任何可更新字段";
    if (problem) {
        *error = problem;
        cJSON_Delete(q);
        return 400;
    }
    *out = q;
    return 200;
}

/* qdata 仍使用 KV 格式。一次读取完整题目，列表只扫描一次，不做逐题查询。 */
#define VALUE(name) "max(CASE value_name WHEN '" name "' THEN value END)"
#define READ_QUESTION "SELECT key_name," VALUE("content") "," VALUE("type") "," \
    VALUE("answer") "," VALUE("analysis") "," VALUE("options") "," VALUE("knowledge_points") \
    ",coalesce(" VALUE("version") ",'1')," VALUE("teacher_id") " FROM qdata "
#define ACTIVE " GROUP BY key_name HAVING coalesce(" VALUE("status") ",'active')='active'"

static cJSON *decode(sqlite3_stmt *st) {
    cJSON *q = cJSON_CreateObject();
    if (!q || !cJSON_AddNumberToObject(q, "id", sqlite3_column_int(st, 0)) ||
        !cJSON_AddStringToObject(q, "status", "active")) goto fail;
    for (int i = 0; i < 6; ++i) {
        const char *text = (const char *)sqlite3_column_text(st, i + 1);
        cJSON *item = i >= 4 ? cJSON_Parse(text ? text : "[]") :
                                cJSON_CreateString(text ? text : "");
        if (!item || !cJSON_AddItemToObject(q, names[i], item)) {
            cJSON_Delete(item);
            goto fail;
        }
    }
    return q;
fail:
    cJSON_Delete(q);
    return NULL;
}

int question_read(sqlite3 *db, int id, cJSON **out, int *version, int *owner) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, READ_QUESTION "WHERE key_name=CAST(? AS TEXT)" ACTIVE,
                           -1, &st, NULL) != SQLITE_OK) return 500;
    sqlite3_bind_int(st, 1, id);
    int rc = sqlite3_step(st);
    int status = rc == SQLITE_DONE ? 404 : 500;
    if (rc == SQLITE_ROW) {
        if (version) *version = sqlite3_column_int(st, 7);
        if (owner) *owner = sqlite3_column_int(st, 8);
        *out = decode(st);
        if (*out) status = 200;
    }
    sqlite3_finalize(st);
    return status;
}

int question_list(sqlite3 *db, cJSON *array) {
    sqlite3_stmt *st = NULL;
    if (!array || sqlite3_prepare_v2(db, READ_QUESTION ACTIVE " ORDER BY CAST(key_name AS INTEGER)",
                                     -1, &st, NULL) != SQLITE_OK) return 500;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        cJSON *q = decode(st);
        if (!q || !cJSON_AddItemToArray(array, q)) {
            cJSON_Delete(q);
            break;
        }
    }
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 200 : 500;
}

/* 投稿和 qdata 共用序列化。前四项为文本，后两项为 JSON 数组。 */
static int bind_field(sqlite3_stmt *st, int index, const cJSON *fields, int i) {
    if (i < 4) {
        const char *text = str(fields, names[i]);
        return text && sqlite3_bind_text(st, index, text, -1, SQLITE_TRANSIENT) == SQLITE_OK;
    }
    char *json = cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(fields, names[i]));
    if (!json) return 0;
    return sqlite3_bind_text(st, index, json, -1, cJSON_free) == SQLITE_OK;
}

int question_bind(sqlite3_stmt *st, const cJSON *fields) {
    for (int i = 0; i < 6; ++i)
        if (!bind_field(st, i + 1, fields, i)) return 0;
    return 1;
}

/* 新题用 INSERT 防止错误取号覆盖原题；更新不改 teacher_id 等归属信息。
 * version=1 仅用于新建，旧库缺 version 按 1 读取。 */
int question_write(sqlite3 *db, int id, const cJSON *fields, int version,
                   int owner, int submitter, int reviewer) {
    if (id <= 0 || version <= 0 || sqlite3_get_autocommit(db)) return 500;
    sqlite3_stmt *st = NULL;
    const char *sql = version == 1 ?
        "INSERT INTO qdata(key_name,value_name,value) VALUES(?1,?2,?3)" :
        "INSERT INTO qdata(key_name,value_name,value) VALUES(?1,?2,?3) "
        "ON CONFLICT(key_name,value_name) DO UPDATE SET value=excluded.value,updated_at=datetime('now')";
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return 500;
    const char *meta[] = {"version", "teacher_id", "submitted_by", "reviewed_by", "status"};
    const int numbers[] = {version, owner, submitter, reviewer};
    sqlite3_bind_int(st, 1, id);
    int ok = 1;
    for (int i = 0; ok && i < (version == 1 ? 11 : 7); ++i) {
        if (i == 9 && !reviewer) continue;
        sqlite3_reset(st);
        sqlite3_bind_text(st, 2, i < 6 ? names[i] : meta[i - 6], -1, SQLITE_STATIC);
        if (i < 6) ok = bind_field(st, 3, fields, i);
        else if (i == 10) ok = sqlite3_bind_text(st, 3, "active", -1, SQLITE_STATIC) == SQLITE_OK;
        else ok = sqlite3_bind_int(st, 3, numbers[i - 6]) == SQLITE_OK;
        ok = ok && sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(db) == 1;
    }
    sqlite3_finalize(st);
    return ok ? 200 : 500;
}
