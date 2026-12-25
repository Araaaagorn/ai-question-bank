#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "submissions.h"
#include "conversations.h"
#include "questions.h"
#include "question_import.h"
#include "exams.h"
#include "export.h"
#include "ids.h"
#include "kv_store.h"
#include "ai_platform.h"

typedef struct {
    sqlite3 *db;
    struct MHD_Connection *conn;
    const SessionInfo *user;
    const cJSON *body;
    cJSON *out;
    const char **code, **error;
    int legacy;                 /* 旧 /questions 协议按题号寻址 */
    int purge_id;
} Request;

static int fail(Request *r, int status, const char *code, const char *error) {
    *r->code = code;
    *r->error = error;
    return status;
}

static int invalid(Request *r) {
    return fail(r, 400, "INVALID_REQUEST", "请求字段或格式不正确");
}

static int missing(Request *r) {
    return r->legacy ? fail(r, 404, "QUESTION_NOT_FOUND", "question not found") :
                       fail(r, 404, "SUBMISSION_NOT_FOUND", "投稿不存在或不可见");
}

static int forbidden(Request *r) {
    return fail(r, 403, "FORBIDDEN", "没有执行此操作的权限");
}

static int conflict(Request *r) {
    return fail(r, 409, "SUBMISSION_ALREADY_REVIEWED", "投稿已处理或轮次已变化，请刷新");
}

static int stale(Request *r) {
    return fail(r, 409, "SUBMISSION_VERSION_CONFLICT", "原题版本已更新，请对照最新原题重新提交");
}

static int role(Request *r, const char *name) {
    return !strcmp(r->user->role, name);
}

static const cJSON *item(const cJSON *obj, const char *name) {
    return cJSON_GetObjectItemCaseSensitive(obj, name);
}

static const char *text(const cJSON *obj, const char *name) {
    return cJSON_GetStringValue(item(obj, name));
}

/* 缺省/空为 0，格式非法为 -1，避免 cJSON 的整数截断与饱和。 */
static int number(const cJSON *obj, const char *name) {
    const cJSON *v = item(obj, name);
    if (!v || cJSON_IsNull(v)) return 0;
    return cJSON_IsNumber(v) && v->valueint > 0 && v->valuedouble == v->valueint ? v->valueint : -1;
}

static int positive(const char *p, size_t len) {
    int n = 0;
    for (size_t i = 0; i < len; ++i) {
        int d = p[i] - '0';
        if (d < 0 || d > 9 || n > (INT_MAX - d) / 10) return -1;
        n = n * 10 + d;
    }
    return n > 0 ? n : -1;
}

static const char *query(Request *r, const char *key) {
    return MHD_lookup_connection_value(r->conn, MHD_GET_ARGUMENT_KIND, key);
}

static int param(Request *r, const char *key, int fallback) {
    const char *p = query(r, key);
    return p ? positive(p, strlen(p)) : fallback;
}

static int prepare(Request *r, sqlite3_stmt **st, const char *sql) {
    return sqlite3_prepare_v2(r->db, sql, -1, st, NULL) == SQLITE_OK;
}

static void bind_id(sqlite3_stmt *st, int index, int id) {
    if (id > 0) sqlite3_bind_int(st, index, id);
    else sqlite3_bind_null(st, index);
}

static int changed(sqlite3_stmt *st) {
    int ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(sqlite3_db_handle(st)) == 1;
    sqlite3_finalize(st);
    return ok;
}

static int attach(cJSON *dst, const char *name, cJSON *child) {
    if (child && (name ? cJSON_AddItemToObject(dst, name, child) : cJSON_AddItemToArray(dst, child)))
        return 1;
    cJSON_Delete(child);
    return 0;
}

static const char *column(sqlite3_stmt *st, int n) {
    return (const char *)sqlite3_column_text(st, n);
}

/* 只从用户表读取教师公开资料。主线旧账号无 status，按 A2 的约定视为 active。 */
#define USERS "SELECT i.value,i.key_name,coalesce(n.value,i.key_name),r.value," \
    "coalesce(p.allow_submission,1),coalesce(p.require_review,1) FROM users i " \
    "JOIN users r ON r.key_name=i.key_name AND r.value_name='role' " \
    "LEFT JOIN users n ON n.key_name=i.key_name AND n.value_name='name' " \
    "LEFT JOIN users a ON a.key_name=i.key_name AND a.value_name='status' " \
    "LEFT JOIN submission_policies p ON p.teacher_id=CAST(i.value AS INTEGER) " \
    "WHERE i.value_name='id' AND coalesce(a.value,'active')='active' " \
    "AND NOT EXISTS (SELECT 1 FROM users u WHERE u.value_name='id' AND u.value=i.value " \
    "AND u.key_name<>i.key_name) "

typedef struct { int allow, review, admin; } Policy;

static int policy_for(Request *r, int id, int original, Policy *policy) {
    sqlite3_stmt *st = NULL;
    if (!prepare(r, &st, USERS "AND i.value=CAST(? AS TEXT)")) return 500;
    sqlite3_bind_int(st, 1, id);
    int rc = sqlite3_step(st);
    int status = 409;
    if (rc == SQLITE_ROW) {
        int admin = original && !strcmp(column(st, 3), "admin");
        if (admin || !strcmp(column(st, 3), "teacher")) {
            *policy = (Policy){admin || sqlite3_column_int(st, 4), admin || sqlite3_column_int(st, 5), admin};
            status = 200;
        }
    } else if (rc != SQLITE_DONE) status = 500;
    sqlite3_finalize(st);
    if (status == 409) return fail(r, 409, "INVALID_TARGET_TEACHER", "目标教师不存在或不可用");
    return status;
}

