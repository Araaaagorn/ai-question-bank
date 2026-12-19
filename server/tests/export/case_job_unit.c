/*
 * export_job 单元测试（E2 批量异步导出，Phase 1，不依赖 server 进程）。
 * 覆盖契约 §9：创建逐卷判定、轮询认领与渲染落盘、不重复重建、认领时策略复核、
 * retry、下载时复核与撤权、作业级归属鉴权、惰性过期清理、running 超时回收、ai 过渡期。
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <sqlite3.h>

#include "cJSON.h"
#include "export.h"
#include "export_job.h"
#include "kv_store.h"

static int total_pass = 0;
static int total_fail = 0;

#define TEST(name)                              \
    do {                                        \
        printf("  [TEST] %s ... ", name);       \
        fflush(stdout);                         \
    } while (0)

#define PASS() do { printf("✓\n"); total_pass++; } while (0)

#define FAIL(...) do {                          \
    printf("✘  ");                              \
    printf(__VA_ARGS__);                        \
    printf("\n");                                \
    total_fail++;                                \
} while (0)

#define ASSERT(cond, ...)                       \
    do {                                        \
        if (!(cond)) { FAIL(__VA_ARGS__); return; } \
    } while (0)

/* ── 测试脚手架 ── */

static char g_base_dir[256];

static void seed_exam(sqlite3 *db, int id, int teacher_id, const char *status) {
    char key[32];
    char qkey[32];
    char name[64];
    char tid[16];
    char questions[96];
    snprintf(key, sizeof key, "%d", id);
    snprintf(qkey, sizeof qkey, "%d", id * 100 + 1);
    snprintf(name, sizeof name, "E2 批量卷 %d", id);
    snprintf(tid, sizeof tid, "%d", teacher_id);
    snprintf(questions, sizeof questions,
             "[{\"question_id\":%d,\"score\":5,\"position\":1}]", id * 100 + 1);
    ASSERT(kv_set(db, "edata", key, "name", name) == 0, "seed name");
    ASSERT(kv_set(db, "edata", key, "status", status) == 0, "seed status");
    ASSERT(kv_set(db, "edata", key, "teacher_id", tid) == 0, "seed teacher");
    ASSERT(kv_set(db, "edata", key, "questions", questions) == 0, "seed questions");
    ASSERT(kv_set(db, "qdata", qkey, "content", "E2 测试题干") == 0, "seed content");
    ASSERT(kv_set(db, "qdata", qkey, "type", "short_answer") == 0, "seed type");
    ASSERT(kv_set(db, "qdata", qkey, "options", "[]") == 0, "seed options");
    ASSERT(kv_set(db, "qdata", qkey, "answer", "E2 答案") == 0, "seed answer");
    ASSERT(kv_set(db, "qdata", qkey, "analysis", "E2 解析") == 0, "seed analysis");
    ASSERT(kv_set(db, "qdata", qkey, "status", "active") == 0, "seed q status");
}

static const cJSON *view_item(const cJSON *view, int index) {
    const cJSON *items = cJSON_GetObjectItem(view, "items");
    if (!cJSON_IsArray(items)) return NULL;
    return cJSON_GetArrayItem(items, index);
}

static const char *view_str(const cJSON *obj, const char *key) {
    const cJSON *v = (obj != NULL) ? cJSON_GetObjectItem(obj, key) : NULL;
    return (cJSON_IsString(v) && v->valuestring != NULL) ? v->valuestring : "";
}

static long long view_ll(const cJSON *obj, const char *key) {
    const cJSON *v = (obj != NULL) ? cJSON_GetObjectItem(obj, key) : NULL;
    return cJSON_IsNumber(v) ? (long long)v->valuedouble : 0;
}

static char *job_id_of(const cJSON *view) {
    const char *id = view_str(view, "job_id");
    return strdup(id);
}

static char *job_raw(sqlite3 *db, const char *job_id) {
    return kv_get(db, "xport", job_id, "job");
}

