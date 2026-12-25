#define _POSIX_C_SOURCE 200809L

/*
 * E2 批量异步导出（docs/export.md §9，契约 v1.1）：作业状态机、认领与落盘。
 *
 * 设计约束（对齐 export.c 的纪律）：
 *   - 不接触 HTTP；错误语义由路由层映射为状态码；
 *   - 不向日志打印用户内容，只允许固定分类与 job_id/exam_id；
 *   - 作业元数据走 kv_store（"xport"/job_id/"job"），渲染复用 export_render；
 *   - 认领在 BEGIN IMMEDIATE 短事务内原子完成（契约 §9.3「轮询即推进」），
 *     并发轮询不会重复渲染同一卷；
 *   - 归属不符与「不存在/已过期」统一按 EXPORT_JOB_NOT_FOUND 返回（不泄露存在性）。
 */

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <sqlite3.h>
#include <openssl/rand.h>

#include "cJSON.h"
#include "exams.h"
#include "export.h"
#include "export_job.h"
#include "kv_store.h"

#define JOB_NAMESPACE "xport"
#define JOB_VALUE_NAME "job"

/* ── 错误码与 id 工具 ── */

const char *export_job_error_code(ExportJobError error) {
    switch (error) {
        case EXPORT_JOB_OK: return "EXPORT_JOB_OK";
        case EXPORT_JOB_NOT_FOUND: return "EXPORT_JOB_NOT_FOUND";
        case EXPORT_JOB_EXAM_NOT_FOUND: return "EXPORT_NOT_FOUND";
        case EXPORT_JOB_FORBIDDEN: return "EXPORT_FORBIDDEN";
        case EXPORT_JOB_ITEM_NOT_READY: return "EXPORT_ITEM_NOT_READY";
        case EXPORT_JOB_INVALID_REQUEST: return "EXPORT_INVALID_REQUEST";
        case EXPORT_JOB_STORE_FAILED: return "EXPORT_STORE_FAILED";
    }
    return "EXPORT_STORE_FAILED";
}

int export_job_id_valid(const char *job_id) {
    if (job_id == NULL || strlen(job_id) != EXPORT_JOB_ID_LEN) return 0;
    for (const char *p = job_id; *p != '\0'; p++) {
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return 0;
    }
    return 1;
}

void export_job_base_dir(const char *db_path, char *out, size_t out_sz) {
    if (out == NULL || out_sz == 0) return;
    if (db_path == NULL || db_path[0] == '\0') {
        snprintf(out, out_sz, ".");
        return;
    }
    const char *slash = strrchr(db_path, '/');
    const char *bs = strrchr(db_path, '\\');
    const char *sep = (slash != NULL && bs != NULL) ? (slash > bs ? slash : bs)
                    : (slash != NULL ? slash : bs);
    if (sep == NULL || sep == db_path) {
        snprintf(out, out_sz, ".");
        return;
    }
    size_t len = (size_t)(sep - db_path);
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, db_path, len);
    out[len] = '\0';
}

static int job_id_new(char *out) {
    unsigned char raw[EXPORT_JOB_ID_LEN / 2];
    if (RAND_bytes(raw, (int)sizeof raw) != 1) return -1;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof raw; i++) {
        out[i * 2] = hex[raw[i] >> 4];
        out[i * 2 + 1] = hex[raw[i] & 0x0F];
    }
    out[EXPORT_JOB_ID_LEN] = '\0';
    return 0;
}

/* ── 事务工具（认领与结果回写共用同一连接） ── */

