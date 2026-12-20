#ifndef AIQB_TEACHER_API_H
#define AIQB_TEACHER_API_H
#include "config.h"
#include "cJSON.h"

typedef struct {
    int teacher_id;
    int version;
    char api_key[513];
    char model[129];
    sqlite3_int64 charge_id;
} TeacherExecution;

int teacher_api_init(sqlite3 *db);
/* NULL成功，否则稳定错误code；db 为调用方传入的独占连接（T1-A），无额外C数据库连接。 */
const char *teacher_api_metadata(const AppConfig *cfg, sqlite3 *db, int teacher, cJSON **out);
const char *teacher_api_save(const AppConfig *cfg, sqlite3 *db, int teacher, const char *key, const char *model, int enabled);
const char *teacher_api_toggle(const AppConfig *cfg, sqlite3 *db, int teacher, int enabled);
const char *teacher_api_resolve(const AppConfig *cfg, sqlite3 *db, int user, const char *role, int question,
                               int charge, TeacherExecution *execution, cJSON **access);
int teacher_api_refund(sqlite3 *db, sqlite3_int64 charge_id);
/* Explicit caller-owned transaction API. db must be an exclusive pool connection
 * with BEGIN IMMEDIATE already held by this thread. These functions never take
 * g_teacher_txn_lock or BEGIN/COMMIT/ROLLBACK; the caller rolls back on failure.
 * Do not call standalone helpers above from an existing transaction. */
const char *teacher_api_resolve_in_transaction(const AppConfig *cfg, sqlite3 *db, int user,
    const char *role, int question, int charge, TeacherExecution *execution, cJSON **access);
int teacher_api_refund_in_transaction(sqlite3 *db, sqlite3_int64 charge_id);
/* Read-only isolated restore verification; no secrets returned or printed. */
int teacher_api_verify_all(const AppConfig *cfg, sqlite3 *db);
/* 用量只读聚合：teacher>0 该教师视图，teacher=0 全局视图（管理员）。成功返回 NULL，*out 由调用者 cJSON_Delete。 */
const char *teacher_api_usage(sqlite3 *db, int teacher, cJSON **out);
void teacher_api_clear(TeacherExecution *execution);
void teacher_api_clear_request(cJSON *request);
int teacher_api_error_status(const char *code);
#endif
