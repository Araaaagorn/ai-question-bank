#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "accounts.h"
#include "ai_access.h"
#include "audit.h"
#include "auth.h"
#include "db.h"
#include "kv_store.h"
#include "password.h"
#include "teacher_api.h"

/* 与旧版库中 SHA-256(固定盐 || 密码) 相同的测试向量。 */
static const char sample[] = "Legacy42";
static const char legacy_hash[] =
    "dc726aa698e75d63c70907076e40fdcbede43aff250b0e94a4d4626c957e06dd";

static int fail_at;
static int calls;
int __real_RAND_bytes(unsigned char *buf, int count);
int __wrap_RAND_bytes(unsigned char *buf, int count) {
    if (++calls == fail_at) return 0;
    return __real_RAND_bytes(buf, count);
}

static void check_hashes(void) {
    char first[PASSWORD_HASH_CAP], second[PASSWORD_HASH_CAP];
    int legacy = 0;
    assert(password_verify(sample, legacy_hash, &legacy) == 1 && legacy);
    assert(password_verify("wrong", legacy_hash, &legacy) == 0);
    assert(password_verify(sample, "broken", &legacy) == -1);
    calls = 0;
    fail_at = 1;
    assert(password_encode(sample, first) == -1);
    fail_at = 0;
    assert(password_encode(sample, first) == 0);
    assert(password_encode(sample, second) == 0);
    assert(strncmp(first, "$argon2id$", 10) == 0 && strcmp(first, second) != 0);
    assert(password_verify(sample, first, &legacy) == 1 && !legacy);
    assert(password_verify(sample, second, &legacy) == 1 && !legacy);
    assert(password_verify("wrong", first, &legacy) == 0);
}

static void check_login(sqlite3 *db) {
    assert(db_create_user(db, "legacy", legacy_hash, "student") == 0);
    /* 第一次随机调用生成盐，第二次生成 token。两处失败均须保留原值。 */
    for (fail_at = 1; fail_at <= 2; fail_at++) {
        calls = 0;
        cJSON *response = cJSON_CreateObject();
        assert(response && account_login(db, "legacy", sample, response) == 500);
        assert(calls == fail_at && !cJSON_HasObjectItem(response, "token"));
        assert(sqlite3_get_autocommit(db) && session_count_active(db) == 0);
        char *stored = db_query_password_hash(db, "legacy");
        assert(stored && strcmp(stored, legacy_hash) == 0);
        free(stored);
        cJSON_Delete(response);
    }
    fail_at = 0;
    cJSON *response = cJSON_CreateObject();
    assert(response && account_login(db, "legacy", sample, response) == 200);
    assert(cJSON_HasObjectItem(response, "token") && session_count_active(db) == 1);
    char *stored = db_query_password_hash(db, "legacy");
    int legacy = 1;
    assert(stored && password_verify(sample, stored, &legacy) == 1 && !legacy);
    free(stored);
    cJSON_Delete(response);
}

int main(void) {
    check_hashes();
    sqlite3 *db = NULL;
    assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
    assert(kv_init(db) == 0 && session_init(db, SESSION_TTL_SECONDS_DEFAULT) == 0);
    assert(ai_access_init(db) == 0 && teacher_api_init(db) == 0 && audit_init(db) == 0);
    check_login(db);
    assert(sqlite3_close(db) == SQLITE_OK);
    puts("PASS: Argon2id 随机盐、旧密码校验、随机源异常时升级回滚与会话拒签");
    return 0;
}
