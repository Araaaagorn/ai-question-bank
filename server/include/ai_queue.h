#ifndef AIQB_AI_QUEUE_H
#define AIQB_AI_QUEUE_H
#include "ai_platform.h"
int ai_queue_init(sqlite3 *db);
enum MHD_Result ai_queue_public(struct MHD_Connection *conn,const char *url,const char *method,
    const char *body,size_t length,const AppConfig *cfg,sqlite3 *db,const SessionInfo *user);
enum MHD_Result ai_queue_internal(struct MHD_Connection *conn,const char *url,const char *method,
    const char *body,size_t length,const AppConfig *cfg,sqlite3 *db);
int ai_queue_expire(sqlite3 *db,const AppConfig *cfg);
cJSON *ai_queue_stats(sqlite3 *db);
#endif
