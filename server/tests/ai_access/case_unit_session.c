#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sqlite3.h>
#include "auth.h"
#include "session_store.h"

static int fail_source = 1;
static unsigned char nonce = 0x11;
static int calls;
int __wrap_RAND_bytes(unsigned char *buffer, int count) {
    calls++;
    if (fail_source) return 0;
    memset(buffer,nonce,(size_t)count); return 1;
}
int main(void) {
    /* T2-A：会话已迁到 SQLite sessions 表，单元测试用内存库跑同一套语义。 */
    sqlite3 *db = NULL;
    assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
    assert(session_init(db, SESSION_TTL_SECONDS_DEFAULT) == 0);

    assert(sqlite3_exec(db, "CREATE TABLE users(key_name TEXT,value_name TEXT,value TEXT);"
                            "INSERT INTO users VALUES ('a','id','1'),('a','role','student'),"
                            "('b','id','2'),('b','role','student')", NULL, NULL, NULL) == SQLITE_OK);
    char first_buf[SESSION_TOKEN_LEN + 1];
    /* 随机源失败 → 拒绝创建 */
    assert(session_create(db, 1, "student", "first", first_buf, sizeof(first_buf)) != 0);
    fail_source = 0;
    assert(session_create(db, 1, "student", "first", first_buf, sizeof(first_buf)) == 0);
    assert(strlen(first_buf) == SESSION_TOKEN_LEN);
    char saved[SESSION_TOKEN_LEN + 1]; memcpy(saved, first_buf, sizeof(saved));
    int before = calls;
    /* nonce 不变 → 每次生成同一 token → 5 次碰撞耗尽后拒绝 */
    char collision_buf[SESSION_TOKEN_LEN + 1];
    assert(session_create(db, 2, "student", "collision", collision_buf, sizeof(collision_buf)) != 0 && calls - before == 5);
    /* 值拷贝语义：lookup 把身份拷贝进调用方结构 */
    SessionInfo info;
    assert(session_lookup(db, saved, &info) == 0 && info.user_id == 1);
    assert(strcmp(info.role, "student") == 0 && strcmp(info.name, "first") == 0);
    nonce = 0x22;
    char second_buf[SESSION_TOKEN_LEN + 1];
    assert(session_create(db, 2, "student", "second", second_buf, sizeof(second_buf)) == 0);
    assert(strcmp(saved, second_buf) != 0);
    SessionInfo info2;
    assert(session_lookup(db, second_buf, &info2) == 0 && info2.user_id == 2);
    /* 即使旧库中残留会话，禁用和过期角色也不能通过鉴权。 */
    assert(sqlite3_exec(db, "INSERT INTO users VALUES('a','status','disabled')", NULL, NULL, NULL) == SQLITE_OK);
    assert(session_lookup(db, saved, &info) != 0);
    assert(sqlite3_exec(db, "UPDATE users SET value='active' WHERE value_name='status';"
                            "UPDATE users SET value='teacher' WHERE key_name='a' AND value_name='role'",
                            NULL, NULL, NULL) == SQLITE_OK);
    assert(session_lookup(db, saved, &info) != 0);
    /* 登出后立即失效（跨实例共享的同一张表） */
    session_destroy(db, saved);
    SessionInfo info3;
    assert(session_lookup(db, saved, &info3) != 0);
    assert(session_count_active(db) == 1);

    /* 过期语义：过期行查不出来，并被惰性置为 active=0（对应旧 session_validate 副作用） */
    assert(session_store_insert(db, "expiredtoken", 3, "student", "e", 0, 1) == 1);
    SessionInfo expired;
    assert(session_lookup(db, "expiredtoken", &expired) != 0);
    int uid = 0; char role[16], name[64];
    assert(session_store_read(db, "expiredtoken", 100, &uid, role, sizeof(role), name, sizeof(name)) == 0);
    assert(session_store_count_active(db, 100) == 1); /* 只剩 second_buf */
    assert(session_store_purge(db, 100) >= 1);
    assert(session_store_count_active(db, 100) == 1);

    sqlite3_close(db);
    puts("PASS: 随机源失败和碰撞耗尽时拒绝创建，会话格式/身份及登出保持兼容");
    return 0;
}