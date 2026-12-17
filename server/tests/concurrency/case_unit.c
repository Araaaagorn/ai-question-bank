/*
 * T0-2 并发正确性测试（T1-A~E 验收标准，已接入 make test Phase 1）。
 *
 * 用「多线程共享同一 sqlite3 连接」直接调用存储层函数，断言五个确定性不变量：
 *   1) 并发建号（db_create_user）→ 所有用户 ID 全局唯一（T1-D 原子 ID）；
 *   2) 并发追加题目（exams_append_question）→ 无读改写丢失更新，卷内题目数 == N（T1-E 事务）；
 *   3) 并发扣次（teacher_api_resolve, charge=1）→ 额度计数 == N（T1-A 连接池 + T1-E 事务互斥）；
 *   4) 多命名空间并发 kv_set → 数据无错位（T1-C safe_table_name 线程局部）；
 *   5) 并发 session_create → 唯一有效会话数 == N（T1-B rwlock + 值拷贝语义）。
 *
 * 历史说明：改造前 main 为「单共享连接 + 无应用层锁」，上述不变量被违反
 * （复现缺陷）；T1-A~E 落地后全部转绿——本测试自 T1-A/E 起接入 make test
 * Phase 1 作为回归门禁，独立复跑见同目录 run.sh。
 *
 * 运行（独立方式）：bash tests/concurrency/run.sh
 */
#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sqlite3.h>

#include "auth.h"
#include "cJSON.h"
#include "config.h"
#include "db.h"
#include "exams.h"
#include "kv_store.h"
#include "teacher_api.h"

#define N_THREADS 16
#define ID_ROUNDS 40
#define SESS_THREADS 16
#define SESS_PER_THREAD 4
#define KV_THREADS 16
#define KV_PER_THREAD 50

static sqlite3 *g_db = NULL;
static pthread_barrier_t g_bar;

/* ── 测试 1：并发建号 ID 唯一 ── */
static void *id_worker(void *arg) {
    intptr_t tid = (intptr_t)arg;
    pthread_barrier_wait(&g_bar);
    for (int r = 0; r < ID_ROUNDS; r++) {
        char uname[64];
        snprintf(uname, sizeof(uname), "c%ld_%d", (long)tid, r);
        (void)db_create_user(g_db, uname, "hash", "student");
    }
    return NULL;
}

static int test_id_uniqueness(void) {
    sqlite3 *db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) return 1;
    kv_init(db);
    g_db = db;

    pthread_barrier_init(&g_bar, NULL, N_THREADS);
    pthread_t th[N_THREADS];
    for (intptr_t i = 0; i < N_THREADS; i++)
        pthread_create(&th[i], NULL, id_worker, (void *)i);
    for (int i = 0; i < N_THREADS; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&g_bar);

    int count = 0;
    char **keys = kv_list_keys(db, "users", &count);
    int expected = N_THREADS * ID_ROUNDS;
    int ok = (count == expected);
    if (count > 0) {
        int *ids = malloc((size_t)count * sizeof(int));
        if (ids == NULL) ok = 0;
        if (ids != NULL) {
            for (int i = 0; i < count; i++) {
                char *v = kv_get(db, "users", keys[i], "id");
                ids[i] = v ? atoi(v) : -1;
                free(v);
            }
            for (int i = 0; i < count && ok; i++)
                for (int j = i + 1; j < count; j++)
                    if (ids[i] == ids[j]) { ok = 0; break; }
            free(ids);
        }
    }
    kv_free_str_array(keys);
    if (!ok)
        printf("        检测到：%d 个用户中出现重复 ID（期望 %d 个唯一 ID）\n", count, expected);

    sqlite3_close(db);
    g_db = NULL;
    return ok ? 0 : 1;
}

/* ── 测试 2：并发追加题目读改写丢失更新 ── */
static int g_exam_id = 0;

static void *append_worker(void *arg) {
    intptr_t tid = (intptr_t)arg;
    pthread_barrier_wait(&g_bar);
    (void)exams_append_question(g_db, g_exam_id, (int)tid + 1, 5.0);
    return NULL;
}