static int add_policy(cJSON *obj, int allow, int review) {
    return cJSON_AddBoolToObject(obj, "allow_submission", allow) &&
           cJSON_AddBoolToObject(obj, "require_review", review);
}

static int teachers(Request *r) {
    if (!role(r, "student")) return forbidden(r);
    cJSON *arr = cJSON_AddArrayToObject(r->out, "teachers");
    sqlite3_stmt *st = NULL;
    if (!arr || !prepare(r, &st, USERS "AND r.value='teacher' ORDER BY CAST(i.value AS INTEGER)"))
        return 500;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        cJSON *obj = cJSON_CreateObject();
        if (!attach(arr, NULL, obj) || !cJSON_AddNumberToObject(obj, "id", sqlite3_column_int(st, 0)) ||
            !cJSON_AddStringToObject(obj, "username", column(st, 1)) ||
            !cJSON_AddStringToObject(obj, "display_name", column(st, 2)) ||
            !add_policy(obj, sqlite3_column_int(st, 4), sqlite3_column_int(st, 5))) break;
    }
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 200 : 500;
}

static int policy_route(Request *r, int put) {
    if (!role(r, "teacher")) return forbidden(r);
    Policy p;
    int status = policy_for(r, r->user->user_id, 0, &p);
    if (status != 200) return status;
    if (put) {
        const cJSON *allow = item(r->body, "allow_submission"), *review = item(r->body, "require_review");
        if (!cJSON_IsBool(allow) || !cJSON_IsBool(review) || cJSON_GetArraySize(r->body) != 2)
            return invalid(r);
        p.allow = cJSON_IsTrue(allow);
        p.review = cJSON_IsTrue(review);
        sqlite3_stmt *st = NULL;
        if (!prepare(r, &st, "INSERT INTO submission_policies(teacher_id,allow_submission,require_review)"
                             " VALUES(?,?,?) ON CONFLICT(teacher_id) DO UPDATE SET"
                             " allow_submission=excluded.allow_submission,require_review=excluded.require_review"))
            return 500;
        sqlite3_bind_int(st, 1, r->user->user_id);
        sqlite3_bind_int(st, 2, p.allow);
        sqlite3_bind_int(st, 3, p.review);
        if (!changed(st)) return 500;
    }
    return add_policy(r->out, p.allow, p.review) ? 200 : 500;
}

#define SUB_FIELDS "s.id,s.student_id,s.target_teacher_id,s.target_question_id,s.base_question_version," \
    "s.content,s.type,s.answer,s.analysis,s.options,s.knowledge_points,s.status,s.attempt,s.reviewer_id," \
    "s.review_comment,s.owner_teacher_id,s.approved_question_id,s.legacy_question_id,s.created_at,s.updated_at," \
    "(SELECT m.status FROM moderation_reviews m WHERE m.target_type='submission' AND m.target_id=s.id" \
    " AND m.attempt=s.attempt) AS moderation_status"

static cJSON *decode(sqlite3_stmt *st) {
    cJSON *row = cJSON_CreateObject();
    if (!row) return NULL;
    for (int i = 0; i < sqlite3_column_count(st); ++i) {
        const char *name = sqlite3_column_name(st, i);
        int type = sqlite3_column_type(st, i);
        cJSON *v;
        if (type == SQLITE_NULL) v = cJSON_CreateNull();
        else if (type == SQLITE_INTEGER) v = cJSON_CreateNumber((double)sqlite3_column_int64(st, i));
        else if (!strcmp(name, "options") || !strcmp(name, "knowledge_points") || !strcmp(name, "base_question"))
            v = cJSON_Parse(column(st, i));
        else v = cJSON_CreateString(column(st, i));
        if (!attach(row, name, v)) {
            cJSON_Delete(row);
            return NULL;
        }
    }
    return row;
}

static int lookup(Request *r, int id, int by_question, cJSON **out) {
    sqlite3_stmt *st = NULL;
    if (!prepare(r, &st, by_question ?
          "SELECT " SUB_FIELDS ",s.base_question FROM submissions s WHERE s.legacy_question_id=? AND s.status!='approved'" :
          "SELECT " SUB_FIELDS ",s.base_question FROM submissions s WHERE s.id=?")) return 500;
    sqlite3_bind_int(st, 1, id);
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) *out = decode(st);
    sqlite3_finalize(st);
    if (rc == SQLITE_DONE) return missing(r);
    if (!*out) return 500;
    int teacher = number(*out, "target_teacher_id");
    if (role(r, "admin") || (role(r, "teacher") && (!teacher || teacher == r->user->user_id)) ||
        number(*out, "student_id") == r->user->user_id) return 200;
    cJSON_Delete(*out);
    *out = NULL;
    return missing(r);
}

/* 旧接口只返回题目字段，题号为投稿时预留的 legacy_question_id。 */
static cJSON *as_question(const cJSON *row) {
    cJSON *q = question_fields(row);
    int active = !strcmp(text(row, "status"), "approved");
    if (!q || !cJSON_AddNumberToObject(q, "id", number(row, "legacy_question_id")) ||
        !cJSON_AddStringToObject(q, "status", active ? "active" : text(row, "status"))) {
        cJSON_Delete(q);
        return NULL;
    }
    return q;
}

static int respond(Request *r, int id) {
    cJSON *row = NULL;
    int status = lookup(r, id, 0, &row);
    if (status != 200) return status;
    if (r->legacy) {
        cJSON *q = as_question(row);
        cJSON_Delete(row);
        return attach(r->out, "question", q) ? 200 : 500;
    }
    return attach(r->out, "submission", row) ? 200 : 500;
}

