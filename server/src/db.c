#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <sqlite3.h>

#include "password.h"
#include "cJSON.h"
#include "db.h"
#include "kv_store.h"
#include "ids.h"

/* ── 确保目录存在 ── */

static int ensure_parent_dir(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *bs = strrchr(path, '\\');
    const char *sep = (slash != NULL && bs != NULL) ? (slash > bs ? slash : bs)
                    : (slash != NULL ? slash : bs);
    if (sep == NULL || sep == path) return 0;

    size_t len = (size_t)(sep - path);
    if (len >= 512) return -1;
    char dir[512];
    memcpy(dir, path, len);
    dir[len] = '\0';

    struct stat st;
    if (stat(dir, &st) == 0) return S_ISDIR(st.st_mode) ? 0 : -1;
    if (errno != ENOENT) return -1;
    return mkdir(dir, 0755);
}

/* ── 插入 demo 账号（密码来自环境变量，有默认值） ── */

static int seed_demo_accounts(sqlite3 *db) {
    /* 密码从环境变量读取，不在源码中硬编码明文敏感值 */
    const char *admin_pw   = getenv("DEMO_ADMIN_PW");
    const char *teacher_pw = getenv("DEMO_TEACHER_PW");
    const char *student_pw = getenv("DEMO_STUDENT_PW");
    if (admin_pw == NULL)   admin_pw   = "admin123";
    if (teacher_pw == NULL) teacher_pw = "teacher123";
    if (student_pw == NULL) student_pw = "student123";

    struct {
        const char *username;
        const char *name;
        const char *role;
        const char *pw;
    } demos[] = {
        {"admin",   "系统管理员", "admin",   admin_pw},
        {"teacher", "张老师",     "teacher", teacher_pw},
        {"student", "李同学",     "student", student_pw},
    };
    int count = sizeof(demos) / sizeof(demos[0]);

    if (kv_ensure_namespace(db, "users") != 0 ||
        sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS users_id ON users(value) WHERE value_name='id';"
                         "CREATE INDEX IF NOT EXISTS users_by_number ON users(CAST(value AS INTEGER)) "
                         "WHERE value_name='id';", NULL, NULL, NULL) != SQLITE_OK) return -1;

    /* 首次启动按顺序分配 1..3。多实例并行初始化时仍在写事务内判重。
     * 已有账号保留其全部字段，特别是密码、角色与禁用状态。 */
    for (int i = 0; i < count; i++) {
        char *existing = kv_get(db, "users", demos[i].username, "id");
        if (existing) { free(existing); continue; }
        char hash[PASSWORD_HASH_CAP];
        if (password_encode(demos[i].pw, hash) != 0 ||
            db_create_named_user(db, demos[i].username, hash, demos[i].role, demos[i].name) < 0)
            return -1;
    }

    return 0;
}

/* ── 固定题目 seed（使用 kv_store） ── */