static int job_raw_save(sqlite3 *db, const char *job_id, const char *json) {
    return kv_set(db, "xport", job_id, "job", json);
}

/* 直接改库：把第 index 个 item 的 status/claimed_at 改写（模拟崩溃遗留/过期）。 */
static int job_raw_patch_item(sqlite3 *db, const char *job_id, int index,
                              const char *status, long long claimed_at) {
    char *raw = job_raw(db, job_id);
    if (raw == NULL) return -1;
    cJSON *job = cJSON_Parse(raw);
    free(raw);
    if (!cJSON_IsObject(job)) {
        cJSON_Delete(job);
        return -1;
    }
    cJSON *items = cJSON_GetObjectItem(job, "items");
    cJSON *item = cJSON_IsArray(items) ? cJSON_GetArrayItem(items, index) : NULL;
    if (item == NULL) {
        cJSON_Delete(job);
        return -1;
    }
    cJSON_DeleteItemFromObject(item, "status");
    cJSON_AddStringToObject(item, "status", status);
    cJSON_DeleteItemFromObject(item, "claimed_at");
    cJSON_AddNumberToObject(item, "claimed_at", (double)claimed_at);
    char *json = cJSON_PrintUnformatted(job);
    cJSON_Delete(job);
    if (json == NULL) return -1;
    int rc = job_raw_save(db, job_id, json);
    cJSON_free(json);
    return rc;
}

/* 直接改库：把作业改成已过期。 */
static int job_raw_expire(sqlite3 *db, const char *job_id) {
    char *raw = job_raw(db, job_id);
    if (raw == NULL) return -1;
    cJSON *job = cJSON_Parse(raw);
    free(raw);
    if (!cJSON_IsObject(job)) {
        cJSON_Delete(job);
        return -1;
    }
    cJSON_DeleteItemFromObject(job, "expires_at");
    cJSON_AddNumberToObject(job, "expires_at", (double)time(NULL) - 1);
    char *json = cJSON_PrintUnformatted(job);
    cJSON_Delete(job);
    if (json == NULL) return -1;
    int rc = job_raw_save(db, job_id, json);
    cJSON_free(json);
    return rc;
}

static int file_exists(const char *job_id, const char *filename) {
    char path[512];
    snprintf(path, sizeof path, "%s/exports/%s/%s", g_base_dir, job_id, filename);
    struct stat st;
    return stat(path, &st) == 0;
}

static int dir_exists(const char *job_id) {
    char path[512];
    snprintf(path, sizeof path, "%s/exports/%s", g_base_dir, job_id);
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int bytes_contain(const unsigned char *data, size_t len, const char *needle) {
    size_t n = strlen(needle);
    if (n == 0 || len < n) return 0;
    for (size_t i = 0; i + n <= len; i++) {
        if (memcmp(data + i, needle, n) == 0) return 1;
    }
    return 0;
}

/* ── 用例 ── */

static void test_create_verdicts(sqlite3 *db) {
    TEST("创建：逐卷判定（pending / failed / not_found）与视图形态");
    int ids[3] = { 1, 3, 99 };
    ExportOptions options = { 1, 1, 1, 0 };
    cJSON *view = NULL;
    /* 学生 8：卷 1 active 可见（默认策略允许）→ pending；
     * 卷 3 active 可见但 allow_export=false → failed；卷 99 不存在 → not_found。 */
    ASSERT(export_policy_set(db, 3, 0, 1) == EXPORT_OK, "卷 3 设禁止导出策略");
    ASSERT(export_job_create(db, 8, "student", ids, 3, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_OK, "创建失败");
    ASSERT(view != NULL, "视图为空");
    ASSERT(strlen(view_str(view, "job_id")) == 32, "job_id 应为 32 位");
    ASSERT(cJSON_GetObjectItem(view, "created_by") == NULL, "视图不应含 created_by");
    ASSERT(strcmp(view_str(view, "status"), "pending") == 0, "新作业 status=pending");
    ASSERT(strcmp(view_str(view, "format"), "markdown") == 0, "format 回显");
    const cJSON *opts = cJSON_GetObjectItem(view, "options");
    ASSERT(cJSON_IsObject(opts) && cJSON_GetArraySize(opts) == 4, "options 快照四字段");
    ASSERT(cJSON_IsTrue(cJSON_GetObjectItem(opts, "options")), "options=true");
    ASSERT(!cJSON_IsTrue(cJSON_GetObjectItem(opts, "ai")), "ai=false");

    ASSERT(view_ll(view_item(view, 0), "exam_id") == 1, "排序后第 0 项为卷 1");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "pending") == 0, "卷 1 pending");
    ASSERT(view_ll(view_item(view, 1), "exam_id") == 3, "第 1 项为卷 3");
    ASSERT(strcmp(view_str(view_item(view, 1), "status"), "failed") == 0, "卷 3 failed");
    ASSERT(strcmp(view_str(view_item(view, 1), "code"), "EXPORT_FORBIDDEN") == 0,
           "卷 3 code=EXPORT_FORBIDDEN");
    ASSERT(strcmp(view_str(view_item(view, 2), "status"), "not_found") == 0,
           "卷 99 not_found");
    cJSON_Delete(view);
    ASSERT(export_policy_set(db, 3, 1, 1) == EXPORT_OK, "恢复卷 3 策略");
    PASS();
}