/* 只在 /questions 显式请求筛选、排序或分页时扩展旧响应。 */
static int question_page_info(Request *r, const QuestionFilter *f) {
    if (!f) return 200;
    return cJSON_AddNumberToObject(r->out, "total", (double)f->total) &&
           cJSON_AddNumberToObject(r->out, "page", f->page) &&
           cJSON_AddNumberToObject(r->out, "page_size", f->size) ? 200 : 500;
}

static int listing(Request *r) {
    const char *state = query(r, "status");
    QuestionFilter settings = {0}, *filter_page = NULL;
    if (r->legacy) {
        int active = !state || !strcmp(state, "active");
        if (!active && role(r, "student")) return forbidden(r);
        const char *sort = query(r, "sort");
        settings.type = query(r, "type");
        settings.keyword = query(r, "keyword");
        settings.knowledge = query(r, "knowledge_point");
        settings.tags = query(r, "tags");
        settings.difficulty = param(r, "difficulty", 0);
        settings.teacher_id = role(r, "teacher") ? r->user->user_id : 0;
        settings.page = param(r, "page", 1);
        settings.size = param(r, "page_size", 20);
        if (settings.page < 1 || settings.size < 1 ||
            settings.difficulty < 0 || settings.difficulty > 5 ||
            (sort && strcmp(sort, "id") && strcmp(sort, "-id")) ||
            (settings.type && strcmp(settings.type, "single_choice") &&
             strcmp(settings.type, "short_answer"))) return invalid(r);
        settings.descending = sort && !strcmp(sort, "-id");
        if (settings.size > 100) settings.size = 100;
        if (sort || settings.type || settings.keyword || settings.knowledge || settings.tags ||
            settings.difficulty || query(r, "page") || query(r, "page_size")) filter_page = &settings;
        if (active) {
            cJSON *array = cJSON_AddArrayToObject(r->out, "questions");
            int status = question_list_filtered(r->db, array, filter_page);
            return status == 200 ? question_page_info(r, filter_page) : status;
        }
    }
    if (state && strcmp(state, "pending") && strcmp(state, "rejected") &&
        (r->legacy || strcmp(state, "approved"))) return invalid(r);
    int page = param(r, "page", 1), size = param(r, "page_size", 20);
    int student = param(r, "student_id", 0);
    if (page < 1 || size < 1 || (!r->legacy && size > 100) || student < 0) return invalid(r);
    if (role(r, "student")) student = r->user->user_id;

    /* 仅拼接固定 SQL 片段，过滤值一律绑定。count 与列表在同一只读快照。 */
    char filter[320];
    snprintf(filter, sizeof(filter), " FROM submissions s WHERE 1%s%s%s%s",
             state ? " AND s.status=?1" : "", student ? " AND s.student_id=?2" : "",
             role(r, "teacher") ? " AND (s.target_teacher_id IS NULL OR s.target_teacher_id=?3)" : "",
             r->legacy ? " AND s.legacy_question_id IS NOT NULL" : "");
    cJSON *arr = cJSON_AddArrayToObject(r->out, r->legacy ? "questions" : "submissions");
    if (!arr) return 500;
    for (int count = !r->legacy; count >= 0; --count) {
        char sql[1536];
        snprintf(sql, sizeof(sql), "SELECT %s%s%s", count ? "count(*)" : SUB_FIELDS, filter,
            count ? "" : !r->legacy ? " ORDER BY s.id DESC LIMIT ?4 OFFSET ?5" :
            settings.descending ? " ORDER BY s.legacy_question_id DESC" : " ORDER BY s.legacy_question_id");
        sqlite3_stmt *st = NULL;
        if (!prepare(r, &st, sql)) return 500;
        if (state) sqlite3_bind_text(st, 1, state, -1, SQLITE_STATIC);
        if (student) sqlite3_bind_int(st, 2, student);
        if (role(r, "teacher")) sqlite3_bind_int(st, 3, r->user->user_id);
        if (count) {
            int ok = sqlite3_step(st) == SQLITE_ROW &&
                     cJSON_AddNumberToObject(r->out, "total", sqlite3_column_int(st, 0)) &&
                     cJSON_AddNumberToObject(r->out, "page", page) &&
                     cJSON_AddNumberToObject(r->out, "page_size", size);
            sqlite3_finalize(st);
            if (!ok) return 500;
            continue;
        }
        if (!r->legacy) {
            sqlite3_bind_int(st, 4, size);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)(page - 1) * size);
        }
        int rc;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            cJSON *row = decode(st);
            if (row && r->legacy) {
                cJSON *q = as_question(row);
                cJSON_Delete(row);
                row = q;
                if (row && !question_in_page(filter_page, row)) {
                    cJSON_Delete(row);
                    continue;
                }
            }
            if (!attach(arr, NULL, row)) break;
        }
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE) return 500;
    }
    return question_page_info(r, filter_page);
}

/* 每次投稿均重读原题。已有管理员归属的种子题只走公共手审，绝不转移归属。 */
typedef struct {
    int teacher, target, version;
    Policy policy;
    cJSON *base;
} Destination;

