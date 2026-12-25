#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <sqlite3.h>

#include "cJSON.h"
#include "db.h"
#include "kv_store.h"
#include "ids.h"

#ifndef AQB_RELEASE
/* ── 开发环境可创建空库，正式环境只打开已安装的库。 ── */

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

    /* 开发进程误用了正式库路径时，不允许向该库注入测试账号。 */
    if (sqlite3_table_column_metadata(db, "main", "aqb_install", NULL,
                                      NULL, NULL, NULL, NULL, NULL) == SQLITE_OK) {
        fprintf(stderr, "开发版不能使用正式数据库，请指定独立的 DATABASE_PATH。\n");
        sqlite3_close(db);
        return -1;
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

#endif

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