static void test_create_validation(sqlite3 *db) {
    TEST("创建：参数校验（空/超限/非法格式）");
    int ids[1] = { 1 };
    int many[EXPORT_JOB_MAX_ITEMS + 1];
    for (int i = 0; i < EXPORT_JOB_MAX_ITEMS + 1; i++) many[i] = i + 1;
    ExportOptions options = { 1, 1, 1, 0 };
    cJSON *view = NULL;
    ASSERT(export_job_create(db, 2, "teacher", ids, 0, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_INVALID_REQUEST,
           "空 exam_ids 应 400");
    ASSERT(export_job_create(db, 2, "teacher", many, EXPORT_JOB_MAX_ITEMS + 1, "markdown",
                             &options, g_base_dir, &view) == EXPORT_JOB_INVALID_REQUEST,
           "超过 20 卷应 400");
    ASSERT(export_job_create(db, 2, "teacher", ids, 1, "doc", &options,
                             g_base_dir, &view) == EXPORT_JOB_INVALID_REQUEST,
           "非法格式应 400");
    ASSERT(export_job_create(db, 2, "teacher", ids, -1, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_INVALID_REQUEST,
           "负数 count 应 400");
    PASS();
}

static void test_get_claim_render(sqlite3 *db) {
    TEST("轮询即推进：认领渲染落盘、重复查询不重建、归属鉴权");
    int ids[1] = { 1 };
    ExportOptions options = { 1, 1, 1, 0 };
    cJSON *view = NULL;
    ASSERT(export_job_create(db, 2, "teacher", ids, 1, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_OK, "创建失败");
    char *job_id = job_id_of(view);
    cJSON_Delete(view);
    view = NULL;

    /* 他人（学生 8）查询 teacher 2 的作业 → 统一 NOT_FOUND（不泄露存在性）。 */
    ASSERT(export_job_get(db, 8, "student", job_id, g_base_dir, &view) ==
               EXPORT_JOB_NOT_FOUND, "非归属用户应 404");
    ASSERT(view == NULL, "失败不应有视图");

    /* admin 可访问任意作业。 */
    ASSERT(export_job_get(db, 999, "admin", job_id, g_base_dir, &view) == EXPORT_JOB_OK,
           "admin 访问失败");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "succeeded") == 0,
           "认领渲染后应为 succeeded");
    ASSERT(view_ll(view_item(view, 0), "bytes") > 0, "记录字节数");
    ASSERT(strcmp(view_str(view_item(view, 0), "filename"), "exam-1.md") == 0, "文件名");
    ASSERT(strcmp(view_str(view, "status"), "completed") == 0, "作业级 completed");
    ASSERT(file_exists(job_id, "exam-1.md"), "文件已落盘");
    long long first_bytes = view_ll(view_item(view, 0), "bytes");
    cJSON_Delete(view);

    /* 重复查询：已成功项不重建（仍 succeeded、字节数不变、status 保持 completed）。 */
    view = NULL;
    ASSERT(export_job_get(db, 2, "teacher", job_id, g_base_dir, &view) == EXPORT_JOB_OK,
           "再次查询失败");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "succeeded") == 0, "仍为 succeeded");
    ASSERT(view_ll(view_item(view, 0), "bytes") == first_bytes, "字节数不变（未重建）");
    ASSERT(strcmp(view_str(view, "status"), "completed") == 0, "仍为 completed");
    cJSON_Delete(view);
    free(job_id);
    PASS();
}

