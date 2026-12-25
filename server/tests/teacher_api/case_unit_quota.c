#define _POSIX_C_SOURCE 200809L
/* Daily limits, transfers, session revocation and receipt settlement. */
#include <pthread.h>
#include <unistd.h>
#include "session_store.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "quota.h"

static sqlite3 *db;
static char tokens[4][SESSION_TOKEN_LEN+1];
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
static void request_with(const char *token, const SessionInfo *actor,
                         const char *path, const char *data, int status) {
    cJSON *in = data ? cJSON_Parse(data) : NULL, *out = NULL;
    const char *code = NULL;
    assert(!data || in);
    int result = quota_request(db, &cfg, token, actor, path, in, &out, &code);
    if (result != status) fprintf(stderr, "%s %d %s %s\n", path, result, code, sqlite3_errmsg(db));
    assert(result == status);
    if (status < 400) assert(out);
    if (status == 401) assert(!strcmp(code, "UNAUTHORIZED"));
    cJSON_Delete(in);
    cJSON_Delete(out);
}
static void request(const SessionInfo *actor, const char *path, const char *data, int status) {
    request_with(tokens[actor->user_id], actor, path, data, status);
}

static void issue(const SessionInfo *actor) {
    assert(session_create(db, actor->user_id, actor->role, "user",
                          tokens[actor->user_id], SESSION_TOKEN_LEN+1) == 0);
}

/* 两个 WAL 连接争用同一写锁。只有请求确实卡在 BEGIN IMMEDIATE 时才撤销会话。
 * 信号量用条件变量实现，不用 sleep 猜测调度顺序。 */
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t entered = PTHREAD_COND_INITIALIZER;
static int waiting;

static void wait_for(int value) {
    struct timespec deadline;
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 5;
    while (waiting != value)
        assert(pthread_cond_timedwait(&entered, &mutex, &deadline) == 0);
}

static int busy(void *unused, int retries) {
    (void)unused;
    if (retries) return 0;
    pthread_mutex_lock(&mutex);
    waiting = 1;
    pthread_cond_signal(&entered);
    wait_for(0);
    pthread_mutex_unlock(&mutex);
    return 1;
}

static void *write_after_preflight(void *arg) {
    SessionInfo actor;
    const SessionInfo *expected = arg;
    assert(!session_lookup(db, tokens[expected->user_id], &actor));
    assert(actor.user_id == expected->user_id && !strcmp(actor.role, expected->role));
    if (actor.user_id == student.user_id) request(&actor, DONATE, GIFT, 401);
    else request(&actor, LIMITS, "{\"scope\":\"teacher\",\"calls\":9}", 401);
    return NULL;
}

static void revoke_while_waiting(sqlite3 *other, const SessionInfo *actor) {
    assert(sqlite3_exec(other, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK);
    assert(sqlite3_busy_handler(db, busy, NULL) == SQLITE_OK);
    int before = sqlite3_total_changes(db);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, write_after_preflight, (void *)actor));
    pthread_mutex_lock(&mutex);
    wait_for(1);
    /* 改密路径全量撤销，登出路径只删除本次令牌。账号及其角色始终有效。 */
    if (actor == &teacher) assert(session_store_revoke_user(other, actor->user_id) == 1);
    else assert(session_store_delete(other, tokens[actor->user_id]) == 1);
    assert(sqlite3_exec(other, "COMMIT", NULL, NULL, NULL) == SQLITE_OK);
    waiting = 0;
    pthread_cond_signal(&entered);
    pthread_mutex_unlock(&mutex);
    assert(!pthread_join(thread, NULL));
    assert(sqlite3_busy_handler(db, NULL, NULL) == SQLITE_OK);
    assert(sqlite3_get_autocommit(db) && sqlite3_total_changes(db) == before);
    issue(actor);
}

static void previous_day(void) {
    char sql_text[400], payload[300];
    long long expires = (long long)(today * 86400 - 28800);
    snprintf(sql_text, sizeof(sql_text),
             "INSERT INTO ai_donations VALUES(71,3,2,%lld,1,%lld,'previous-day')",
             (long long)(today-1), expires-1);
    sql(sql_text);
    snprintf(payload, sizeof(payload), "{\"teacher_id\":2,\"amount\":1,"
             "\"idempotency_key\":\"previous-day\",\"expires_at\":%lld}", expires);
    cJSON *body = cJSON_Parse(payload), *out = NULL;
    const char *code = NULL;
    int before = sqlite3_total_changes(db);
    assert(body && quota_request(db, &cfg, tokens[3], &student, DONATE, body, &out, &code) == 200);
    const cJSON *gift = cJSON_GetObjectItemCaseSensitive(out, "donation");
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(gift, "id")) == 71);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(gift, "expires_at")) == expires);
    cJSON_Delete(out);
    assert(cJSON_SetValuestring(cJSON_GetObjectItemCaseSensitive(body, "idempotency_key"), "not-sent"));
    assert(quota_request(db, &cfg, tokens[3], &student, DONATE, body, &out, &code) == 409);
    assert(!strcmp(code, "DONATION_EXPIRED") && before == sqlite3_total_changes(db));
    cJSON_Delete(out);
    cJSON_Delete(body);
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
    char path[] = "/tmp/aqb-quota-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    sql("PRAGMA journal_mode=WAL");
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
    assert(session_init(db, 3600) == 0);
    issue(&admin);
    issue(&teacher);
    issue(&student);
    sqlite3 *other = NULL;
    assert(sqlite3_open(path, &other) == SQLITE_OK);
    revoke_while_waiting(other, &teacher);
    revoke_while_waiting(other, &student);
    assert(sqlite3_close(other) == SQLITE_OK);
    request_with(tokens[1], &student, DONATE, GIFT, 401);
    const SessionInfo same_id = { 2, "student", "" };
    request_with(tokens[2], &same_id, DONATE, GIFT, 401);
    sql("UPDATE sessions SET expires_at=0 WHERE user_id=3");
    request(&student, DONATE, GIFT, 401);
    issue(&student);
    previous_day();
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
    assert(unlink(path) == 0);
    puts("PASS: revoked/expired sessions cannot write after lock wait, previous-day retries never debit today");
    puts("PASS: daily quota, shared caps, donation replay, expiry, refund and idempotent token settlement");
    return 0;
}