static int destination(Request *r, const cJSON *old, Destination *dst) {
    int teacher = number(r->body, "target_teacher_id");
    int target = number(r->body, "target_question_id");
    int expected = number(r->body, "base_question_version");
    if (target < 0 || teacher < 0 || expected < 0 || (target && r->legacy)) return invalid(r);
    if (old) {
        if ((item(r->body, "target_question_id") && target != number(old, "target_question_id")) ||
            (item(r->body, "target_teacher_id") && teacher != number(old, "target_teacher_id")))
            return invalid(r);
        target = number(old, "target_question_id");
        teacher = number(old, "target_teacher_id");
    }
    dst->target = target;
    dst->policy = (Policy){1, 1, 0};
    if (target) {
        int owner = 0, shared = 0;
        int status = question_read_access(r->db, target, &dst->base, &dst->version, &owner, &shared);
        if (status == 404) return fail(r, 404, "QUESTION_NOT_FOUND", "原题不存在");
        if (status != 200) return status;
        if (expected && expected != dst->version) return stale(r);
        if (teacher && owner != teacher) return invalid(r);
        status = policy_for(r, owner, 1, &dst->policy);
        if (status != 200) return status;
        if (dst->policy.admin && !shared)
            return fail(r, 403, "SUBMISSION_CLOSED", "管理员维护的非演示题暂不接受修改建议");
        dst->teacher = dst->policy.admin ? 0 : owner;
        if (!cJSON_AddNumberToObject(dst->base, "version", dst->version)) return 500;
    } else {
        if (expected) return invalid(r);
        dst->teacher = teacher;
        if (teacher) {
            int status = policy_for(r, teacher, 0, &dst->policy);
            if (status != 200) return status;
        }
    }
    if (!dst->policy.allow) return fail(r, 403, "SUBMISSION_CLOSED", "该教师已关闭投稿");
    return 200;
}

static int save_draft(Request *r, const cJSON *old, const cJSON *fields,
                      const Destination *dst, int *id) {
    int legacy_id = 0;
    if (r->legacy && !old && id_next(r->db, "qdata", &legacy_id)) return 500;
    sqlite3_stmt *st = NULL;
    const char *sql = old ?
        "UPDATE submissions SET content=?1,type=?2,answer=?3,analysis=?4,options=?5,knowledge_points=?6,"
        " target_teacher_id=?7,base_question_version=?8,base_question=?9,attempt=attempt+1,"
        " status='pending',reviewer_id=NULL,review_comment=NULL,updated_at=strftime('%s','now')"
        " WHERE id=?10 AND student_id=?11 AND status='rejected' AND attempt=?12" :
        "INSERT INTO submissions(content,type,answer,analysis,options,knowledge_points,target_teacher_id,"
        " base_question_version,base_question,target_question_id,student_id,legacy_question_id)"
        " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12)";
    if (!prepare(r, &st, sql)) return 500;
    char *base = dst->base ? cJSON_PrintUnformatted(dst->base) : NULL;
    if ((dst->base && !base) || sqlite3_bind_text(st, 9, base, -1, cJSON_free) != SQLITE_OK ||
        !question_bind(st, fields)) {
        sqlite3_finalize(st);
        return 500;
    }
    bind_id(st, 7, dst->teacher);
    bind_id(st, 8, dst->version);
    bind_id(st, 10, old ? number(old, "id") : dst->target);
    sqlite3_bind_int(st, 11, r->user->user_id);
    bind_id(st, 12, old ? number(old, "attempt") : legacy_id);
    if (!changed(st)) return 500;
    sqlite3_int64 rowid = old ? number(old, "id") : sqlite3_last_insert_rowid(r->db);
    if (rowid <= 0 || rowid > INT_MAX) return 500;
    *id = (int)rowid;
    return 200;
}

/* 版本比较、保留原归属和写入与审核结论同属一个 BEGIN IMMEDIATE。 */
static int publish(Request *r, const cJSON *row, const cJSON *fields, int reviewer,
                   int *qid, int *owner) {
    int target = number(row, "target_question_id");
    int teacher = number(row, "target_teacher_id");
    if (target) {
        cJSON *base = NULL;
        int current = 0, original = 0, shared = 0;
        int status = question_read_access(r->db, target, &base, &current, &original, &shared);
        cJSON_Delete(base);
        if (status == 404) return fail(r, 404, "QUESTION_NOT_FOUND", "原题不存在");
        if (status != 200) return status;
        if (current != number(row, "base_question_version") || current < 1 || current == INT_MAX)
            return stale(r);
        Policy p;
        status = policy_for(r, original, 1, &p);
        if (status != 200) return status;
        if (p.admin && !shared) return forbidden(r);
        if ((p.admin ? 0 : original) != teacher || (!reviewer && p.admin)) return stale(r);
        *qid = target;
        return question_write(r->db, target, fields, current + 1, 0, 0, 0);
    }
    *owner = reviewer ? reviewer : teacher;
    if (!*owner || (teacher && *owner != teacher)) return forbidden(r);
    *qid = number(row, "legacy_question_id");
    if (!*qid && id_next(r->db, "qdata", qid)) return 500;
    return question_write(r->db, *qid, fields, 1, *owner, number(row, "student_id"), reviewer);
}

/* C5：审核结果通知。与投稿状态更新在同一事务内，落库即代表"结果已产生"；
 * 去重键为 submission:<id>:<attempt>，同一轮重复审核/重放不会重复投递。 */