static void test_claim_policy_recheck(sqlite3 *db) {
    TEST("认领时策略复核：创建后撤权不渲染落盘");
    int ids[1] = { 1 };
    ExportOptions options = { 1, 1, 1, 0 };
    cJSON *view = NULL;
    ASSERT(export_job_create(db, 8, "student", ids, 1, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_OK, "创建失败");
    char *job_id = job_id_of(view);
    cJSON_Delete(view);

    /* 创建允许（默认策略）→ pending；随后撤权 → 认领复核直接终态 failed，不落盘。 */
    ASSERT(export_policy_set(db, 1, 0, 1) == EXPORT_OK, "撤权（禁止导出）");
    view = NULL;
    ASSERT(export_job_get(db, 8, "student", job_id, g_base_dir, &view) == EXPORT_JOB_OK,
           "查询失败");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "failed") == 0, "应 failed");
    ASSERT(strcmp(view_str(view_item(view, 0), "code"), "EXPORT_FORBIDDEN") == 0,
           "code=EXPORT_FORBIDDEN");
    cJSON_Delete(view);
    ASSERT(!file_exists(job_id, "exam-1.md"), "不应渲染落盘");

    /* 恢复策略 → retry → pending → 认领渲染成功。 */
    ASSERT(export_policy_set(db, 1, 1, 1) == EXPORT_OK, "恢复策略");
    view = NULL;
    ASSERT(export_job_retry(db, 8, "student", job_id, NULL, 0, g_base_dir, &view) ==
               EXPORT_JOB_OK, "retry 失败");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "pending") == 0,
           "retry 后应 pending");
    ASSERT(strcmp(view_str(view, "status"), "pending") == 0, "retry 后作业级 pending");
    cJSON_Delete(view);
    view = NULL;
    ASSERT(export_job_get(db, 8, "student", job_id, g_base_dir, &view) == EXPORT_JOB_OK,
           "再次查询失败");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "succeeded") == 0, "重渲染成功");
    cJSON_Delete(view);

    /* retry 指定子集：succeeded 项不受影响。 */
    int select[1] = { 1 };
    view = NULL;
    ASSERT(export_job_retry(db, 8, "student", job_id, select, 1, g_base_dir, &view) ==
               EXPORT_JOB_OK, "指定子集 retry 失败");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "succeeded") == 0,
           "已成功项不受 retry 影响");
    cJSON_Delete(view);
    free(job_id);
    PASS();
}