static int test_exams_lost_update(void) {
    sqlite3 *db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) return 1;
    kv_init(db);
    exams_init(db);
    g_db = db;

    for (int i = 1; i <= N_THREADS; i++) {
        char key[16];
        snprintf(key, sizeof(key), "%d", i);
        kv_set(db, "qdata", key, "content", "c");
        kv_set(db, "qdata", key, "type", "short_answer");
        kv_set(db, "qdata", key, "options", "[]");
        kv_set(db, "qdata", key, "answer", "a");
        kv_set(db, "qdata", key, "analysis", "x");
        kv_set(db, "qdata", key, "knowledge_points", "[]");
        kv_set(db, "qdata", key, "status", "active");
    }

    int eid = 0;
    if (exams_create(db, "卷", "", 2, &eid) != EXAMS_OK) {
        sqlite3_close(db); g_db = NULL; return 1;
    }
    g_exam_id = eid;

    pthread_barrier_init(&g_bar, NULL, N_THREADS);
    pthread_t th[N_THREADS];
    for (intptr_t i = 0; i < N_THREADS; i++)
        pthread_create(&th[i], NULL, append_worker, (void *)i);
    for (int i = 0; i < N_THREADS; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&g_bar);

    cJSON *exam = NULL;
    int ok = 0;
    int got = -1;
    if (exams_get(db, eid, &exam) == EXAMS_OK) {
        cJSON *qs = cJSON_GetObjectItem(exam, "questions");
        if (cJSON_IsArray(qs)) { got = cJSON_GetArraySize(qs); ok = (got == N_THREADS); }
    }
    cJSON_Delete(exam);
    if (!ok)
        printf("        检测到：卷内题目数=%d（期望 %d，读改写丢失更新）\n", got, N_THREADS);

    sqlite3_close(db);
    g_db = NULL;
    return ok ? 0 : 1;
}

/* ── 测试 3：并发扣次额度计数 ── */
static AppConfig *g_cfg = NULL;

static void *charge_worker(void *arg) {
    (void)arg;
    pthread_barrier_wait(&g_bar);
    TeacherExecution ex;
    cJSON *access = NULL;
    (void)teacher_api_resolve(g_cfg, g_db, 3, "student", 10, 1, &ex, &access);
    teacher_api_clear(&ex);
    cJSON_Delete(access);
    return NULL;
}

static int test_teacher_api_quota(void) {
    sqlite3 *db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) return 1;
    kv_init(db);
    teacher_api_init(db);
    g_db = db;

    kv_set(db, "users", "teacher-a", "id", "2");
    kv_set(db, "users", "teacher-a", "role", "teacher");
    kv_set(db, "users", "student", "id", "3");
    kv_set(db, "users", "student", "role", "student");
    kv_set(db, "qdata", "10", "teacher_id", "2");

    AppConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ai_key_encryption_key =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg.ai_student_daily_limit = 10000;
    /* T1-A：连接不再经 AppConfig 携带，显式传入每线程独占/共享连接。 */
    if (teacher_api_save(&cfg, g_db, 2,
                         "sk-test-key-0123456789abcdefghijklmnopqrstuvwxyz",
                         "deepseek-flash", 1) != NULL) {
        sqlite3_close(db); g_db = NULL; return 1;
    }
    g_cfg = &cfg;

    pthread_barrier_init(&g_bar, NULL, N_THREADS);
    pthread_t th[N_THREADS];
    for (intptr_t i = 0; i < N_THREADS; i++)
        pthread_create(&th[i], NULL, charge_worker, NULL);
    for (int i = 0; i < N_THREADS; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&g_bar);

    int used = -1;
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db,
                           "SELECT used FROM teacher_ai_usage WHERE student_id=3 AND teacher_id=2",
                           -1, &s, NULL) == SQLITE_OK) {
        if (sqlite3_step(s) == SQLITE_ROW) used = sqlite3_column_int(s, 0);
    }
    sqlite3_finalize(s);
    int ok = (used == N_THREADS);
    if (!ok)
        printf("        检测到：额度计数 used=%d（期望 %d，事务串扰/丢扣）\n", used, N_THREADS);

    sqlite3_close(db);
    g_db = NULL;
    g_cfg = NULL;
    return ok ? 0 : 1;
}

/* ── 测试 4：kv_store 表名并发安全（safe_table_name 静态缓冲） ── */
static void *kv_worker(void *arg) {
    intptr_t tid = (intptr_t)arg;
    char ns[32];
    snprintf(ns, sizeof(ns), "ns%ld", (long)tid);
    pthread_barrier_wait(&g_bar);
    for (int r = 0; r < KV_PER_THREAD; r++) {
        char key[16], val[24];
        snprintf(key, sizeof(key), "k%d", r);
        snprintf(val, sizeof(val), "v%ld_%d", (long)tid, r);
        kv_set(g_db, ns, key, "val", val);
    }
    return NULL;
}

static int test_kv_safe_table_name(void) {
    sqlite3 *db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) return 1;
    kv_init(db);
    g_db = db;

    pthread_barrier_init(&g_bar, NULL, KV_THREADS);
    pthread_t th[KV_THREADS];
    for (intptr_t i = 0; i < KV_THREADS; i++)
        pthread_create(&th[i], NULL, kv_worker, (void *)i);
    for (int i = 0; i < KV_THREADS; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&g_bar);

    int mismatch = 0;
    for (int i = 0; i < KV_THREADS; i++) {
        char ns[32];
        snprintf(ns, sizeof(ns), "ns%d", i);
        for (int r = 0; r < KV_PER_THREAD; r++) {
            char key[16], expect[24];
            snprintf(key, sizeof(key), "k%d", r);
            snprintf(expect, sizeof(expect), "v%d_%d", i, r);
            char *got = kv_get(db, ns, key, "val");
            if (got == NULL || strcmp(got, expect) != 0) mismatch++;
            free(got);
        }
    }
    int ok = (mismatch == 0);
    if (!ok)
        printf("        检测到：%d 处键值不匹配（safe_table_name 静态缓冲竞态）\n", mismatch);

    sqlite3_close(db);
    g_db = NULL;
    return ok ? 0 : 1;
}