static void notify_review(sqlite3 *db, int student, int submission, int attempt,
                          int approve, int approved_question, const char *comment) {
    if (student <= 0) return;
    char key[64], title[64], content[512];
    snprintf(key, sizeof(key), "submission:%d:%d", submission, attempt);
    snprintf(title, sizeof(title), "%s", approve ? "投稿已通过审核" : "投稿未通过审核");
    if (approve && approved_question > 0)
        snprintf(content, sizeof(content), "投稿 #%d 已发布为题目 #%d。%s", submission,
                 approved_question, comment != NULL ? comment : "");
    else
        snprintf(content, sizeof(content), "投稿 #%d 未通过审核。%s", submission,
                 comment != NULL ? comment : "");
    if (notifications_create(db, student, "submission_review", key, title, content,
                             "/#submissions") != 0)
        fprintf(stderr, "[submissions] notify_failed\n");
}

static int conclude(Request *r, const cJSON *row, const cJSON *fields,
                    int approve, int reviewer, const char *comment) {
    if (strcmp(text(row, "status"), "pending")) return conflict(r);
    const char *moderation = text(row, "moderation_status");
    if (moderation && !strcmp(moderation, "rejected")) return conflict(r);
    if (moderation && strcmp(moderation, "approved"))
        return fail(r, 409, "MODERATION_PENDING", "正在等待本轮内容复核");
    int qid = 0, owner = 0;
    if (approve) {
        int status = publish(r, row, fields, reviewer, &qid, &owner);
        if (status != 200) return status;
    }
    sqlite3_stmt *st = NULL;
    if (!prepare(r, &st,
        "UPDATE submissions SET content=?1,type=?2,answer=?3,analysis=?4,options=?5,knowledge_points=?6,"
        " status=?7,reviewer_id=?8,review_comment=?9,approved_question_id=?10,owner_teacher_id=?11,"
        " updated_at=strftime('%s','now') WHERE id=?12 AND attempt=?13 AND status='pending'")) return 500;
    if (!question_bind(st, fields)) {
        sqlite3_finalize(st);
        return 500;
    }
    sqlite3_bind_text(st, 7, approve ? "approved" : "rejected", -1, SQLITE_STATIC);
    bind_id(st, 8, reviewer);
    sqlite3_bind_text(st, 9, comment, -1, SQLITE_STATIC);
    bind_id(st, 10, qid);
    bind_id(st, 11, owner);
    sqlite3_bind_int(st, 12, number(row, "id"));
    sqlite3_bind_int(st, 13, number(row, "attempt"));
    if (!changed(st)) return 500;
    if (!prepare(r, &st, "INSERT INTO submission_events(submission_id,attempt,status,student_id,"
                    " reviewer_id,approved_question_id) SELECT id,attempt,status,student_id,reviewer_id,"
                    " approved_question_id FROM submissions WHERE id=?")) return 500;
    sqlite3_bind_int(st, 1, number(row, "id"));
    if (!changed(st)) return 500;
    notify_review(r->db, number(row, "student_id"), number(row, "id"), number(row, "attempt"),
                  approve, qid, comment);
    return 200;
}

static int submit(Request *r, const cJSON *old) {
    if (!role(r, "student")) return forbidden(r);
    if (old && number(old, "student_id") != r->user->user_id) return missing(r);
    if (old && strcmp(text(old, "status"), "rejected"))
        return fail(r, 409, "SUBMISSION_NOT_EDITABLE", "仅已驳回的投稿可修改重提");
    if (item(r->body, "status") || item(r->body, "student_id") || item(r->body, "reviewer_id") ||
        item(r->body, "owner_teacher_id") || item(r->body, "moderation_status") ||
        item(r->body, "approved_question_id") || (!old && item(r->body, "attempt"))) return invalid(r);
    cJSON *fields = NULL;
    int status = question_prepare(r->body, old, &fields, r->error);
    if (status != 200) return status;
    Destination dst = {0};
    int id = 0;
    status = destination(r, old, &dst);
    cJSON *check=cJSON_Duplicate(r->body,1),*safety=NULL;
    if (check) {
        cJSON_DeleteItemFromObjectCaseSensitive(check,"_actor");
        cJSON_DeleteItemFromObjectCaseSensitive(check,"_attempt");
        cJSON_AddNumberToObject(check,"_actor",r->user->user_id);
        cJSON_AddNumberToObject(check,"_attempt",old ? number(old,"attempt")+1 : 1);
        if (old && !item(check,"target_question_id")) cJSON_AddNumberToObject(check,"target_question_id",number(old,"target_question_id"));
    }
    if (status==200) status=check ? ai_submission_check(r->db,dst.teacher,fields,check,&safety,r->code) : 500;
    cJSON_Delete(check);
    if (status!=200) {
        if (safety) attach(r->out,"safety",safety);
        cJSON_Delete(dst.base); cJSON_Delete(fields);
        if (status==299) return 299;
        return status;
    }
    if (status == 200) status = save_draft(r, old, fields, &dst, &id);
    if (status==200 && ai_submission_mark(r->db,id,old ? number(old,"attempt")+1 : 1,fields,safety)) status=500;
    cJSON_Delete(safety);
    cJSON_Delete(dst.base);
    cJSON_Delete(fields);
    if (status != 200) return status;
    /* M5 可在首次插入或 attempt 递增时标记该轮。任何复核记录都强制转人工。
     * 无复核且教师开启自动通过时，整个事务只对外暴露 approved。 */
    if (dst.teacher && !dst.policy.review) {
        cJSON *row = NULL;
        status = lookup(r, id, 0, &row);
        if (status == 200 && cJSON_IsNull(item(row, "moderation_status")))
            status = conclude(r, row, row, 1, 0, NULL);
        cJSON_Delete(row);
        if (status != 200) return status;
    }
    status = respond(r, id);
    return status == 200 && !old ? 201 : status;
}

