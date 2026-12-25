#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdio.h>

#include "ai_access.h"
#include "audit.h"
#include "teacher_api.h"

enum { WORKERS = 8, ROUNDS = 24 };
static pthread_barrier_t start;
static const char *path;

#define JOB "\"job_id\":\"11111111-1111-4111-8111-111111111111\""
static const char queued[] = "{" JOB ",\"status\":\"queued\"}";
static const char running[] = "{" JOB ",\"status\":\"running\"}";
static const char completed[] = "{" JOB ",\"status\":\"succeeded\",\"reply\":\"private-reply\","
    "\"usage\":{\"input_tokens\":0,\"output_tokens\":27}}";
static const char failed[] = "{\"job_id\":\"22222222-2222-4222-8222-222222222222\","
    "\"status\":\"failed\",\"error\":\"private-error\",\"usage\":{\"input_tokens\":-7,\"output_tokens\":0.5}}";
static const char cancelled[] = "{\"job_id\":\"33333333-3333-4333-8333-333333333333\","
    "\"status\":\"cancelled\"}";

static void exec_sql(sqlite3 *db, const char *sql) {
    assert(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
}

static int scalar(sqlite3 *db, const char *sql) {
    sqlite3_stmt *s = NULL;
    assert(sqlite3_prepare_v2(db, sql, -1, &s, NULL) == SQLITE_OK);
    assert(sqlite3_step(s) == SQLITE_ROW);
    int n = sqlite3_column_int(s, 0);
    assert(sqlite3_finalize(s) == SQLITE_OK);
    return n;
}

static void *worker(void *unused) {
    (void)unused;
    sqlite3 *db = NULL;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    assert(sqlite3_busy_timeout(db, 5000) == SQLITE_OK);
    int rc = pthread_barrier_wait(&start);
    assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
    assert(audit_init(db) == 0);
    assert(audit_chat(db, 3, "POST", 202, queued) == 0);
    for (int i = 0; i < ROUNDS; i++) {
        assert(audit_chat(db, 3, "GET", 200, completed) == 0);
        assert(audit_chat(db, 3, "GET", 200, failed) == 0);
        assert(audit_chat(db, 3, "DELETE", 200, cancelled) == 0);
        assert(audit_record(db, 4, "exams", "update", "88", 200) == 0);
    }
    assert(sqlite3_close(db) == SQLITE_OK);
    return NULL;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    path = argv[1];
    sqlite3 *db = NULL;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    exec_sql(db, "PRAGMA journal_mode=WAL");
    assert(ai_access_init(db) == 0);
    assert(audit_init(db) == -1 && sqlite3_get_autocommit(db));
    assert(scalar(db, "SELECT count(*) FROM sqlite_schema WHERE name='audit_logs'") == 0);
    assert(teacher_api_init(db) == 0);
    exec_sql(db,
        "INSERT INTO ai_access_audit VALUES(1,3,'private-name','grant',NULL,'private-operator','private-reason',123);"
        "INSERT INTO teacher_ai_audit VALUES(1,2,1,'configure_or_enable',123);");

    pthread_t workers[WORKERS];
    assert(pthread_barrier_init(&start, NULL, WORKERS) == 0);
    for (int i = 0; i < WORKERS; i++) assert(pthread_create(&workers[i], NULL, worker, NULL) == 0);
    for (int i = 0; i < WORKERS; i++) assert(pthread_join(workers[i], NULL) == 0);
    assert(pthread_barrier_destroy(&start) == 0);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE module='exams' AND actor_id=4 AND target_id='88'") ==
           WORKERS * ROUNDS);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE module='ai'") == 4);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE action='succeeded' AND result='success' "
                      "AND input_tokens=0 AND output_tokens=27 AND target_id=request_id") == 1);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE action IN('failed','cancelled') "
                      "AND result='failure' AND input_tokens IS NULL AND output_tokens IS NULL") == 2);

    /* 已观察过的回执、运行中的轮询和失败的查询不能申请写锁。 */
    exec_sql(db, "PRAGMA query_only=ON");
    assert(audit_chat(db, 3, "GET", 200, completed) == 0);
    assert(audit_chat(db, 3, "GET", 200, running) == 0);
    assert(audit_chat(db, 3, "GET", 404, NULL) == 0);
    exec_sql(db, "PRAGMA query_only=OFF");
    assert(audit_chat(db, 3, "POST", 403, NULL) == 0);
    assert(audit_record(db, 0, "auth", "login", NULL, 401) == 0);
    assert(audit_record(db, 3, "users", "create", "private-name", 201) == -1);
    assert(audit_record(db, 3, "exports", "create", NULL, 201) == 0);
    assert(audit_record(db, 3, "exports", "retry", NULL, 400) == 0);
    assert(audit_record(db, 3, "unknown_module", "create", NULL, 201) == -1);
    assert(audit_record(db, 3, "exports", "retry", "private-name", 400) == -1);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE module='exports' AND actor_id=3 "
                      "AND target_id IS NULL AND action='create' AND result='success'") == 1);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE module='exports' AND actor_id=3 "
                      "AND target_id IS NULL AND action='retry' AND result='failure'") == 1);
    assert(audit_record(db, 2, "questions", "review", "9223372036854775807", 404) == 0);
    assert(audit_record(db, 2, "questions", "review", "9223372036854775808", 404) == -1);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE target_id='9223372036854775807'") == 1);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE actor_id IS NULL AND action='login' "
                      "AND result='failure' AND target_id IS NULL") == 1);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE action='submit' AND result='failure'") == 1);

    exec_sql(db, "BEGIN; INSERT INTO teacher_ai_audit VALUES(2,2,2,'disable',456); ROLLBACK;");
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE created_at=456") == 0);
    exec_sql(db,
        "INSERT INTO teacher_ai_audit VALUES(2,2,2,'disable',456);"
        "INSERT INTO ai_access_audit VALUES(2,3,'private-name','revoke',NULL,'private-operator','private-reason',456);"
        "INSERT INTO teacher_ai_audit VALUES(3,2,3,'private-action',789);");
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE created_at=456") == 2);
    assert(audit_init(db) == 0);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE created_at=123") == 2);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE module='ai_access' AND actor_id IS NULL "
                      "AND target_id='3' AND action IN('grant','revoke')") == 2);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE module='teacher_api' AND actor_id=2 "
                      "AND target_id='2' AND action IN('configure_or_enable','disable','unknown')") == 3);
    assert(scalar(db, "SELECT count(*) FROM audit_logs WHERE module||action||coalesce(target_id,'')||request_id "
                      "LIKE '%private-%'") == 0);
    assert(sqlite3_close(db) == SQLITE_OK);
    puts("PASS: concurrent audit migration, transactional triggers, redaction, terminal AI usage and read-only repeats");
    return 0;
}
