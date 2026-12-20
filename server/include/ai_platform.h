#ifndef AIQB_AI_PLATFORM_H
#define AIQB_AI_PLATFORM_H
#include <stddef.h>
#include <microhttpd.h>
#include "config.h"
#include "auth.h"
#include "cJSON.h"

/* All returned JSON is owned by the caller. Configuration is immutable after init. */
int ai_platform_init(sqlite3 *db, const AppConfig *cfg);
cJSON *ai_parse(const char *body, size_t length);
const char *ai_text(const cJSON *value, const char *key);
int ai_number(const cJSON *value, const char *key, int fallback);
int ai_sql(sqlite3 *db, const char *sql);
int ai_uuid(char out[37]);
enum MHD_Result ai_reply(struct MHD_Connection *conn, int status, cJSON *body);
enum MHD_Result ai_error(struct MHD_Connection *conn, int status, const char *code);
int ai_internal_authenticated(struct MHD_Connection *conn, const AppConfig *cfg);
/* Effective parameters contain no credential. Return HTTP status and stable error. */
int ai_parameters(sqlite3 *db, int teacher, int question, const char *credential_model,
                  const char *question_type, cJSON **out, const char **code);
int ai_settings_save(sqlite3 *db, int teacher, int question, const cJSON *input,
                      const SessionInfo *user, const char **code);
cJSON *ai_settings_get(sqlite3 *db, int teacher, int question);
const cJSON *ai_platform_config(void);
/* Safety: 0 pass, 1 flag, 2 block, -1 unavailable. Never creates an AI task. */
int ai_moderate(const char *text, const char *scope, cJSON **result);
int ai_submission_check(sqlite3 *db, int teacher, const cJSON *fields,
                         const cJSON *request, cJSON **detail, const char **code);
int ai_submission_mark(sqlite3 *db, int id, int attempt, const cJSON *fields,
                        const cJSON *decision);
enum MHD_Result ai_platform_route(struct MHD_Connection *conn, const char *url,
    const char *method, const char *body, size_t length, const AppConfig *cfg, sqlite3 *db);
#endif