static int review(Request *r, const cJSON *row) {
    if (!role(r, "teacher")) return forbidden(r);
    int target = number(row, "target_teacher_id");
    if (target && target != r->user->user_id) return missing(r);
    if (number(row, "student_id") == r->user->user_id) return forbidden(r);
    if (strcmp(text(row, "status"), "pending")) return conflict(r);
    const char *action = text(r->body, "action"), *comment = text(r->body, "comment");
    const cJSON *edit = item(r->body, "question");
    if (!action || (strcmp(action, "approve") && strcmp(action, "reject")) ||
        (item(r->body, "comment") && !comment) || (edit && strcmp(action, "approve")) ||
        item(r->body, "owner_teacher_id")) return invalid(r);
    int length = 0, nonblank = 0;
    for (const unsigned char *p = (const unsigned char *)comment; p && *p; ++p) {
        if (!isspace(*p)) nonblank = 1;
        if ((*p & 0xc0) != 0x80 && ++length > 1000) return invalid(r);
    }
    if (!r->legacy && !strcmp(action, "reject") && !nonblank)
        return fail(r, 400, "INVALID_REQUEST", "请填写驳回原因");
    Policy p;
    int status = policy_for(r, r->user->user_id, 0, &p);
    if (status != 200) return status;
    cJSON *fields = NULL;
    if (edit) {
        /* 旧内容的复核通过不能授权修改后的内容入库。 */
        if (text(row, "moderation_status"))
            return fail(r, 409, "MODERATION_PENDING", "本轮涉及内容复核，修改请驳回重提");
        status = question_prepare(edit, row, &fields, r->error);
        if (status != 200) return status;
    }
    status = conclude(r, row, fields ? fields : row, !strcmp(action, "approve"),
                      r->user->user_id, comment);
    cJSON_Delete(fields);
    return status == 200 ? respond(r, number(row, "id")) : status;
}

static int withdraw(Request *r, const cJSON *row) {
    if (!r->legacy && number(row, "student_id") != r->user->user_id) return missing(r);
    const char *expected = query(r, "status");
    if (expected && strcmp(expected, "pending") && strcmp(expected, "rejected")) return invalid(r);
    if (expected && strcmp(expected, text(row, "status"))) return conflict(r);
    if (!strcmp(text(row, "status"), "approved")) return conflict(r);
    sqlite3_stmt *st = NULL;
    if (!prepare(r, &st, "DELETE FROM submissions WHERE id=? AND attempt=? AND status IN ('pending','rejected')"))
        return 500;
    sqlite3_bind_int(st, 1, number(row, "id"));
    sqlite3_bind_int(st, 2, number(row, "attempt"));
    if (!changed(st)) return 500;
    return cJSON_AddStringToObject(r->out, "status", "ok") ? 200 : 500;
}

/* 兼容旧教师先 PUT 待审题再审核的流程。新页面用 review.question 一步修改通过。 */
static int legacy_edit(Request *r, const cJSON *row) {
    if (!role(r, "teacher")) return forbidden(r);
    if (strcmp(text(row, "status"), "pending")) return conflict(r);
    if (text(row, "moderation_status"))
        return fail(r, 409, "MODERATION_PENDING", "本轮涉及内容复核，修改请驳回重提");
    cJSON *fields = NULL;
    int status = question_prepare(r->body, row, &fields, r->error);
    if (status != 200) return status;
    sqlite3_stmt *st = NULL;
    int ok = prepare(r, &st, "UPDATE submissions SET attempt=attempt+1,content=?1,type=?2,answer=?3,analysis=?4,options=?5,"
                    " knowledge_points=?6,updated_at=strftime('%s','now') WHERE id=?7 AND status='pending'")
             && question_bind(st, fields);
    cJSON_Delete(fields);
    if (!ok) {
        sqlite3_finalize(st);
        return 500;
    }
    sqlite3_bind_int(st, 7, number(row, "id"));
    return changed(st) ? respond(r, number(row, "id")) : 500;
}

static int direct_write(Request *r, int id, const cJSON *base, int version) {
    int expected = number(r->body, "version");
    if (expected < 0) return invalid(r);
    if (base && (version <= 0 || version == INT_MAX || (expected && expected != version))) return stale(r);
    cJSON *fields = NULL;
    int status = question_prepare(r->body, base, &fields, r->error);
    if (status != 200) return status;
    if (!id && id_next(r->db, "qdata", &id)) status = 500;
    if (status == 200) status = question_write(r->db, id, fields, version + 1,
                                             r->user->user_id, r->user->user_id, 0);
    cJSON_Delete(fields);
    if (status != 200) return status;
    cJSON *q = NULL;
    if (question_read(r->db, id, &q, NULL, NULL) != 200 || !attach(r->out, "question", q)) return 500;
    return base ? 200 : 201;
}

static int active_question(Request *r, int id, const char *method, int is_review) {
    cJSON *q = NULL;
    int version = 0, owner = 0, shared = 0;
    int status = question_read_access(r->db, id, &q, &version, &owner, &shared);
    if (status != 200) return status;
    if (is_review) status = conflict(r);
    else if (!strcmp(method, "GET")) {
        const char *include = query(r, "include_version");
        if (include && !strcmp(include, "1") && !cJSON_AddNumberToObject(q, "version", version)) {
            cJSON_Delete(q);
            return 500;
        }
        return attach(r->out, "question", q) ? 200 : 500;
    } else if (!role(r, "admin") && (!role(r, "teacher") ||
               (owner != r->user->user_id && !shared))) {
        status = forbidden(r);
    } else if (!strcmp(method, "PUT")) {
        status = direct_write(r, id, q, version);
    } else {
        char key[32];
        snprintf(key, sizeof(key), "%d", id);
        if (kv_delete_key(r->db, "qdata", key) || !cJSON_AddStringToObject(r->out, "status", "ok"))
            status = 500;
        else r->purge_id = id;
    }
    cJSON_Delete(q);
    return status;
}

