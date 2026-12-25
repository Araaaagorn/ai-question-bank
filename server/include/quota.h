#ifndef AIQB_QUOTA_H
#define AIQB_QUOTA_H
#include "config.h"
#include "auth.h"
#include "cJSON.h"

typedef struct {
    int limit, used, donated, applies, blocked, remaining;
    sqlite3_int64 donation;
} QuotaState;

int quota_init(sqlite3 *db);
/* Preflight, debit and readbacks share one snapshot. For debits the caller
 * holds BEGIN IMMEDIATE through both quota_check and quota_reserve. */
int quota_personal(sqlite3 *db, int teacher, int user, sqlite3_int64 day,
                   int default_limit, QuotaState *state);
int quota_check(sqlite3 *db, int teacher, int user, int question, sqlite3_int64 day,
                int default_limit, QuotaState *state);
int quota_reserve(sqlite3 *db, sqlite3_int64 charge, int question, sqlite3_int64 donation);
int quota_receipt(sqlite3 *db, sqlite3_int64 charge, int owner, const char *job, const cJSON *usage);
/* The original bearer token and the identity from preflight must still match
 * in the transaction. Caller owns *out even on error. */
int quota_request(sqlite3 *db, const AppConfig *cfg, const char *token, const SessionInfo *actor,
                  const char *path, const cJSON *body, cJSON **out, const char **code);
#endif
