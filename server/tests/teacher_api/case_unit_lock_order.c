#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "teacher_api.h"
#include "kv_store.h"

#ifdef AI_LOCK_TEST_LEGACY
#define RESOLVE_TXN teacher_api_resolve
#define REFUND_TXN teacher_api_refund
#else
#define RESOLVE_TXN teacher_api_resolve_in_transaction
#define REFUND_TXN teacher_api_refund_in_transaction
#endif

static pthread_mutex_t gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t entered=PTHREAD_COND_INITIALIZER;
static int writer_at_begin;
static sqlite3 *writer_db;
static const char *writer_error;
static AppConfig cfg={
    .ai_key_encryption_key="0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
    .ai_student_daily_limit=100
};
static void sql(sqlite3 *db,const char *query) { assert(sqlite3_exec(db,query,NULL,NULL,NULL)==SQLITE_OK); }
static int trace(unsigned type,void *context,void *statement,void *unused) {
    (void)context; (void)unused;
    const char *query=sqlite3_sql(statement);
    if (type==SQLITE_TRACE_STMT && query && !strcmp(query,"BEGIN IMMEDIATE")) {
        /* teacher_api_save already owns g_teacher_txn_lock here. The other
         * connection owns SQLite's writer; signal before SQLite starts waiting. */
        pthread_mutex_lock(&gate); writer_at_begin=1;
        pthread_cond_signal(&entered); pthread_mutex_unlock(&gate);
    }
    return 0;
}
static void *save(void *unused) {
    (void)unused;
    writer_error=teacher_api_save(&cfg,writer_db,2,"test-only-replacement-teacher-key","deepseek-flash",1);
    return NULL;
}
int main(void) {
    char path[]="/tmp/aqb-lock-order-XXXXXX";
    int file=mkstemp(path); assert(file>=0); close(file);
    sqlite3 *db=NULL;
    assert(sqlite3_open(path,&db)==SQLITE_OK);
    sql(db,"PRAGMA journal_mode=WAL;");
    assert(sqlite3_busy_timeout(db,2500)==SQLITE_OK);
    assert(kv_init(db)==0 && teacher_api_init(db)==0);
    assert(kv_set(db,"users","teacher","id","2")==0);
    assert(kv_set(db,"users","teacher","role","teacher")==0);
    assert(kv_set(db,"users","student","id","3")==0);
    assert(kv_set(db,"users","student","role","student")==0);
    assert(kv_set(db,"qdata","10","teacher_id","2")==0);
    assert(teacher_api_save(&cfg,db,2,"test-only-initial-teacher-key","deepseek-flash",1)==NULL);
    TeacherExecution execution={0}; cJSON *access=NULL;
#ifndef AI_LOCK_TEST_LEGACY
    assert(RESOLVE_TXN(&cfg,db,3,"student",10,1,&execution,&access)!=NULL);
    assert(REFUND_TXN(db,123)==-1 && sqlite3_get_autocommit(db));
#endif
    assert(sqlite3_open(path,&writer_db)==SQLITE_OK);
    assert(sqlite3_busy_timeout(writer_db,2500)==SQLITE_OK);
    assert(sqlite3_trace_v2(writer_db,SQLITE_TRACE_STMT,trace,NULL)==SQLITE_OK);
    sql(db,"BEGIN IMMEDIATE");
    pthread_t thread;
    assert(pthread_create(&thread,NULL,save,NULL)==0);
    struct timespec deadline; assert(clock_gettime(CLOCK_REALTIME,&deadline)==0); deadline.tv_sec+=5;
    pthread_mutex_lock(&gate);
    while (!writer_at_begin) assert(pthread_cond_timedwait(&entered,&gate,&deadline)==0);
    pthread_mutex_unlock(&gate);
    struct timespec before,after;
    assert(clock_gettime(CLOCK_MONOTONIC,&before)==0);
    assert(RESOLVE_TXN(&cfg,db,3,"student",10,1,&execution,&access)==NULL);
    assert(execution.charge_id>0 && REFUND_TXN(db,execution.charge_id)==0);
    assert(REFUND_TXN(db,execution.charge_id)==0); /* refund remains idempotent in outer txn */
    teacher_api_clear(&execution); cJSON_Delete(access);
    assert(!sqlite3_get_autocommit(db));
    sql(db,"COMMIT");
    assert(clock_gettime(CLOCK_MONOTONIC,&after)==0);
    assert(pthread_join(thread,NULL)==0);
    /* Old code waits the full busy timeout while the save fails. New code lets
     * the caller finish, releasing SQLite so save succeeds without a retry. */
    assert(writer_error==NULL);
    double elapsed=(after.tv_sec-before.tv_sec)*1000.0+(after.tv_nsec-before.tv_nsec)/1000000.0;
    assert(elapsed<2000);
    sqlite3_stmt *s=NULL;
    assert(sqlite3_prepare_v2(db,"SELECT sum(used) FROM teacher_ai_usage",-1,&s,NULL)==SQLITE_OK);
    assert(sqlite3_step(s)==SQLITE_ROW && sqlite3_column_int(s,0)==0); sqlite3_finalize(s);
    assert(sqlite3_prepare_v2(db,"SELECT version FROM teacher_ai_credentials WHERE teacher_id=2",-1,&s,NULL)==SQLITE_OK);
    assert(sqlite3_step(s)==SQLITE_ROW && sqlite3_column_int(s,0)==2); sqlite3_finalize(s);
    sqlite3_close(writer_db); sqlite3_close(db); unlink(path);
    puts("PASS: caller-owned debit/refund progresses while save holds mutex and waits SQLite; no ABBA or duplicate refund");
    return 0;
}
