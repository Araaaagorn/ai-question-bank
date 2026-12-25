#define _POSIX_C_SOURCE 200809L
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "questions.h"
#include "kv_store.h"

static const char *const names[] = {
    "content", "type", "answer", "analysis", "options", "knowledge_points",
    "difficulty", "tags"
};

static const char *str(const cJSON *q, const char *name) {
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(q, name));
}

/* 仅拷贝公开题目字段。客户端不能借题目对象指定身份、状态或审批结果。 */
static cJSON *merge(const cJSON *input, const cJSON *base, int *changed) {
    cJSON *q = cJSON_CreateObject();
    if (!q) return NULL;
    for (int i = 0; i < 8; ++i) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(input, names[i]);
        if (v) *changed = 1;
        else v = cJSON_GetObjectItemCaseSensitive(base, names[i]);
        if (!v && i >= 6) continue; /* 不给旧题和普通投稿追加可选字段 */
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
    const cJSON *level = cJSON_GetObjectItemCaseSensitive(q, "difficulty");
    if (level && !cJSON_IsNull(level) && (!cJSON_IsNumber(level) ||
        level->valueint < 1 || level->valueint > 5 || level->valuedouble != level->valueint))
        return "难度必须为 1 至 5 的整数";
    const cJSON *tags = cJSON_GetObjectItemCaseSensitive(q, "tags");
    if (tags && !cJSON_IsArray(tags)) return "标签必须为数组";
    cJSON_ArrayForEach(point, tags)
        if (!cJSON_IsString(point) || !*point->valuestring) return "标签须为非空字符串";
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
    ",coalesce(" VALUE("version") ",'1')," VALUE("teacher_id") "," \
    VALUE("difficulty") "," VALUE("tags") SEED_COLUMN " FROM qdata "
#ifdef AQB_RELEASE
#define SEED_COLUMN ""
#else
#define SEED_COLUMN "," VALUE("seed_key")
#endif
#define ACTIVE " GROUP BY key_name HAVING coalesce(" VALUE("status") ",'active')='active'"

static cJSON *decode(sqlite3_stmt *st) {
    cJSON *q = cJSON_CreateObject();
    if (!q || !cJSON_AddNumberToObject(q, "id", sqlite3_column_int(st, 0)) ||
        !cJSON_AddStringToObject(q, "status", "active")) goto fail;
    for (int i = 0; i < 8; ++i) {
        const char *text = (const char *)sqlite3_column_text(st, i < 6 ? i + 1 : i + 3);
        if (i >= 6 && !text) continue;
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

/* 服务端首次初始化才写入 seed_key，公开写接口不接受该字段。
 * 不把管理员创建的普通题或仅仅编号相同的旧题误判为共享种子。 */
static int shared_seed(sqlite3_stmt *st) {
#ifdef AQB_RELEASE
    (void)st;
    return 0;
#else
    int id = sqlite3_column_int(st, 0);
    const char *key = (const char *)sqlite3_column_text(st, 11);
    return id >= 1 && id <= 5 && sqlite3_column_int(st, 8) == 1 &&
           key && !strncmp(key, "demo-", 5);
#endif
}

int question_read_access(sqlite3 *db, int id, cJSON **out, int *version, int *owner, int *shared) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, READ_QUESTION "WHERE key_name=CAST(? AS TEXT)" ACTIVE,
                           -1, &st, NULL) != SQLITE_OK) return 500;
    sqlite3_bind_int(st, 1, id);
    int rc = sqlite3_step(st);
    int status = rc == SQLITE_DONE ? 404 : 500;
    if (rc == SQLITE_ROW) {
        if (version) *version = sqlite3_column_int(st, 7);
        if (owner) *owner = sqlite3_column_int(st, 8);
        if (shared) *shared = shared_seed(st);
        *out = decode(st);
        if (*out) status = 200;
    }
    sqlite3_finalize(st);
    return status;
}

int question_read(sqlite3 *db, int id, cJSON **out, int *version, int *owner) {
    return question_read_access(db, id, out, version, owner, NULL);
}

/* 多值取交集。使用精确项比较，不对未转义的 JSON 或用户输入执行 LIKE。 */
static int contains_all(const cJSON *array, const char *list) {
    while (list && *list) {
        const char *comma = strchr(list, ',');
        size_t len = comma ? (size_t)(comma - list) : strlen(list);
        const cJSON *item;
        int found = 0;
        cJSON_ArrayForEach(item, array) {
            const char *s = cJSON_GetStringValue(item);
            if (s && strlen(s) == len && !memcmp(s, list, len)) {
                found = 1;
                break;
            }
        }
        if (!found) return 0;
        list = comma ? comma + 1 : NULL;
    }
    return 1;
}

int question_in_page(QuestionFilter *f, const cJSON *q) {
    if (!f) return 1;
    const char *type = str(q, "type"), *content = str(q, "content"), *analysis = str(q, "analysis");
    if (f->type && (!type || strcmp(type, f->type))) return 0;
    if (f->keyword && !(content && strstr(content, f->keyword)) &&
        !(analysis && strstr(analysis, f->keyword))) return 0;
    if (f->difficulty && cJSON_GetNumberValue(
        cJSON_GetObjectItemCaseSensitive(q, "difficulty")) != f->difficulty) return 0;
    if (!contains_all(cJSON_GetObjectItemCaseSensitive(q, "knowledge_points"), f->knowledge) ||
        !contains_all(cJSON_GetObjectItemCaseSensitive(q, "tags"), f->tags)) return 0;
    sqlite3_int64 start = (sqlite3_int64)(f->page - 1) * f->size;
    sqlite3_int64 index = f->total++;
    return index >= start && index < start + f->size;
}

int question_list_filtered(sqlite3 *db, cJSON *array, QuestionFilter *filter) {
    sqlite3_stmt *st = NULL;
    const char *sql = filter && filter->descending ?
        READ_QUESTION ACTIVE " ORDER BY CAST(key_name AS INTEGER) DESC" :
        READ_QUESTION ACTIVE " ORDER BY CAST(key_name AS INTEGER)";
    if (!array || sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return 500;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        cJSON *q = decode(st);
        if (q && !question_in_page(filter, q)) {
            cJSON_Delete(q);
            continue;
        }
        if (q && filter && filter->teacher_id &&
            !cJSON_AddBoolToObject(q, "can_edit",
                filter->teacher_id == sqlite3_column_int(st, 8) || shared_seed(st))) {
            cJSON_Delete(q);
            break;
        }
        if (!q || !cJSON_AddItemToArray(array, q)) {
            cJSON_Delete(q);
            break;
        }
    }
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 200 : 500;
}

int question_list(sqlite3 *db, cJSON *array) {
    return question_list_filtered(db, array, NULL);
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
    /* 改题建议沿用六字段协议。未提供的教师标签与难度保留原值。 */
    for (int i = 6; ok && i < 8; ++i) {
        if (!cJSON_GetObjectItemCaseSensitive(fields, names[i])) continue;
        sqlite3_reset(st);
        ok = sqlite3_bind_text(st, 2, names[i], -1, SQLITE_STATIC) == SQLITE_OK &&
             bind_field(st, 3, fields, i) && sqlite3_step(st) == SQLITE_DONE &&
             sqlite3_changes(db) == 1;
    }
    sqlite3_finalize(st);
    /* 编辑原题和通过修订投稿走同一写事务，同步移除旧版本的公开解答。 */
    if (ok && version > 1) {
        char key[32];
        snprintf(key, sizeof key, "%d", id);
        ok = kv_delete(db, "qdata", key, "ai_answer") == 0;
    }
    return ok ? 200 : 500;
}