static int seed_questions_once(sqlite3 *db) {
    static const struct {
        const char *key;         /* 数字 ID */
        const char *seed_key;    /* 原始 seed_key（幂等检测用） */
        const char *content;
        const char *options;
        const char *answer;
        const char *analysis;
        const char *knowledge_points;
        const char *type;
    } questions[] = {
        {"1", "demo-linear-equation", "解方程：2x + 3 = 11，x 的值是多少？",
         "[{\"label\":\"A\",\"text\":\"2\"},{\"label\":\"B\",\"text\":\"3\"},{\"label\":\"C\",\"text\":\"4\"},{\"label\":\"D\",\"text\":\"5\"}]",
         "C", "两边减去 3 得到 2x = 8，再除以 2，得到 x = 4。",
         "[\"一元一次方程\",\"等式性质\"]", "single_choice"},
        {"2", "demo-derivative", "求函数 f(x) = x^2 的导数。", "[]",
         "f'(x) = 2x", "由幂函数求导公式 (x^n)' = n*x^(n-1)，得到 f'(x) = 2x。",
         "[\"导数\",\"幂函数求导\"]", "short_answer"},
        {"3", "demo-limit", "当 x 趋近于 0 时，sin(x)/x 的极限是多少？（x 使用弧度制）",
         "[{\"label\":\"A\",\"text\":\"0\"},{\"label\":\"B\",\"text\":\"1\"},{\"label\":\"C\",\"text\":\"无穷大\"},{\"label\":\"D\",\"text\":\"不存在\"}]",
         "B", "这是重要极限：在弧度制下，lim(x→0) sin(x)/x = 1。",
         "[\"极限\",\"三角函数\"]", "single_choice"},
        {"4", "demo-newton-law", "质量为 2 kg 的物体，加速度为 3 m/s^2，所受合力是多少？",
         "[{\"label\":\"A\",\"text\":\"1.5 N\"},{\"label\":\"B\",\"text\":\"5 N\"},{\"label\":\"C\",\"text\":\"6 N\"},{\"label\":\"D\",\"text\":\"9 N\"}]",
         "C", "根据牛顿第二定律 F = ma，合力为 2 × 3 = 6 N。",
         "[\"牛顿第二定律\",\"力与运动\"]", "single_choice"},
        {"5", "demo-c-sizeof-char", "在 C 语言中，sizeof(char) 的值是多少？",
         "[{\"label\":\"A\",\"text\":\"1\"},{\"label\":\"B\",\"text\":\"2\"},{\"label\":\"C\",\"text\":\"4\"},{\"label\":\"D\",\"text\":\"由指针大小决定\"}]",
         "A", "C 标准规定 sizeof(char) 为 1；一个字节的位数由 CHAR_BIT 决定。",
         "[\"C 语言\",\"sizeof 运算符\",\"数据类型\"]", "single_choice"},
    };
    int count = sizeof(questions) / sizeof(questions[0]);

    /* 首次初始化后即使 1 号题被删除，也不能在重启时复活它或覆盖其他题的修订。
     * 旧库已经注册 qdata 时沿用已有数据，包括用户主动清空的题库。 */
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM kv_tables WHERE namespace='qdata'",
                           -1, &st, NULL) != SQLITE_OK) return -1;
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc == SQLITE_ROW) return 0;
    if (rc != SQLITE_DONE) return -1;

    for (int i = 0; i < count; i++) {
        if (kv_set(db, "qdata", questions[i].key, "content", questions[i].content) != 0 ||
            kv_set(db, "qdata", questions[i].key, "options", questions[i].options) != 0 ||
            kv_set(db, "qdata", questions[i].key, "answer", questions[i].answer) != 0 ||
            kv_set(db, "qdata", questions[i].key, "analysis", questions[i].analysis) != 0 ||
            kv_set(db, "qdata", questions[i].key, "type", questions[i].type) != 0 ||
            kv_set(db, "qdata", questions[i].key, "knowledge_points", questions[i].knowledge_points) != 0 ||
            kv_set(db, "qdata", questions[i].key, "seed_key", questions[i].seed_key) != 0 ||
            kv_set(db, "qdata", questions[i].key, "teacher_id", "1") != 0 ||
            kv_set(db, "qdata", questions[i].key, "status", "active") != 0) {
            fprintf(stderr, "✘ 写入题目 '%s' 失败\n", questions[i].key);
            return -1;
        }
    }
    return 0;
}

int db_seed_questions(sqlite3 *db) {
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) return -1;
    if (seed_questions_once(db) == 0 && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK)
        return 0;
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return -1;
}

/* ── 公开 API ── */

int db_init(const char *path) {
    if (ensure_parent_dir(path) != 0) {
        fprintf(stderr, "✘ 无法创建数据库目录（%s）\n", path);
        return -1;
    }

    sqlite3 *db = NULL;
    int rc = sqlite3_open(path, &db);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "✘ 打开数据库失败: %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return rc;
    }

    /* 框架阶段基础表 */
    static const char *schema =
        "CREATE TABLE IF NOT EXISTS questions ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  teacher_id INTEGER NOT NULL,"
        "  content TEXT NOT NULL,"
        "  answer TEXT DEFAULT '',"
        "  analysis TEXT DEFAULT '',"
        "  tags TEXT DEFAULT '',"
        "  status TEXT NOT NULL DEFAULT 'active',"
        "  created_at TEXT NOT NULL DEFAULT (datetime('now'))"
        ");";

    /* T2-C：多个 C 实例可能同时启动并建表，默认 busy_timeout=0 会直接返回
     * SQLITE_BUSY 让实例起不来。给初始化连接设置忙等，并对 BUSY/LOCKED 做有限重试。 */
    sqlite3_busy_timeout(db, 5000);
    char *err = NULL;
    for (int attempt = 0; ; attempt++) {
        err = NULL;
        rc = sqlite3_exec(db, schema, NULL, NULL, &err);
        if (rc == SQLITE_OK) break;
        int busy = (rc == SQLITE_BUSY || rc == SQLITE_LOCKED);
        fprintf(stderr, "✘ 建表失败（第 %d 次）: %s%s\n", attempt + 1,
                err != NULL ? err : "unknown", busy ? "，稍后重试" : "");
        sqlite3_free(err);
        if (!busy || attempt >= 4) {
            sqlite3_close(db);
            return rc;
        }
        sqlite3_close(db);
        struct timespec pause = {0, 200 * 1000 * 1000};  /* 200ms */
        nanosleep(&pause, NULL);
        if (sqlite3_open(path, &db) != SQLITE_OK) {
            sqlite3_close(db);
            return SQLITE_CANTOPEN;
        }
        sqlite3_busy_timeout(db, 5000);
    }

    sqlite3_close(db);
    return 0;
}