/* POST /api/v1/questions/import：结构化文本批量导入（TEA-10）。
 * 逐题复用 question_prepare 校验；写入与直接建题同规则（归属导入者、version=1）。
 * dry_run 只解析校验不写库。单题失败隔离，存储失败整批回滚（外层事务）。 */
static int import_questions(Request *r) {
    if (!role(r, "teacher") && !role(r, "admin")) return forbidden(r);
    const cJSON *fmt = item(r->body, "format"), *txt = item(r->body, "text");
    const cJSON *dry = item(r->body, "dry_run");
    for (const cJSON *f = r->body ? r->body->child : NULL; f; f = f->next)
        if (strcmp(f->string, "format") && strcmp(f->string, "text") &&
            strcmp(f->string, "dry_run"))
            return invalid(r);
    if (!fmt || !cJSON_IsString(fmt) || !txt || !cJSON_IsString(txt) ||
        (dry && !cJSON_IsBool(dry)))
        return invalid(r);

    const char *problem = NULL;
    cJSON *parsed = question_import_parse(fmt->valuestring, txt->valuestring, &problem);
    if (!parsed) return fail(r, 400, "INVALID_REQUEST", problem);
    int dry_run = dry && cJSON_IsTrue(dry);

    cJSON *results = cJSON_AddArrayToObject(r->out, "results");
    if (!results || (dry_run && !cJSON_AddBoolToObject(r->out, "dry_run", 1))) {
        cJSON_Delete(parsed);
        return 500;
    }
    int imported = 0, failed = 0, index = 0;
    const cJSON *q;
    cJSON_ArrayForEach(q, parsed) {
        index++;
        cJSON *entry = cJSON_CreateObject();
        if (!entry || !attach(results, NULL, entry) ||
            !cJSON_AddNumberToObject(entry, "index", index)) {
            cJSON_Delete(parsed);
            return 500;
        }
        cJSON *fields = NULL;
        const char *reason = NULL;
        if (question_prepare(q, NULL, &fields, &reason) != 200) {
            failed++;
            if (!cJSON_AddStringToObject(entry, "status", "error") ||
                !cJSON_AddStringToObject(entry, "reason", reason ? reason : "字段校验失败")) {
                cJSON_Delete(parsed);
                return 500;
            }
            continue;
        }
        imported++;
        if (dry_run) {      /* 预览：回显解析后的题目字段，不分配题号不写库 */
            if (!cJSON_AddStringToObject(entry, "status", "ok") ||
                !attach(entry, "question", fields)) {
                cJSON_Delete(parsed);
                return 500;
            }
            continue;
        }
        int qid = 0;
        if (id_next(r->db, "qdata", &qid) ||
            question_write(r->db, qid, fields, 1, r->user->user_id, r->user->user_id, 0) != 200) {
            cJSON_Delete(fields);
            cJSON_Delete(parsed);
            return 500;
        }
        cJSON_Delete(fields);
        if (!cJSON_AddStringToObject(entry, "status", "ok") ||
            !cJSON_AddNumberToObject(entry, "question_id", qid)) {
            cJSON_Delete(parsed);
            return 500;
        }
    }
    cJSON_Delete(parsed);
    if (!cJSON_AddNumberToObject(r->out, "imported", imported) ||
        !cJSON_AddNumberToObject(r->out, "failed", failed))
        return 500;
    return dry_run ? 200 : 201;
}

/* 导出用独立的教师审核稿。写入方没有读取会话或模型工单的能力。
 * 公开副本与修订计数在同一写事务中更新，撤销保留计数以防旧页面重放。 */
static int save_ai_answer(Request *r, int id, int version, int revision, const char *answer) {
    char key[32], counter[32], publisher[32];
    snprintf(key, sizeof key, "%d", id);
    snprintf(counter, sizeof counter, "%d", revision);
    if (kv_set(r->db, "qdata", key, "ai_answer_revision", counter)) return 500;
    if (!answer) return kv_delete(r->db, "qdata", key, "ai_answer") ? 500 : 200;

    snprintf(publisher, sizeof publisher, "teacher:%d", r->user->user_id);
    cJSON *obj = cJSON_CreateObject();
    int ok = obj && cJSON_AddStringToObject(obj, "answer", answer) &&
             cJSON_AddStringToObject(obj, "publisher", publisher) &&
             cJSON_AddNumberToObject(obj, "version", revision) &&
             cJSON_AddNumberToObject(obj, "question_version", version);
    char *json = ok ? cJSON_PrintUnformatted(obj) : NULL;
    cJSON_Delete(obj);
    ok = json && !kv_set(r->db, "qdata", key, "ai_answer", json);
    cJSON_free(json);
    return ok ? 200 : 500;
}