static void test_download_recheck(sqlite3 *db) {
    TEST("下载：卷级复核、撤权不可下载、就绪检查、内容回放");
    int ids[1] = { 1 };
    ExportOptions options = { 1, 1, 1, 0 };
    cJSON *view = NULL;
    ASSERT(export_job_create(db, 8, "student", ids, 1, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_OK, "创建失败");
    char *job_id = job_id_of(view);
    cJSON_Delete(view);

    /* 未成功前下载 → 409。 */
    ExportBuffer buffer = { NULL, 0 };
    char format[24];
    ASSERT(export_job_download(db, 8, "student", job_id, 1, g_base_dir, &buffer, format,
                               sizeof format) == EXPORT_JOB_ITEM_NOT_READY,
           "未就绪应 409");
    ASSERT(buffer.data == NULL, "失败不应有内容");

    /* 渲染成功。 */
    view = NULL;
    ASSERT(export_job_get(db, 8, "student", job_id, g_base_dir, &view) == EXPORT_JOB_OK,
           "渲染失败");
    cJSON_Delete(view);

    /* 下载 OK：内容回放（markdown 含题干），format 回填。 */
    ASSERT(export_job_download(db, 8, "student", job_id, 1, g_base_dir, &buffer, format,
                               sizeof format) == EXPORT_JOB_OK, "下载失败");
    ASSERT(buffer.len > 0 && buffer.data != NULL, "应有内容");
    ASSERT(strcmp(format, "markdown") == 0, "format 回填");
    ASSERT(bytes_contain(buffer.data, buffer.len, "E2 测试题干"), "内容为渲染结果");
    export_buffer_free(&buffer);

    /* 撤权后不能再下载旧文件（验收标准 2）。 */
    ASSERT(export_policy_set(db, 1, 0, 1) == EXPORT_OK, "撤权");
    ASSERT(export_job_download(db, 8, "student", job_id, 1, g_base_dir, &buffer, format,
                               sizeof format) == EXPORT_JOB_FORBIDDEN, "撤权后应 403");
    ASSERT(export_policy_set(db, 1, 1, 1) == EXPORT_OK, "恢复策略");

    /* 他人作业 → 统一 404 不泄露。 */
    ASSERT(export_job_download(db, 2, "teacher", job_id, 1, g_base_dir, &buffer, format,
                               sizeof format) == EXPORT_JOB_NOT_FOUND, "他人作业应 404");

    /* 作业中不存在的卷 → 卷级 404。 */
    ASSERT(export_job_download(db, 8, "student", job_id, 555, g_base_dir, &buffer, format,
                               sizeof format) == EXPORT_JOB_EXAM_NOT_FOUND,
           "不存在的卷应卷级 404");
    free(job_id);
    PASS();
}

static void test_expiry_cleanup(sqlite3 *db) {
    TEST("过期：惰性清理元数据与文件目录（fail-open）");
    int ids[1] = { 1 };
    ExportOptions options = { 1, 1, 1, 0 };
    cJSON *view = NULL;
    ASSERT(export_job_create(db, 2, "teacher", ids, 1, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_OK, "创建失败");
    char *job_id = job_id_of(view);
    cJSON_Delete(view);

    view = NULL;
    ASSERT(export_job_get(db, 2, "teacher", job_id, g_base_dir, &view) == EXPORT_JOB_OK,
           "渲染失败");
    cJSON_Delete(view);
    ASSERT(file_exists(job_id, "exam-1.md"), "文件已落盘");
    ASSERT(dir_exists(job_id), "目录已创建");

    ASSERT(job_raw_expire(db, job_id) == 0, "改写过期时间");
    view = NULL;
    ASSERT(export_job_get(db, 2, "teacher", job_id, g_base_dir, &view) ==
               EXPORT_JOB_NOT_FOUND, "过期应 404");
    ASSERT(view == NULL, "失败不应有视图");
    ASSERT(job_raw(db, job_id) == NULL, "元数据应被清理");
    ASSERT(!dir_exists(job_id), "文件目录应被清理");

    /* 下载/重试同样按 404 处理。 */
    ExportBuffer buffer = { NULL, 0 };
    char format[24];
    ASSERT(export_job_download(db, 2, "teacher", job_id, 1, g_base_dir, &buffer, format,
                               sizeof format) == EXPORT_JOB_NOT_FOUND, "下载过期作业应 404");
    ASSERT(export_job_retry(db, 2, "teacher", job_id, NULL, 0, g_base_dir, &view) ==
               EXPORT_JOB_NOT_FOUND, "重试过期作业应 404");
    free(job_id);
    PASS();
}

static void test_running_timeout(sqlite3 *db) {
    TEST("running 孤儿超时回收：认领事务原子重置 pending 重渲染");
    int ids[1] = { 1 };
    ExportOptions options = { 1, 1, 1, 0 };
    cJSON *view = NULL;
    ASSERT(export_job_create(db, 2, "teacher", ids, 1, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_OK, "创建失败");
    char *job_id = job_id_of(view);
    cJSON_Delete(view);

    /* 模拟崩溃遗留：item 卡在 running 且 claimed_at 已超阈值。 */
    ASSERT(job_raw_patch_item(db, job_id, 0, "running", (long long)time(NULL) - 1000) == 0,
           "改写 running 状态");
    view = NULL;
    ASSERT(export_job_get(db, 2, "teacher", job_id, g_base_dir, &view) == EXPORT_JOB_OK,
           "查询失败");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "succeeded") == 0,
           "孤儿 running 应被回收重渲染");
    ASSERT(file_exists(job_id, "exam-1.md"), "文件已落盘");
    cJSON_Delete(view);
    free(job_id);
    PASS();
}

/* E1 合入后 ai=1 不再 400/failed：无授权副本时正常渲染并输出占位。 */
static void test_ai_transition(sqlite3 *db) {
    TEST("ai=1：无授权副本时正常渲染并输出占位（不再 EXPORT_OPTION_UNSUPPORTED）");
    int ids[1] = { 1 };
    ExportOptions options = { 1, 1, 1, 1 };
    cJSON *view = NULL;
    ASSERT(export_job_create(db, 2, "teacher", ids, 1, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_OK, "创建失败");
    char *job_id = job_id_of(view);
    cJSON_Delete(view);
    view = NULL;
    ASSERT(export_job_get(db, 2, "teacher", job_id, g_base_dir, &view) == EXPORT_JOB_OK,
           "查询失败");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "succeeded") == 0,
           "应 succeeded");
    ASSERT(file_exists(job_id, "exam-1.md"), "应落盘");
    cJSON_Delete(view);
    view = NULL;
    ExportBuffer buffer = { NULL, 0 };
    char format[24];
    ASSERT(export_job_download(db, 2, "teacher", job_id, 1, g_base_dir, &buffer, format,
                               sizeof format) == EXPORT_JOB_OK, "下载失败");
    ASSERT(bytes_contain(buffer.data, buffer.len, "（暂无已授权的 AI 解答）"),
           "缺失输出占位");
    export_buffer_free(&buffer);
    free(job_id);
    PASS();
}

