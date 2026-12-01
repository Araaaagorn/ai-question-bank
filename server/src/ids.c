#define _POSIX_C_SOURCE 200809L

#include <stddef.h>

#include <sqlite3.h>

#include "ids.h"

/* 基于 counters(name TEXT PRIMARY KEY, value INTEGER) 表的原子自增。
 * 单条 UPSERT ... RETURNING 由 SQLite 写锁保证原子性：并发调用各自
 * 串行执行该语句，返回互不相同的 value。
 * 要求 SQLite >= 3.35（RETURNING 支持，T0-3 D4 允许的方案）。 */
int id_next(sqlite3 *db, const char *namespace, int *out_id) {
    if (db == NULL || namespace == NULL || namespace[0] == '\0' || out_id == NULL)
        return -1;

    char *err = NULL;
    if (sqlite3_exec(db,
            "CREATE TABLE IF NOT EXISTS counters ("
            "name TEXT PRIMARY KEY, value INTEGER NOT NULL)",
            NULL, NULL, &err) != SQLITE_OK) {
        if (err) sqlite3_free(err);
        return -1;
    }

    const char *sql =
        "INSERT INTO counters(name, value) VALUES(?1, 1) "
        "ON CONFLICT(name) DO UPDATE SET value = value + 1 "
        "RETURNING value";

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, namespace, -1, SQLITE_TRANSIENT);

    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        *out_id = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
        return 0;
    }
    sqlite3_finalize(st);
    return -1;
}
