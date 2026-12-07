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

    /* 仅当该 namespace 的 counter 尚不存在时，才执行一次「对齐既有数据最大 ID」的
     * 初始化，避免每次取号都对整张表做 MAX 全表扫描。
     * 首次初始化仍由 INSERT OR IGNORE 保证并发安全：多线程同时首取号时只有一个
     * 能写入初始值，其余被 IGNORE，随后各自原子自增，不会重复、覆盖或丢失计数。 */
    int counter_exists = 0;
    {
        sqlite3_stmt *chk_counter = NULL;
        if (sqlite3_prepare_v2(db,
                "SELECT 1 FROM counters WHERE name = ?1",
                -1, &chk_counter, NULL) == SQLITE_OK) {
            sqlite3_bind_text(chk_counter, 1, namespace, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(chk_counter) == SQLITE_ROW) counter_exists = 1;
            sqlite3_finalize(chk_counter);
        }
    }

    if (!counter_exists) {
        /* 首次为某 namespace 取号时，把计数器对齐到该表已有数据的最大 ID，
         * 避免与种子账号（users id=1..3）、种子题目（qdata id=1..5）等既有记录撞号。
         * kv 表的 ID 有两种存放方式：
         *   - qdata/edata：数字 key_name 即 ID；
         *   - users：key_name 是用户名，ID 存在 value_name='id' 的 value 里。
         * 用 UNION ALL 同时覆盖两种情况；表不存在时保持从 1 开始。 */
        char *check = sqlite3_mprintf(
            "SELECT count(*) FROM sqlite_master WHERE type='table' AND name=%Q",
            namespace);
        if (check == NULL) return -1;
        sqlite3_stmt *chk_st = NULL;
        int exists = 0;
        if (sqlite3_prepare_v2(db, check, -1, &chk_st, NULL) == SQLITE_OK &&
            sqlite3_step(chk_st) == SQLITE_ROW &&
            sqlite3_column_int(chk_st, 0) > 0) {
            exists = 1;
        }
        sqlite3_finalize(chk_st);
        sqlite3_free(check);

        if (exists) {
            char *init = sqlite3_mprintf(
                "INSERT OR IGNORE INTO counters(name, value) "
                "SELECT %Q, COALESCE((SELECT MAX(v) FROM ("
                "  SELECT CAST(key_name AS INTEGER) AS v FROM %w"
                "  UNION ALL"
                "  SELECT CAST(value AS INTEGER) AS v FROM %w "
                "  WHERE value_name = 'id'"
                ")), 0)",
                namespace, namespace, namespace);
            if (init == NULL) return -1;
            int rc = sqlite3_exec(db, init, NULL, NULL, &err);
            sqlite3_free(init);
            if (rc != SQLITE_OK) {
                if (err) sqlite3_free(err);
                return -1;
            }
        }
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