/* E1（§8.2「AI 同策略」）：授权副本对归属方渲染；非归属方 allow_answers=false 时
 * AI 解答与答案/解析同被静默剥离（E2 渲染按卷门控）。 */
static void test_ai_policy_gating(sqlite3 *db) {
    TEST("AI 解答与答案/解析同受 allow_answers 约束（E2 渲染门控）");
    ASSERT(kv_set(db, "qdata", "101", "ai_answer",
                  "{\"answer\":\"官方 AI 解答 101\",\"publisher\":\"teacher:2\",\"version\":1}") == 0,
           "写入授权 AI 解答");
    int ids[1] = { 1 };
    ExportOptions options = { 1, 1, 1, 1 };
    cJSON *view = NULL;
    ASSERT(export_policy_set(db, 1, 1, 0) == EXPORT_OK, "关闭 allow_answers");

    /* 归属方（teacher 2）：不受约束，AI 解答进文件。 */
    ASSERT(export_job_create(db, 2, "teacher", ids, 1, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_OK, "归属方创建失败");
    char *owner_job = job_id_of(view);
    cJSON_Delete(view);
    view = NULL;
    ASSERT(export_job_get(db, 2, "teacher", owner_job, g_base_dir, &view) == EXPORT_JOB_OK,
           "归属方渲染失败");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "succeeded") == 0,
           "归属方应 succeeded");
    cJSON_Delete(view);
    view = NULL;
    ExportBuffer buffer = { NULL, 0 };
    char format[24];
    ASSERT(export_job_download(db, 2, "teacher", owner_job, 1, g_base_dir, &buffer,
                               format, sizeof format) == EXPORT_JOB_OK, "归属方下载失败");
    ASSERT(bytes_contain(buffer.data, buffer.len, "AI 解答：官方 AI 解答 101"),
           "归属方输出授权 AI 解答");
    ASSERT(bytes_contain(buffer.data, buffer.len, "答案："), "归属方输出答案");
    export_buffer_free(&buffer);

    /* 非归属方（student 8）：题干不受影响，答案/解析/AI 解答被静默剥离。 */
    ASSERT(export_job_create(db, 8, "student", ids, 1, "markdown", &options,
                             g_base_dir, &view) == EXPORT_JOB_OK, "非归属方创建失败");
    char *student_job = job_id_of(view);
    cJSON_Delete(view);
    view = NULL;
    ASSERT(export_job_get(db, 8, "student", student_job, g_base_dir, &view) == EXPORT_JOB_OK,
           "非归属方渲染失败");
    ASSERT(strcmp(view_str(view_item(view, 0), "status"), "succeeded") == 0,
           "非归属方应 succeeded");
    cJSON_Delete(view);
    view = NULL;
    buffer.data = NULL;
    buffer.len = 0;
    ASSERT(export_job_download(db, 8, "student", student_job, 1, g_base_dir, &buffer,
                               format, sizeof format) == EXPORT_JOB_OK, "非归属方下载失败");
    ASSERT(bytes_contain(buffer.data, buffer.len, "E2 测试题干"), "题干仍输出");
    ASSERT(!bytes_contain(buffer.data, buffer.len, "答案："), "答案应被剥离");
    ASSERT(!bytes_contain(buffer.data, buffer.len, "解析："), "解析应被剥离");
    ASSERT(!bytes_contain(buffer.data, buffer.len, "AI 解答："), "AI 解答应被剥离");
    ASSERT(!bytes_contain(buffer.data, buffer.len, "官方 AI 解答 101"), "授权副本不泄露");
    export_buffer_free(&buffer);

    ASSERT(export_policy_set(db, 1, 1, 1) == EXPORT_OK, "恢复策略");
    free(owner_job);
    free(student_job);
    PASS();
}