static int ai_answer_route(Request *r, int id, int put, int del) {
    if (!role(r, "teacher")) return forbidden(r);
    cJSON *q = NULL;
    int version = 0, owner = 0, revision = 0;
    int status = question_read(r->db, id, &q, &version, &owner);
    cJSON_Delete(q);
    if (status != 200) return status == 404 ? missing(r) : status;
    if (owner != r->user->user_id) return forbidden(r);

    char *current = NULL;
    if (export_ai_answer(r->db, id, &current, &revision) < 0) return 500;
    const char *answer = current;
    if (put || del) {
        free(current);
        answer = put ? text(r->body, "answer") : NULL;
        int expected = del ? param(r, "question_version", 0) : number(r->body, "question_version");
        int previous = del ? param(r, "revision", -1) : number(r->body, "revision");
        const cJSON *rev = item(r->body, "revision");
        /* 四项必填且只能出现一次，禁止传发布人、会话 ID 等额外字段。 */
        if (put && (cJSON_GetArraySize(r->body) != 4 || !cJSON_IsTrue(item(r->body, "confirm")) ||
                    !cJSON_IsNumber(rev) || !answer || !answer[strspn(answer, " \r\n\t")] ||
                    strlen(answer) > 32768)) return invalid(r);
        if (put && rev->valuedouble == 0) previous = 0;
        if (expected < 1 || previous < 0) return invalid(r);
        if (expected != version || previous != revision || revision == INT_MAX)
            return fail(r, 409, "AI_ANSWER_CONFLICT", "原题或授权已更新，请刷新后重新核对");
        status = save_ai_answer(r, id, version, ++revision, answer);
        if (status != 200) return status;
    }
    int ok = cJSON_AddNumberToObject(r->out, "question_version", version) &&
             cJSON_AddNumberToObject(r->out, "revision", revision) &&
             cJSON_AddBoolToObject(r->out, "published", answer != NULL) &&
             cJSON_AddStringToObject(r->out, "answer", answer ? answer : "");
    if (!put && !del) free(current);
    return ok ? 200 : 500;
}

static int dispatch(Request *r, const char *url, const char *method) {
    int get = !strcmp(method, "GET"), post = !strcmp(method, "POST");
    int put = !strcmp(method, "PUT"), del = !strcmp(method, "DELETE");
    if (!strcmp(url, "/api/v1/teacher/submission-policy"))
        return get || put ? policy_route(r, put) : 405;
    if (!strcmp(url, "/api/v1/submission-teachers")) return get ? teachers(r) : 405;
    const char *suffix = url + strlen(r->legacy ? "/api/v1/questions" : "/api/v1/submissions");
    if (r->legacy && !strcmp(suffix, "/import"))    /* 题号前拦截：import 不是数字 id */
        return post ? import_questions(r) : 405;
    if (r->legacy && (put || del) && role(r, "student")) return forbidden(r);
    if (!*suffix) {
        if (get) return listing(r);
        if (!post) return 405;
        if (r->legacy && !role(r, "student")) return direct_write(r, 0, NULL, 0);
        return submit(r, NULL);
    }
    const char *p = suffix + 1, *end = strchr(p, '/');
    int is_review = end && !strcmp(end, "/review");
    if (post && is_review && !role(r, "teacher")) return forbidden(r);
    int id = positive(p, end ? (size_t)(end - p) : strlen(p));
    if (r->legacy && id > 0 && end && !strcmp(end, "/ai-answer"))
        return get || put || del ? ai_answer_route(r, id, put, del) : 405;
    if (id < 1 || (end && !is_review)) return missing(r);
    if (post != is_review || !(get || post || put || del)) return 405;
    if (r->legacy) {
        int status = active_question(r, id, method, is_review);
        if (status != 404) return status;
    }
    cJSON *row = NULL;
    int status = lookup(r, id, r->legacy, &row);
    if (status != 200) return status;
    int attempt = del ? param(r, "attempt", 0) : number(r->body, "attempt");
    if (attempt < 0) status = invalid(r);
    else if (attempt && number(row, "attempt") != attempt) status = conflict(r);
    else if (get) {
        if (!r->legacy) return attach(r->out, "submission", row) ? 200 : 500;
        status = attach(r->out, "question", as_question(row)) ? 200 : 500;
    } else if (is_review) status = review(r, row);
    else if (del) status = withdraw(r, row);
    else if (r->legacy) status = legacy_edit(r, row);
    else status = submit(r, row);
    cJSON_Delete(row);
    return status;
}

int submissions_handle(sqlite3 *db, struct MHD_Connection *conn, const SessionInfo *user,
                       const char *url, const char *method, const cJSON *body,
                       cJSON *output, const char **code, const char **error) {
    Request r = {db, conn, user, body, output, code, error,
                 !strncmp(url, "/api/v1/questions", strlen("/api/v1/questions")), 0};
    int read = !strcmp(method, "GET");
    int rc = sqlite3_exec(db, read ? "BEGIN" : "BEGIN IMMEDIATE", NULL, NULL, NULL);
    if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED)
        return fail(&r, 503, "STORE_BUSY", "数据库繁忙，请稍后重试");
    if (rc != SQLITE_OK) return 500;
    /* 在排队获取写锁期间，会话可能已被另一进程撤销。 */
    int status;
    const char *auth = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
    SessionInfo current;
    if (!read && (session_lookup(db, extract_bearer_token(auth), &current) ||
                  current.user_id != user->user_id || strcmp(current.role, user->role)))
        status = fail(&r, 401, "UNAUTHORIZED", "登录状态已变更，请重新登录");
    else status = dispatch(&r, url, method);
    if (status < 400 && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) status = 500;
    if (status >= 400) {
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return status;
    }
    if (status==299) { *code="DUPLICATE_WARNING"; *error="发现相似题目，请确认后继续"; return 409; }
    /* 沿用试卷侧最终一致清理，不能在投稿写事务内嵌套试卷事务。 */
    if (r.purge_id && exams_purge_question(db, r.purge_id) != EXAMS_OK)
        fprintf(stderr, "[exams] purge_question_failed (question_id=%d)\n", r.purge_id);
    return status;
}
