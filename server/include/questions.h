#ifndef AIQB_QUESTIONS_H
#define AIQB_QUESTIONS_H
#include <sqlite3.h>
#include "cJSON.h"

/* 下列读写均使用当前请求的连接；调用者负责事务，更新须在读旧值前取得写锁。
 * question_read 只返回生效题，成功后 *out 由调用者 cJSON_Delete。 */
int question_read(sqlite3 *db, int id, cJSON **out, int *version, int *owner);
int question_list(sqlite3 *db, cJSON *array);
int question_prepare(const cJSON *input, const cJSON *base, cJSON **out, const char **error);
int question_write(sqlite3 *db, int id, const cJSON *fields, int version,
                   int owner, int submitter, int reviewer);
int question_bind(sqlite3_stmt *st, const cJSON *fields);
cJSON *question_fields(const cJSON *source);

#endif