static int txn_begin(sqlite3 *db) {
    return sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

static int txn_commit(sqlite3 *db) {
    return sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

static void txn_rollback(sqlite3 *db) {
    (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
}

/* ── 作业存取（对齐 export.c：区分「未找到」与「存储错误」） ── */

static long long json_ll(const cJSON *obj, const char *key) {
    const cJSON *item = (obj != NULL) ? cJSON_GetObjectItem(obj, key) : NULL;
    return cJSON_IsNumber(item) ? (long long)item->valuedouble : 0;
}

static const char *json_str_field(const cJSON *obj, const char *key) {
    const cJSON *item = (obj != NULL) ? cJSON_GetObjectItem(obj, key) : NULL;
    return (cJSON_IsString(item) && item->valuestring != NULL) ? item->valuestring : "";
}

/* 返回 0 找到（*out 为解析后的对象）；1 不存在；-1 存储错误。值损坏按不存在处理（不泄露）。 */
static int job_read(sqlite3 *db, const char *job_id, cJSON **out) {
    *out = NULL;
    if (kv_ensure_namespace(db, JOB_NAMESPACE) != 0) return -1;
    char *raw = kv_get(db, JOB_NAMESPACE, job_id, JOB_VALUE_NAME);
    if (raw != NULL) {
        cJSON *job = cJSON_ParseWithOpts(raw, NULL, 1);
        free(raw);
        if (!cJSON_IsObject(job)) {
            fprintf(stderr, "[export_job] corrupt_job (job=%.16s)\n", job_id);
            cJSON_Delete(job);
            return 1;
        }
        *out = job;
        return 0;
    }
    int count = 0;
    char **names = kv_list_value_names(db, JOB_NAMESPACE, job_id, &count);
    if (names == NULL) return -1;
    int found = 0;
    for (int i = 0; i < count; i++) {
        if (strcmp(names[i], JOB_VALUE_NAME) == 0) {
            found = 1;
            break;
        }
    }
    kv_free_str_array(names);
    return found ? -1 : 1;
}

static int job_store(sqlite3 *db, const char *job_id, const cJSON *job) {
    char *json = cJSON_PrintUnformatted(job);
    if (json == NULL) return -1;
    int rc = kv_set(db, JOB_NAMESPACE, job_id, JOB_VALUE_NAME, json);
    cJSON_free(json);
    return rc == 0 ? 0 : -1;
}

/* ── 归属与过期 ── */

static int job_owned(const cJSON *job, int user_id, const char *role) {
    if (role != NULL && strcmp(role, "admin") == 0) return 1;
    return json_ll(job, "created_by") == (long long)user_id;
}

static int job_expired(const cJSON *job, long long now) {
    return now >= json_ll(job, "expires_at");
}

/* ── 卷级判定（创建/认领/下载三处共用，规则与单卷 §3.3 一致） ── */

typedef enum {
    VERDICT_OK = 0,    /* 可导出（归属方豁免策略） */
    VERDICT_NOT_FOUND, /* 卷不存在或当前用户不可见 */
    VERDICT_FORBIDDEN, /* 非归属方被 allow_export=false 禁止 */
    VERDICT_ERROR      /* 存储错误 */
} Verdict;

/* allow_answers_out 非 NULL 且判定为 OK 时输出有效值：归属方恒 1；
 * 非归属方取当前策略（§3.3），供渲染层剥离 answers/analysis/ai（§8.2）。 */
static Verdict verdict_for(sqlite3 *db, int user_id, const char *role, int exam_id,
                           int *allow_answers_out) {
    if (allow_answers_out != NULL) *allow_answers_out = 1;
    int owner = 0;
    char status[16];
    ExamsError err = exams_meta_get(db, exam_id, &owner, status, sizeof status);
    if (err != EXAMS_OK) return VERDICT_NOT_FOUND;

    int admin = (role != NULL && strcmp(role, "admin") == 0);
    int privileged = admin ||
                     (role != NULL && strcmp(role, "teacher") == 0 && owner == user_id);
    int visible = privileged;
    if (!visible && role != NULL && strcmp(role, "student") == 0) {
        visible = (strcmp(status, "active") == 0);
    }
    if (!visible) return VERDICT_NOT_FOUND;

    if (!privileged) {
        int allow_export = 1;
        int allow_answers = 1;
        if (export_policy_get(db, exam_id, &allow_export, &allow_answers) != EXPORT_OK) {
            return VERDICT_ERROR;
        }
        if (allow_answers_out != NULL) *allow_answers_out = allow_answers;
        if (!allow_export) return VERDICT_FORBIDDEN;
    }
    return VERDICT_OK;
}

/* ── item 读写工具（内部形态统一携带全部状态字段） ── */

static void item_set_str(cJSON *item, const char *key, const char *value) {
    cJSON_DeleteItemFromObject(item, key);
    (void)cJSON_AddStringToObject(item, key, value != NULL ? value : "");
}

static void item_set_num(cJSON *item, const char *key, long long value) {
    cJSON_DeleteItemFromObject(item, key);
    (void)cJSON_AddNumberToObject(item, key, (double)value);
}

static void item_update(cJSON *item, const char *status, long long claimed_at,
                        const char *filename, long long bytes, const char *code) {
    item_set_str(item, "status", status);
    item_set_num(item, "claimed_at", claimed_at);
    item_set_str(item, "filename", filename);
    item_set_num(item, "bytes", bytes);
    item_set_str(item, "code", code);
}

static cJSON *item_find(cJSON *job, int exam_id) {
    cJSON *items = cJSON_GetObjectItem(job, "items");
    if (!cJSON_IsArray(items)) return NULL;
    int n = cJSON_GetArraySize(items);
    for (int i = 0; i < n; i++) {
        cJSON *item = cJSON_GetArrayItem(items, i);
        if (json_ll(item, "exam_id") == (long long)exam_id) return item;
    }
    return NULL;
}

/* ── 文件目录（base_dir/exports/{job_id}） ── */

static int job_dir_path(const char *base_dir, const char *job_id,
                        char *out, size_t out_sz) {
    const char *base = (base_dir != NULL) ? base_dir : ".";
    int written = snprintf(out, out_sz, "%s/exports/%s", base, job_id);
    return (written > 0 && (size_t)written < out_sz) ? 0 : -1;
}

static void remove_tree(const char *path) {
    DIR *dir = opendir(path);
    if (dir == NULL) {
        unlink(path);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[512];
        int written = snprintf(child, sizeof child, "%s/%s", path, ent->d_name);
        if (written <= 0 || (size_t)written >= sizeof child) continue;
        remove_tree(child);
    }
    closedir(dir);
    rmdir(path);
}

/* 惰性清理：删除元数据与文件目录；失败 fail-open（仅记脱敏日志，不影响响应）。 */
static void job_cleanup(sqlite3 *db, const char *job_id, const char *base_dir) {
    if (kv_delete_key(db, JOB_NAMESPACE, job_id) != 0) {
        fprintf(stderr, "[export_job] cleanup_kv_failed (job=%.16s)\n", job_id);
    }
    char dir[512];
    if (job_dir_path(base_dir, job_id, dir, sizeof dir) == 0) {
        remove_tree(dir);
    }
}

static int ensure_dir(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) return S_ISDIR(st.st_mode) ? 0 : -1;
    if (mkdir(path, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int file_write(const char *base_dir, const char *job_id, const char *filename,
                      const unsigned char *data, size_t len) {
    const char *base = (base_dir != NULL) ? base_dir : ".";
    char parent[512];
    char dir[560];
    char path[640];
    int written = snprintf(parent, sizeof parent, "%s/exports", base);
    if (written <= 0 || (size_t)written >= sizeof parent) return -1;
    written = snprintf(dir, sizeof dir, "%s/exports/%s", base, job_id);
    if (written <= 0 || (size_t)written >= sizeof dir) return -1;
    written = snprintf(path, sizeof path, "%s/%s", dir, filename);
    if (written <= 0 || (size_t)written >= sizeof path) return -1;
    if (ensure_dir(parent) != 0 || ensure_dir(dir) != 0) return -1;

    FILE *f = fopen(path, "wb");
    if (f == NULL) return -1;
    size_t written_bytes = fwrite(data, 1, len, f);
    int close_rc = fclose(f);
    if (written_bytes != len || close_rc != 0) {
        unlink(path);
        return -1;
    }
    return 0;
}

static int file_read(const char *base_dir, const char *job_id, const char *filename,
                     ExportBuffer *out) {
    const char *base = (base_dir != NULL) ? base_dir : ".";
    char path[640];
    int written = snprintf(path, sizeof path, "%s/exports/%s/%s", base, job_id, filename);
    if (written <= 0 || (size_t)written >= sizeof path) return -1;

    FILE *f = fopen(path, "rb");
    if (f == NULL) return -1;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    long size = ftell(f);
    if (size < 0 || (unsigned long)size > EXPORT_MAX_BYTES) {
        fclose(f);
        return -1;
    }
    rewind(f);
    unsigned char *data = malloc(size > 0 ? (size_t)size : 1);
    if (data == NULL) {
        fclose(f);
        return -1;
    }
    size_t got = fread(data, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(data);
        return -1;
    }
    out->data = data;
    out->len = (size_t)size;
    return 0;
}

/* ── 响应视图（不含 created_by；status 按契约 §9.2/§9.3 计算） ── */

static void job_public_status(const cJSON *job, char *out, size_t out_sz) {
    const cJSON *items = cJSON_GetObjectItem(job, "items");
    int n = cJSON_IsArray(items) ? cJSON_GetArraySize(items) : 0;
    int terminal = 1;
    int started = 0;
    for (int i = 0; i < n; i++) {
        const cJSON *item = cJSON_GetArrayItem(items, i);
        const char *st = json_str_field(item, "status");
        if (strcmp(st, "succeeded") == 0) {
            started = 1;
        } else if (strcmp(st, "failed") == 0 || strcmp(st, "not_found") == 0) {
            /* 终态 */
        } else {
            terminal = 0;
            if (strcmp(st, "running") == 0) started = 1;
            else if (json_ll(item, "claimed_at") > 0) started = 1;
        }
    }
    const char *status = terminal ? "completed" : (started ? "processing" : "pending");
    snprintf(out, out_sz, "%s", status);
}

static cJSON *job_view(const char *job_id, const cJSON *job) {
    cJSON *view = cJSON_CreateObject();
    if (view == NULL) return NULL;
    int ok = (cJSON_AddStringToObject(view, "job_id", job_id) != NULL);
    char status[24];
    job_public_status(job, status, sizeof status);
    ok = ok && cJSON_AddStringToObject(view, "status", status) != NULL;
    ok = ok && cJSON_AddStringToObject(view, "format", json_str_field(job, "format")) != NULL;
    ok = ok && cJSON_AddNumberToObject(view, "created_at",
                                        (double)json_ll(job, "created_at")) != NULL;
    ok = ok && cJSON_AddNumberToObject(view, "expires_at",
                                        (double)json_ll(job, "expires_at")) != NULL;

    if (ok) {
        cJSON *opts_copy = cJSON_Duplicate(cJSON_GetObjectItem(job, "options"), 1);
        if (opts_copy == NULL || cJSON_AddItemToObject(view, "options", opts_copy) == 0) {
            cJSON_Delete(opts_copy);
            ok = 0;
        }
    }
    if (ok) {
        cJSON *items = cJSON_AddArrayToObject(view, "items");
        ok = (items != NULL);
        const cJSON *src = cJSON_GetObjectItem(job, "items");
        int n = cJSON_IsArray(src) ? cJSON_GetArraySize(src) : 0;
        for (int i = 0; ok && i < n; i++) {
            const cJSON *s = cJSON_GetArrayItem(src, i);
            cJSON *d = cJSON_CreateObject();
            if (d == NULL) {
                ok = 0;
                break;
            }
            cJSON_AddItemToArray(items, d);
            ok = (cJSON_AddNumberToObject(d, "exam_id", (double)json_ll(s, "exam_id")) != NULL);
            ok = ok && cJSON_AddStringToObject(d, "status", json_str_field(s, "status")) != NULL;
            const char *st = json_str_field(s, "status");
            if (strcmp(st, "succeeded") == 0) {
                ok = ok && cJSON_AddStringToObject(d, "filename",
                                                    json_str_field(s, "filename")) != NULL;
                ok = ok && cJSON_AddNumberToObject(d, "bytes",
                                                    (double)json_ll(s, "bytes")) != NULL;
            } else if (strcmp(st, "failed") == 0) {
                ok = ok && cJSON_AddStringToObject(d, "code", json_str_field(s, "code")) != NULL;
            } else if (strcmp(st, "running") == 0) {
                ok = ok && cJSON_AddNumberToObject(d, "claimed_at",
                                                    (double)json_ll(s, "claimed_at")) != NULL;
            }
        }
    }
    if (!ok) {
        cJSON_Delete(view);
        return NULL;
    }
    return view;
}

/* ── 公开 API ── */

int export_job_create(sqlite3 *db, int user_id, const char *role,
                      const int *exam_ids, int count, const char *format,
                      const ExportOptions *options, const char *base_dir,
                      cJSON **out_job) {
    *out_job = NULL;
    (void)base_dir; /* 创建只写元数据，文件在认领渲染时落盘。 */
    if (db == NULL || exam_ids == NULL || format == NULL || options == NULL ||
        role == NULL) {
        return EXPORT_JOB_INVALID_REQUEST;
    }
    if (count < 1 || count > EXPORT_JOB_MAX_ITEMS) return EXPORT_JOB_INVALID_REQUEST;
    for (int i = 0; i < count; i++) {
        if (exam_ids[i] <= 0) return EXPORT_JOB_INVALID_REQUEST;
    }
    if (!export_format_supported(format)) return EXPORT_JOB_INVALID_REQUEST;

    char job_id[EXPORT_JOB_ID_LEN + 1];
    if (job_id_new(job_id) != 0) return EXPORT_JOB_STORE_FAILED;

    long long now = (long long)time(NULL);
    cJSON *job = cJSON_CreateObject();
    if (job == NULL) return EXPORT_JOB_STORE_FAILED;

    int ok = (cJSON_AddNumberToObject(job, "created_by", (double)user_id) != NULL);
    ok = ok && cJSON_AddStringToObject(job, "format", format) != NULL;
    cJSON *opts = ok ? cJSON_AddObjectToObject(job, "options") : NULL;
    ok = ok && opts != NULL;
    ok = ok && cJSON_AddBoolToObject(opts, "options", options->include_options ? 1 : 0) != NULL;
    ok = ok && cJSON_AddBoolToObject(opts, "answers", options->include_answers ? 1 : 0) != NULL;
    ok = ok && cJSON_AddBoolToObject(opts, "analysis", options->include_analysis ? 1 : 0) != NULL;
    ok = ok && cJSON_AddBoolToObject(opts, "ai", options->include_ai ? 1 : 0) != NULL;
    ok = ok && cJSON_AddNumberToObject(job, "created_at", (double)now) != NULL;
    ok = ok && cJSON_AddNumberToObject(job, "expires_at",
                                        (double)(now + EXPORT_JOB_TTL_SECONDS)) != NULL;
    cJSON *items = ok ? cJSON_AddArrayToObject(job, "items") : NULL;
    ok = ok && items != NULL;

    for (int i = 0; ok && i < count; i++) {
        Verdict v = verdict_for(db, user_id, role, exam_ids[i], NULL);
        if (v == VERDICT_ERROR) {
            ok = 0;
            break;
        }
        cJSON *item = cJSON_CreateObject();
        if (item == NULL) {
            ok = 0;
            break;
        }
        cJSON_AddItemToArray(items, item);
        /* exam_id 是 item 的身份字段，创建时一次性写入；item_update 只维护可变状态。 */
        ok = (cJSON_AddNumberToObject(item, "exam_id", (double)exam_ids[i]) != NULL);
        const char *status = "pending";
        const char *code = "";
        if (v == VERDICT_NOT_FOUND) {
            status = "not_found";
        } else if (v == VERDICT_FORBIDDEN) {
            status = "failed";
            code = "EXPORT_FORBIDDEN";
        }
        item_update(item, status, 0, NULL, 0, code);
        /* 存在性复核（OOM 兜底）：身份字段 + item_update 写入的全部状态字段。 */
        ok = ok && (cJSON_GetObjectItem(item, "exam_id") != NULL &&
              cJSON_GetObjectItem(item, "status") != NULL &&
              cJSON_GetObjectItem(item, "claimed_at") != NULL &&
              cJSON_GetObjectItem(item, "filename") != NULL &&
              cJSON_GetObjectItem(item, "bytes") != NULL &&
              cJSON_GetObjectItem(item, "code") != NULL);
    }

    int rc = EXPORT_JOB_STORE_FAILED;
    if (ok && job_store(db, job_id, job) == 0) {
        cJSON *view = job_view(job_id, job);
        if (view != NULL) {
            *out_job = view;
            rc = EXPORT_JOB_OK;
        }
    }
    cJSON_Delete(job);
    return rc;
}

/* 渲染结果回写（独立短事务：重读最新状态，避免覆盖并发修改）。 */
static int item_finish(sqlite3 *db, const char *job_id, int exam_id, const char *status,
                       const char *filename, long long bytes, const char *code) {
    if (txn_begin(db) != 0) return -1;
    cJSON *job = NULL;
    int rc = job_read(db, job_id, &job);
    if (rc != 0) {
        txn_rollback(db);
        return rc == 1 ? 0 : -1; /* 作业已被并发清理：结果作废，视为完成。 */
    }
    cJSON *item = item_find(job, exam_id);
    int stored = 0;
    if (item != NULL && strcmp(json_str_field(item, "status"), "running") == 0) {
        item_update(item, status, json_ll(item, "claimed_at"), filename, bytes, code);
        stored = job_store(db, job_id, job);
    } /* 其余情况（已被并发重渲染/终态）：保持现状，幂等。 */
    cJSON_Delete(job);
    if (stored != 0 || txn_commit(db) != 0) {
        txn_rollback(db);
        return -1;
    }
    return 0;
}

static ExportOptions job_options(const cJSON *job) {
    const cJSON *opts = cJSON_GetObjectItem(job, "options");
    ExportOptions options = {
        !cJSON_IsFalse(cJSON_GetObjectItem(opts, "options")),
        !cJSON_IsFalse(cJSON_GetObjectItem(opts, "answers")),
        !cJSON_IsFalse(cJSON_GetObjectItem(opts, "analysis")),
        cJSON_IsTrue(cJSON_GetObjectItem(opts, "ai"))
    };
    return options;
}

static ExportJobError job_render_item(sqlite3 *db, const char *job_id,
                                       const char *base_dir, const char *format,
                                       const ExportOptions *options, int exam_id) {
    cJSON *exam = NULL;
    ExamsError read_err = exams_get(db, exam_id, &exam);
    if (read_err != EXAMS_OK) {
        /* 认领复核已判可见，整卷读取失败（悬空引用等）：逐卷 failed，不阻断批次。 */
        const char *code = (read_err == EXAMS_NOT_FOUND) ? "EXPORT_NOT_FOUND"
                                                         : "EXPORT_STORE_FAILED";
        fprintf(stderr, "[export_job] render_read_failed (job=%.16s exam=%d)\n",
                job_id, exam_id);
        return item_finish(db, job_id, exam_id, "failed", NULL, 0, code) == 0
                   ? EXPORT_JOB_OK
                   : EXPORT_JOB_STORE_FAILED;
    }

    ExportBuffer buffer = { NULL, 0 };
    ExportError err = export_render(db, exam, format, options, &buffer);
    cJSON_Delete(exam);
    if (err != EXPORT_OK) {
        return item_finish(db, job_id, exam_id, "failed", NULL, 0,
                           export_error_code(err)) == 0
                   ? EXPORT_JOB_OK
                   : EXPORT_JOB_STORE_FAILED;
    }

    const char *ext = export_format_extension(format);
    char filename[48];
    snprintf(filename, sizeof filename, "exam-%d.%s", exam_id, ext != NULL ? ext : "bin");
    if (file_write(base_dir, job_id, filename, buffer.data, buffer.len) != 0) {
        fprintf(stderr, "[export_job] render_write_failed (job=%.16s exam=%d)\n",
                job_id, exam_id);
        export_buffer_free(&buffer);
        return item_finish(db, job_id, exam_id, "failed", NULL, 0,
                           "EXPORT_STORE_FAILED") == 0
                   ? EXPORT_JOB_OK
                   : EXPORT_JOB_STORE_FAILED;
    }
    long long bytes = (long long)buffer.len;
    export_buffer_free(&buffer);
    return item_finish(db, job_id, exam_id, "succeeded", filename, bytes, NULL) == 0
               ? EXPORT_JOB_OK
               : EXPORT_JOB_STORE_FAILED;
}

int export_job_get(sqlite3 *db, int user_id, const char *role,
                   const char *job_id, const char *base_dir, cJSON **out_job) {
    *out_job = NULL;
    if (db == NULL || !export_job_id_valid(job_id)) return EXPORT_JOB_NOT_FOUND;

    if (txn_begin(db) != 0) return EXPORT_JOB_STORE_FAILED;
    cJSON *job = NULL;
    int rc = job_read(db, job_id, &job);
    if (rc != 0) {
        txn_rollback(db);
        return rc == 1 ? EXPORT_JOB_NOT_FOUND : EXPORT_JOB_STORE_FAILED;
    }
    if (!job_owned(job, user_id, role)) {
        txn_rollback(db);
        cJSON_Delete(job);
        return EXPORT_JOB_NOT_FOUND;
    }
    long long now = (long long)time(NULL);
    if (job_expired(job, now)) {
        txn_rollback(db);
        cJSON_Delete(job);
        job_cleanup(db, job_id, base_dir);
        return EXPORT_JOB_NOT_FOUND;
    }

    char format[24];
    snprintf(format, sizeof format, "%s", json_str_field(job, "format"));
    ExportOptions options = job_options(job);

    cJSON *items = cJSON_GetObjectItem(job, "items");
    int n = cJSON_IsArray(items) ? cJSON_GetArraySize(items) : 0;
    int claimed[EXPORT_JOB_CLAIM_BATCH];
    int claimed_allow_answers[EXPORT_JOB_CLAIM_BATCH];
    int claimed_n = 0;
    int changed = 0;
    for (int i = 0; i < n; i++) {
        if (claimed_n >= EXPORT_JOB_CLAIM_BATCH) break;
        cJSON *item = cJSON_GetArrayItem(items, i);
        const char *st = json_str_field(item, "status");
        int claimable = (strcmp(st, "pending") == 0);
        if (!claimable && strcmp(st, "running") == 0 &&
            now - json_ll(item, "claimed_at") > EXPORT_JOB_CLAIM_TIMEOUT_SECONDS) {
            claimable = 1; /* 孤儿 running 回收（契约 §9.3，幂等覆盖旧文件）。 */
        }
        if (!claimable) continue;

        int exam_id = (int)json_ll(item, "exam_id");
        int effective_allow_answers = 1;
        Verdict v = verdict_for(db, user_id, role, exam_id, &effective_allow_answers);
        if (v == VERDICT_ERROR) {
            changed = -1;
            break;
        }
        if (v == VERDICT_NOT_FOUND) {
            item_update(item, "not_found", 0, NULL, 0, NULL);
            changed = 1;
        } else if (v == VERDICT_FORBIDDEN) {
            item_update(item, "failed", 0, NULL, 0, "EXPORT_FORBIDDEN");
            changed = 1;
        } else {
            item_update(item, "running", now, NULL, 0, NULL);
            claimed[claimed_n] = exam_id;
            claimed_allow_answers[claimed_n] = effective_allow_answers;
            claimed_n++;
            changed = 1;
        }
    }
    if (changed == -1) {
        txn_rollback(db);
        cJSON_Delete(job);
        return EXPORT_JOB_STORE_FAILED;
    }
    int stored = changed ? job_store(db, job_id, job) : 0;
    cJSON_Delete(job);
    if (stored != 0 || txn_commit(db) != 0) {
        txn_rollback(db);
        return EXPORT_JOB_STORE_FAILED;
    }

    /* 事务提交后逐卷渲染（不持数据库写锁）。非归属方且 allow_answers=false 的卷，
     * 答案/解析/AI 解答同策略静默剥离（契约 §3.3 / §8.2，与单卷导出一致）。 */
    for (int i = 0; i < claimed_n; i++) {
        ExportOptions item_options = options;
        if (!claimed_allow_answers[i]) {
            item_options.include_answers = 0;
            item_options.include_analysis = 0;
            item_options.include_ai = 0;
        }
        ExportJobError render_rc =
            job_render_item(db, job_id, base_dir, format, &item_options, claimed[i]);
        if (render_rc != EXPORT_JOB_OK) return render_rc;
    }

    cJSON *final_job = NULL;
    int final_rc = job_read(db, job_id, &final_job);
    if (final_rc != 0) {
        return final_rc == 1 ? EXPORT_JOB_NOT_FOUND : EXPORT_JOB_STORE_FAILED;
    }
    cJSON *view = job_view(job_id, final_job);
    cJSON_Delete(final_job);
    if (view == NULL) return EXPORT_JOB_STORE_FAILED;
    *out_job = view;
    return EXPORT_JOB_OK;
}

int export_job_retry(sqlite3 *db, int user_id, const char *role,
                     const char *job_id, const int *select_ids, int select_count,
                     const char *base_dir, cJSON **out_job) {
    *out_job = NULL;
    if (db == NULL || !export_job_id_valid(job_id)) return EXPORT_JOB_NOT_FOUND;

    if (txn_begin(db) != 0) return EXPORT_JOB_STORE_FAILED;
    cJSON *job = NULL;
    int rc = job_read(db, job_id, &job);
    if (rc != 0) {
        txn_rollback(db);
        return rc == 1 ? EXPORT_JOB_NOT_FOUND : EXPORT_JOB_STORE_FAILED;
    }
    if (!job_owned(job, user_id, role)) {
        txn_rollback(db);
        cJSON_Delete(job);
        return EXPORT_JOB_NOT_FOUND;
    }
    if (job_expired(job, (long long)time(NULL))) {
        txn_rollback(db);
        cJSON_Delete(job);
        job_cleanup(db, job_id, base_dir);
        return EXPORT_JOB_NOT_FOUND;
    }

    cJSON *items = cJSON_GetObjectItem(job, "items");
    int n = cJSON_IsArray(items) ? cJSON_GetArraySize(items) : 0;
    int changed = 0;
    for (int i = 0; i < n; i++) {
        cJSON *item = cJSON_GetArrayItem(items, i);
        if (strcmp(json_str_field(item, "status"), "failed") != 0) continue;
        int selected = (select_ids == NULL || select_count <= 0);
        for (int j = 0; !selected && j < select_count; j++) {
            if (select_ids[j] == (int)json_ll(item, "exam_id")) {
                selected = 1;
                break;
            }
        }
        if (!selected) continue; /* 不在交集中的 id 忽略（契约 §9.4）。 */
        item_update(item, "pending", 0, NULL, 0, NULL);
        changed = 1;
    }
    int stored = changed ? job_store(db, job_id, job) : 0;
    cJSON_Delete(job);
    if (stored != 0 || txn_commit(db) != 0) {
        txn_rollback(db);
        return EXPORT_JOB_STORE_FAILED;
    }

    cJSON *final_job = NULL;
    int final_rc = job_read(db, job_id, &final_job);
    if (final_rc != 0) {
        return final_rc == 1 ? EXPORT_JOB_NOT_FOUND : EXPORT_JOB_STORE_FAILED;
    }
    cJSON *view = job_view(job_id, final_job);
    cJSON_Delete(final_job);
    if (view == NULL) return EXPORT_JOB_STORE_FAILED;
    *out_job = view;
    return EXPORT_JOB_OK;
}

int export_job_download(sqlite3 *db, int user_id, const char *role,
                        const char *job_id, int exam_id, const char *base_dir,
                        ExportBuffer *out_file, char *out_format, size_t format_sz) {
    if (out_file != NULL) {
        out_file->data = NULL;
        out_file->len = 0;
    }
    if (out_format != NULL && format_sz > 0) out_format[0] = '\0';
    if (db == NULL || !export_job_id_valid(job_id) || exam_id <= 0) {
        return EXPORT_JOB_NOT_FOUND;
    }

    cJSON *job = NULL;
    int rc = job_read(db, job_id, &job);
    if (rc != 0) return rc == 1 ? EXPORT_JOB_NOT_FOUND : EXPORT_JOB_STORE_FAILED;
    if (!job_owned(job, user_id, role)) {
        cJSON_Delete(job);
        return EXPORT_JOB_NOT_FOUND;
    }
    if (job_expired(job, (long long)time(NULL))) {
        cJSON_Delete(job);
        job_cleanup(db, job_id, base_dir);
        return EXPORT_JOB_NOT_FOUND;
    }

    char format[24];
    snprintf(format, sizeof format, "%s", json_str_field(job, "format"));
    cJSON *item = item_find(job, exam_id);
    if (item == NULL) {
        cJSON_Delete(job);
        return EXPORT_JOB_EXAM_NOT_FOUND;
    }
    if (strcmp(json_str_field(item, "status"), "succeeded") != 0) {
        cJSON_Delete(job);
        return EXPORT_JOB_ITEM_NOT_READY;
    }

    /* 下载时卷级复核（验收标准 2）：撤权后不能再下载旧文件。 */
    int allow_answers = 0;
    Verdict v = verdict_for(db, user_id, role, exam_id, &allow_answers);
    if (v == VERDICT_NOT_FOUND) {
        cJSON_Delete(job);
        return EXPORT_JOB_EXAM_NOT_FOUND;
    }
    if (v == VERDICT_FORBIDDEN) {
        cJSON_Delete(job);
        return EXPORT_JOB_FORBIDDEN;
    }
    if (v == VERDICT_ERROR) {
        cJSON_Delete(job);
        return EXPORT_JOB_STORE_FAILED;
    }

    /* 文件名与期望值严格一致（防存储篡改/路径注入）；不一致按文件缺失处理。 */
    const char *ext = export_format_extension(format);
    char expected[48];
    snprintf(expected, sizeof expected, "exam-%d.%s", exam_id, ext != NULL ? ext : "bin");
    char filename[48];
    snprintf(filename, sizeof filename, "%s", json_str_field(item, "filename"));
    if (strcmp(filename, expected) != 0) {
        cJSON_Delete(job);
        return EXPORT_JOB_NOT_FOUND;
    }

    ExportBuffer buffer = { NULL, 0 };
    if (file_read(base_dir, job_id, filename, &buffer) != 0) {
        cJSON_Delete(job);
        return EXPORT_JOB_NOT_FOUND; /* 文件缺失/过期 → 404 EXPORT_JOB_NOT_FOUND。 */
    }
    ExportOptions options = job_options(job);
    cJSON_Delete(job);
    /* 旧作业可能含有已撤销或已替换的公开文本，或策略变化前的答案。
     * 四种格式均确定性渲染，按当前授权在内存复核，不重写已落盘文件。 */
    if (options.include_ai || (!allow_answers && (options.include_answers || options.include_analysis))) {
        if (!allow_answers) options.include_answers = options.include_analysis = options.include_ai = 0;
        cJSON *exam = NULL;
        ExportBuffer current = { NULL, 0 };
        int ok = exams_get(db, exam_id, &exam) == EXAMS_OK &&
                 export_render(db, exam, format, &options, &current) == EXPORT_OK;
        cJSON_Delete(exam);
        int same = ok && current.len == buffer.len && !memcmp(current.data, buffer.data, buffer.len);
        export_buffer_free(&current);
        if (!same) {
            export_buffer_free(&buffer);
            return ok ? EXPORT_JOB_FORBIDDEN : EXPORT_JOB_STORE_FAILED;
        }
    }
    if (out_format != NULL && format_sz > 0) snprintf(out_format, format_sz, "%s", format);
    if (out_file != NULL) {
        out_file->data = buffer.data;
        out_file->len = buffer.len;
    } else {
        export_buffer_free(&buffer);
    }
    return EXPORT_JOB_OK;
}
