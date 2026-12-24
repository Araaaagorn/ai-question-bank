/* In-memory daily limits, transfers and receipt settlement. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "quota.h"

static sqlite3 *db;
static sqlite3_int64 today;
static const AppConfig cfg = { .ai_student_daily_limit = 20, .ai_routing_mode = "teacher" };
static const SessionInfo teacher = { 2, "teacher", "" };
static const SessionInfo student = { 3, "student", "" };
static const SessionInfo admin = { 1, "admin", "" };
#define LIMITS "/api/v1/ai/quotas"
#define DONATE "/api/v1/donations"
#define GIFT "{\"teacher_id\":2,\"amount\":2,\"idempotency_key\":\"once-per-request\"}"

static void sql(const char *str) {
    assert(sqlite3_exec(db, str, NULL, NULL, NULL) == SQLITE_OK);
}
static void request(const SessionInfo *actor, const char *path, const char *data, int status) {
    cJSON *in = data ? cJSON_Parse(data) : NULL, *out = NULL;
    const char *code = NULL;
    assert(!data || in);
    int result = quota_request(db, &cfg, actor, path, in, &out, &code);
    if (result != status) fprintf(stderr, "%s %d %s %s\n", path, result, code, sqlite3_errmsg(db));
    assert(result == status);
    if (status < 400) assert(out);
    cJSON_Delete(in);
    cJSON_Delete(out);
}
static QuotaState check(int user, int question, int offset) {
    QuotaState q;
    int rc = quota_check(db, 2, user, question, today + offset, 20, &q);
    if (rc) fprintf(stderr, "%s\n", sqlite3_errmsg(db));
    assert(!rc);
    return q;
}
static void debit(int user, int id, int question, sqlite3_int64 gift) {
    char cmd[256];
    sql("BEGIN IMMEDIATE");
    snprintf(cmd, sizeof(cmd), "INSERT INTO teacher_ai_charges(id,student_id,teacher_id,day,released)"
        " VALUES(%d,%d,2,%lld,0)", id, user, (long long)today);
    sql(cmd);
    if (user != 2) {
        snprintf(cmd, sizeof(cmd), "INSERT INTO teacher_ai_usage VALUES(%d,2,%lld,1)"
                 " ON CONFLICT DO UPDATE SET used=used+1", user, (long long)today);
        sql(cmd);
    }
    assert(quota_reserve(db, id, question, gift) == 0);
    sql("COMMIT");
}
int main(void) {
    assert(sqlite3_open(":memory:", &db) == SQLITE_OK);
    today = ((sqlite3_int64)time(NULL) + 28800) / 86400;
    sql("CREATE TABLE users(key_name TEXT,value_name TEXT,value TEXT);"
        "INSERT INTO users VALUES('a','id','1'),('a','role','admin'),"
        " ('t','id','2'),('t','role','teacher'),('s','id','3'),('s','role','student');"
        "CREATE TABLE qdata(key_name TEXT,value_name TEXT,value TEXT);"
        "INSERT INTO qdata VALUES('10','teacher_id','2'),('11','teacher_id','2'),('12','teacher_id','4');"
        "CREATE TABLE teacher_ai_credentials(teacher_id INTEGER,enabled INTEGER,owner_key TEXT);"
        "INSERT INTO teacher_ai_credentials VALUES(2,1,'t');"
        "CREATE TABLE teacher_ai_usage(student_id INTEGER,teacher_id INTEGER,day INTEGER,used INTEGER,"
        " PRIMARY KEY(student_id,teacher_id,day));"
        "CREATE TABLE teacher_ai_charges(id INTEGER PRIMARY KEY,student_id INTEGER,teacher_id INTEGER,"
        " day INTEGER,released INTEGER,created_at INTEGER)");
    assert(quota_init(db) == 0 && quota_init(db) == 0);
    assert(check(3,10,0).remaining == 20 && !check(2,10,0).applies);
    request(&student, LIMITS, "{\"scope\":\"teacher\",\"calls\":1}", 403);
    request(&teacher, LIMITS, "{\"scope\":\"pool\",\"calls\":2}", 403);
    request(&teacher, LIMITS, "{\"scope\":\"question\",\"target_id\":12,\"calls\":1}", 404);
    request(&teacher, LIMITS, "{\"scope\":\"teacher\",\"calls\":1}", 200);
    request(&teacher, LIMITS, "{\"scope\":\"student\",\"target_id\":3,\"calls\":3}", 200);
    request(&teacher, LIMITS, "{\"scope\":\"question\",\"target_id\":10,\"calls\":1}", 200);
    request(&admin, LIMITS, "{\"scope\":\"pool\",\"teacher_id\":2,\"calls\":3}", 200);
    assert(check(3,10,0).remaining == 1 && check(3,11,0).remaining == 3);
    request(&student, DONATE, GIFT, 201);
    request(&student, DONATE, GIFT, 200);
    request(&student, DONATE, "{\"teacher_id\":2,\"amount\":1,\"idempotency_key\":\"once-per-request\"}", 409);
    request(&student, DONATE, "{\"teacher_id\":2,\"amount\":2,\"idempotency_key\":\"over-limit\"}", 400);
    assert(check(3,11,0).donated == 2 && check(3,11,0).remaining == 1);
    assert(check(2,11,0).remaining == 3 && check(2,11,0).limit == 3);
    assert(!check(2,11,1).donation && check(3,11,1).remaining == 3);
    debit(2,1,10,check(2,10,0).donation);
    assert(check(2,11,0).remaining == 2 && check(2,11,0).used == 1);
    assert(check(3,10,0).blocked && !check(3,11,0).blocked);
    debit(2,2,11,check(2,11,0).donation);
    assert(!check(2,11,0).donation);
    sql("UPDATE teacher_ai_charges SET released=1 WHERE id=1");
    assert(check(2,10,0).donation && !check(3,10,0).blocked);
    request(&student, DONATE, NULL, 200);
    request(&teacher, "/api/v1/teacher/donation-usage", NULL, 200);
    request(&admin, DONATE, NULL, 403);
    request(&teacher, LIMITS, "{\"scope\":\"student\",\"target_id\":3,\"calls\":10,\"tokens\":5000}", 200);
    debit(3,3,11,0);
    assert(check(3,11,0).blocked);
    cJSON *usage = cJSON_Parse("{\"input_tokens\":42,\"output_tokens\":10}");
    assert(!quota_receipt(db,3,3,"job-1",NULL));
    assert(!quota_receipt(db,0,2,"job-1",usage) && check(3,11,0).blocked);
    assert(!quota_receipt(db,0,3,"job-1",usage) && !check(3,11,0).blocked);
    cJSON_Delete(usage);
    usage = cJSON_Parse("{\"input_tokens\":5000,\"output_tokens\":10}");
    assert(!quota_receipt(db,0,3,"job-1",usage) && !check(3,11,0).blocked);
    cJSON_Delete(usage);
    request(&teacher, LIMITS, "{\"scope\":\"student\",\"target_id\":3,\"calls\":10,\"cents\":1}", 200);
    assert(!check(3,11,0).blocked);
    debit(3,4,11,0);
    assert(check(2,11,0).blocked);
    request(&admin, LIMITS, "{\"scope\":\"pool\",\"teacher_id\":2,\"reset\":true}", 200);
    assert(!check(2,11,0).blocked && check(3,11,0).blocked);
    assert(sqlite3_close(db) == SQLITE_OK);
    puts("PASS: daily quota, shared caps, donation replay, expiry, refund and idempotent token settlement");
    return 0;
}