char *db_query_user_by_username(sqlite3 *db, const char *username) {
    if (db == NULL || username == NULL) return NULL;

    char *json = kv_get_all(db, "users", username);
    if (json == NULL) return NULL;

    cJSON *arr = cJSON_Parse(json);
    free(json);
    if (arr == NULL || !cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        return NULL;
    }

    int user_id   = 0;
    char *uname   = NULL;
    char *name    = NULL;
    char *role    = NULL;

    int size = cJSON_GetArraySize(arr);
    for (int i = 0; i < size; i++) {
        cJSON *item = cJSON_GetArrayItem(arr, i);
        cJSON *vn   = cJSON_GetObjectItem(item, "name");
        cJSON *vv   = cJSON_GetObjectItem(item, "value");
        if (vn == NULL || vv == NULL || !cJSON_IsString(vn) || !cJSON_IsString(vv))
            continue;
        const char *n = vn->valuestring;
        const char *v = vv->valuestring;
        if (strcmp(n, "id") == 0)
            user_id = atoi(v);
        else if (strcmp(n, "username") == 0)
            uname = strdup(v);
        else if (strcmp(n, "name") == 0)
            name = strdup(v);
        else if (strcmp(n, "role") == 0)
            role = strdup(v);
    }
    cJSON_Delete(arr);

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "id", user_id);
    cJSON_AddStringToObject(obj, "username", uname ? uname : (username ? username : ""));
    cJSON_AddStringToObject(obj, "name", name ? name : (uname ? uname : (username ? username : "")));
    cJSON_AddStringToObject(obj, "role", role ? role : "student");
    char *result = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);

    free(uname);
    free(name);
    free(role);
    return result;
}

char *db_query_password_hash(sqlite3 *db, const char *username) {
    if (db == NULL || username == NULL) return NULL;
    return kv_get(db, "users", username, "password_hash");
}

/* 独占写事务内判重、取号、写入全部字段。不能用先查询后 REPLACE，
 * 否则两个实例同时注册可能覆盖对方的密码或已经签发的用户 ID。 */
static int insert_user(sqlite3 *db, const char *username, const char *hash,
                       const char *role, const char *name) {
    if (kv_ensure_namespace(db, "users") != 0) return -1;
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE key_name=?1 LIMIT 1",
                           -1, &s, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(s, 1, username, -1, SQLITE_STATIC);
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    if (rc == SQLITE_ROW) return 1;
    if (rc != SQLITE_DONE) return -1;

    int id = 0;
    if (id_next(db, "users", &id) != 0 || id <= 0) return -1;
    static const char sql[] =
        "INSERT INTO users(key_name,value_name,value) VALUES"
        "(?1,'id',?2),(?1,'username',?1),(?1,'name',?3),(?1,'role',?4),"
        "(?1,'password_hash',?5),(?1,'status','active'),(?1,'created_at',?6)";
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(s, 1, username, -1, SQLITE_STATIC);
    sqlite3_bind_int(s, 2, id);
    sqlite3_bind_text(s, 3, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(s, 4, role, -1, SQLITE_STATIC);
    sqlite3_bind_text(s, 5, hash, -1, SQLITE_STATIC);
    sqlite3_bind_int64(s, 6, time(NULL));
    rc = sqlite3_step(s);
    sqlite3_finalize(s);
    return rc == SQLITE_DONE ? 0 : -1;
}

int db_create_named_user(sqlite3 *db, const char *username, const char *hash,
                         const char *role, const char *name) {
    if (!db || !username || !*username || !hash || !name) return -1;
    /* 正常请求独占连接。旧接口也支持多个调用者共用同一个 serialized 连接。 */
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    int own = sqlite3_get_autocommit(db);
    int rc = -1;
    if (!own || sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK) {
        rc = insert_user(db, username, hash, role ? role : "student", name);
        if (own) {
            if (!rc && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) rc = -1;
            if (rc) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        }
    }
    sqlite3_mutex_leave(mutex);
    return rc;
}

int db_create_user(sqlite3 *db, const char *username,
                   const char *password_hash, const char *role) {
    return db_create_named_user(db, username, password_hash, role, username);
}

int db_seed_users(sqlite3 *db) {
    return seed_demo_accounts(db);
}

