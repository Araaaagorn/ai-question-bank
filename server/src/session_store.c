#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <string.h>

#include "session_store.h"

/* Session 存储后端（T2-A）。
 *
 * 表结构：
 *   sessions(token PK, user_id, role, name, created_at, expires_at, active)
 * 查询走 token 主键索引，鉴权一次是一条索引点查；过期清理按 expires_at 索引批量删。
 * 所有 SQL 都绑定参数，不做字符串拼接（token 来自请求头，不进入 SQL 文本）。 */

static int exec_sql(sqlite3 *db, const char *sql) {
    char *err = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "[session] DDL 失败: %s\n", err != NULL ? err : "unknown");
        if (err != NULL) sqlite3_free(err);
        return -1;
    }
    return 0;
}

int session_store_init(sqlite3 *db) {
    if (db == NULL) return -1;
    if (exec_sql(db,
                 "CREATE TABLE IF NOT EXISTS sessions("
                 "token TEXT PRIMARY KEY,"
                 "user_id INTEGER NOT NULL,"
                 "role TEXT NOT NULL DEFAULT '',"
                 "name TEXT NOT NULL DEFAULT '',"
                 "created_at INTEGER NOT NULL,"
                 "expires_at INTEGER NOT NULL,"
                 "active INTEGER NOT NULL DEFAULT 1);") != 0)
        return -1;
    if (exec_sql(db,
                 "CREATE INDEX IF NOT EXISTS idx_sessions_expires "
                 "ON sessions(expires_at);") != 0)
        return -1;
    if (exec_sql(db,
                 "CREATE INDEX IF NOT EXISTS idx_sessions_user "
                 "ON sessions(user_id);") != 0)
        return -1;
    return 0;
}

int session_store_insert(sqlite3 *db, const char *token, int user_id,
                         const char *role, const char *name,
                         long long created_at, long long expires_at) {
    if (db == NULL || token == NULL) return -1;
    static const char *sql =
        "INSERT INTO sessions(token,user_id,role,name,created_at,expires_at,active)"
        " VALUES(?1,?2,?3,?4,?5,?6,1);";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        fprintf(stderr, "[session] insert prepare 失败: %s\n", sqlite3_errmsg(db));
        return -1;
    }
    int rc = -1;
    if (sqlite3_bind_text(stmt, 1, token, -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 2, user_id) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 3, role != NULL ? role : "", -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 4, name != NULL ? name : "", -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_int64(stmt, 5, created_at) != SQLITE_OK ||
        sqlite3_bind_int64(stmt, 6, expires_at) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return -1;
    }
    int step = sqlite3_step(stmt);
    if (step == SQLITE_DONE) {
        rc = 1;
    } else if (step == SQLITE_CONSTRAINT) {
        rc = 0; /* token 主键冲突：调用方换一个 token 重试 */
    } else {
        fprintf(stderr, "[session] insert step 失败: %s\n", sqlite3_errmsg(db));
    }
    sqlite3_finalize(stmt);
    return rc;
}

int session_store_read(sqlite3 *db, const char *token, long long now,
                       int *user_id, char *role, size_t role_cap,
                       char *name, size_t name_cap) {
    if (db == NULL || token == NULL || user_id == NULL) return -1;
    static const char *sql =
        "SELECT user_id,role,name FROM sessions"
        " WHERE token=?1 AND active=1 AND expires_at>?2;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        fprintf(stderr, "[session] read prepare 失败: %s\n", sqlite3_errmsg(db));
        return -1;
    }
    if (sqlite3_bind_text(stmt, 1, token, -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_int64(stmt, 2, now) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return -1;
    }
    int rc = 0;
    int step = sqlite3_step(stmt);
    if (step == SQLITE_ROW) {
        *user_id = sqlite3_column_int(stmt, 0);
        const unsigned char *r = sqlite3_column_text(stmt, 1);
        const unsigned char *n = sqlite3_column_text(stmt, 2);
        if (role != NULL && role_cap > 0)
            snprintf(role, role_cap, "%s", r != NULL ? (const char *)r : "");
        if (name != NULL && name_cap > 0)
            snprintf(name, name_cap, "%s", n != NULL ? (const char *)n : "");
        rc = 1;
    } else if (step != SQLITE_DONE) {
        fprintf(stderr, "[session] read step 失败: %s\n", sqlite3_errmsg(db));
        rc = -1;
    }
    sqlite3_finalize(stmt);
    return rc;
}

int session_store_deactivate_expired(sqlite3 *db, const char *token, long long now) {
    if (db == NULL || token == NULL) return -1;
    static const char *sql =
        "UPDATE sessions SET active=0"
        " WHERE token=?1 AND active=1 AND expires_at<=?2;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    if (sqlite3_bind_text(stmt, 1, token, -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_int64(stmt, 2, now) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return -1;
    }
    int step = sqlite3_step(stmt);
    int changed = (step == SQLITE_DONE) ? sqlite3_changes(db) : -1;
    sqlite3_finalize(stmt);
    return changed;
}

int session_store_delete(sqlite3 *db, const char *token) {
    if (db == NULL || token == NULL) return -1;
    static const char *sql = "DELETE FROM sessions WHERE token=?1;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    if (sqlite3_bind_text(stmt, 1, token, -1, SQLITE_TRANSIENT) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return -1;
    }
    int step = sqlite3_step(stmt);
    int changed = (step == SQLITE_DONE) ? sqlite3_changes(db) : -1;
    sqlite3_finalize(stmt);
    return changed;
}

int session_store_purge(sqlite3 *db, long long now) {
    if (db == NULL) return -1;
    static const char *sql =
        "DELETE FROM sessions WHERE expires_at<=?1 OR active=0;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    if (sqlite3_bind_int64(stmt, 1, now) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return -1;
    }
    int step = sqlite3_step(stmt);
    int changed = (step == SQLITE_DONE) ? sqlite3_changes(db) : -1;
    sqlite3_finalize(stmt);
    return changed;
}

int session_store_count_active(sqlite3 *db, long long now) {
    if (db == NULL) return -1;
    static const char *sql =
        "SELECT COUNT(*) FROM sessions WHERE active=1 AND expires_at>?1;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    if (sqlite3_bind_int64(stmt, 1, now) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return -1;
    }
    int count = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return count;
}