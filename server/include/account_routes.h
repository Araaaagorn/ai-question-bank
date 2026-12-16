#ifndef AIQB_ACCOUNT_ROUTES_H
#define AIQB_ACCOUNT_ROUTES_H

#include <microhttpd.h>
#include <sqlite3.h>

enum MHD_Result account_route(struct MHD_Connection *conn, const char *path,
                              const char *method, const char *body, size_t len, sqlite3 *db);

#endif