int main(void) {
    sqlite3 *db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        fprintf(stderr, "无法打开内存数据库\n");
        return 1;
    }
    if (kv_init(db) != 0) {
        fprintf(stderr, "kv_init 失败\n");
        sqlite3_close(db);
        return 1;
    }

    char template_dir[] = "/tmp/aqb_export_job_XXXXXX";
    char *dir = mkdtemp(template_dir);
    if (dir == NULL) {
        fprintf(stderr, "无法创建临时目录\n");
        sqlite3_close(db);
        return 1;
    }
    snprintf(g_base_dir, sizeof g_base_dir, "%s", dir);

    printf("export_job 单元测试（E2 批量异步导出）\n");
    /* 卷 1：teacher 2 的 active 卷；卷 3：teacher 99 的 active 卷（策略见用例）。 */
    seed_exam(db, 1, 2, "active");
    seed_exam(db, 3, 99, "active");

    test_create_verdicts(db);
    test_create_validation(db);
    test_get_claim_render(db);
    test_claim_policy_recheck(db);
    test_download_recheck(db);
    test_expiry_cleanup(db);
    test_running_timeout(db);
    test_ai_transition(db);
    test_ai_policy_gating(db);

    sqlite3_close(db);
    printf("\n通过: %d  失败: %d\n", total_pass, total_fail);
    return total_fail == 0 ? 0 : 1;
}
