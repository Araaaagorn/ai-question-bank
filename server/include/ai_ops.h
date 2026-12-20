#ifndef AIQB_AI_OPS_H
#define AIQB_AI_OPS_H
#include "ai_platform.h"
int ai_ops_init(sqlite3 *db,const AppConfig *cfg);
enum MHD_Result ai_ops_route(struct MHD_Connection *conn,const char *url,const char *method,
    const char *body,size_t length,const AppConfig *cfg,sqlite3 *db);
#endif