/* ── 测试 5：Session 并发创建无丢失（T1-B：rwlock + 值拷贝语义） ── */
static char g_tokens[SESS_THREADS][SESS_PER_THREAD][SESSION_TOKEN_LEN + 1];

static void *session_worker(void *arg) {
    intptr_t tid = (intptr_t)arg;
    pthread_barrier_wait(&g_bar);
    for (int m = 0; m < SESS_PER_THREAD; m++) {
        char tok[SESSION_TOKEN_LEN + 1];
        if (session_create(g_db, 1000 + (int)tid, "student", "n", tok, sizeof(tok)) == 0) {
            memcpy(g_tokens[tid][m], tok, sizeof(tok));
        } else {
            g_tokens[tid][m][0] = '\0';
        }
    }
    return NULL;
}

static int test_session_race(void) {
    /* T2-A：会话表落在 SQLite，多线程共用一个 serialized 连接即可验证不丢失/不覆盖。 */
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(":memory:", &db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        NULL) != SQLITE_OK) return 1;
    if (session_init(db, SESSION_TTL_SECONDS_DEFAULT) != 0) { sqlite3_close(db); return 1; }
    if (kv_init(db)) { sqlite3_close(db); return 1; }
    for (int i = 0; i < SESS_THREADS; i++) {
        char id[16];
        snprintf(id, sizeof(id), "%d", 1000 + i);
        if (kv_set(db, "users", id, "id", id) || kv_set(db, "users", id, "role", "student")) {
            sqlite3_close(db);
            return 1;
        }
    }
    g_db = db;

    pthread_barrier_init(&g_bar, NULL, SESS_THREADS);
    pthread_t th[SESS_THREADS];
    for (intptr_t i = 0; i < SESS_THREADS; i++)
        pthread_create(&th[i], NULL, session_worker, (void *)i);
    for (int i = 0; i < SESS_THREADS; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&g_bar);

    char uniq[SESS_THREADS * SESS_PER_THREAD][SESSION_TOKEN_LEN + 1];
    int nuniq = 0;
    for (int i = 0; i < SESS_THREADS; i++) {
        for (int m = 0; m < SESS_PER_THREAD; m++) {
            const char *t = g_tokens[i][m];
            if (t[0] == '\0') continue;
            int seen = 0;
            for (int k = 0; k < nuniq; k++)
                if (strcmp(uniq[k], t) == 0) { seen = 1; break; }
            if (!seen) {
                strncpy(uniq[nuniq], t, SESSION_TOKEN_LEN);
                uniq[nuniq][SESSION_TOKEN_LEN] = '\0';
                nuniq++;
            }
        }
    }
    int valid = 0;
    for (int k = 0; k < nuniq; k++) {
        SessionInfo info;
        if (session_lookup(g_db, uniq[k], &info) == 0 && info.user_id >= 1000) valid++;
    }

    sqlite3_close(db);
    g_db = NULL;

    int expected = SESS_THREADS * SESS_PER_THREAD;
    int ok = (valid == expected);
    if (!ok)
        printf("        检测到：创建 %d 会话，仅 %d 个唯一有效（会话竞态/覆盖）\n",
               expected, valid);
    return ok ? 0 : 1;
}

int main(void) {
    printf("=== 并发正确性测试（T0-2 脚手架）===\n\n");

    struct { const char *name; int (*fn)(void); } tests[] = {
        {"并发建号 ID 唯一", test_id_uniqueness},
        {"并发追加题目无丢失更新", test_exams_lost_update},
        {"并发扣次额度计数一致", test_teacher_api_quota},
        {"kv_store 表名并发安全", test_kv_safe_table_name},
        {"Session 并发创建无丢失", test_session_race},
    };

    int pass = 0, fail = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        printf("  [RUN] %s\n", tests[i].name);
        if (tests[i].fn() == 0) {
            printf("  [PASS] %s\n", tests[i].name);
            pass++;
        } else {
            printf("  [FAIL] %s（不变量被违反，存在并发缺陷）\n", tests[i].name);
            fail++;
        }
    }

    printf("\n======== 汇总：通过 %d / 失败 %d ========\n", pass, fail);
    printf("T1-A~E 落地后应全部通过（make test Phase 1 / bash tests/concurrency/run.sh）。\n");
    return fail > 0 ? 1 : 0;
}
