#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ai_ops.h"
#include "ai_queue.h"

static int prepare(sqlite3 *db,sqlite3_stmt **s,const char *sql) { return sqlite3_prepare_v2(db,sql,-1,s,NULL)==SQLITE_OK ? 0 : -1; }
static void text(sqlite3_stmt *s,int i,const char *v) { sqlite3_bind_text(s,i,v,-1,SQLITE_TRANSIENT); }
static int finish(sqlite3_stmt *s) { int rc=sqlite3_step(s); sqlite3_finalize(s); return rc==SQLITE_DONE ? 0 : -1; }
int ai_ops_init(sqlite3 *db,const AppConfig *cfg) {
    if (ai_sql(db,
        "CREATE TABLE IF NOT EXISTS ai_instance_samples(instance TEXT PRIMARY KEY,service TEXT NOT NULL,alive INTEGER NOT NULL,"
        "queued INTEGER NOT NULL CHECK(queued>=0),running INTEGER NOT NULL CHECK(running>=0),uptime INTEGER NOT NULL CHECK(uptime>=0),"
        "seen_at INTEGER NOT NULL,boot TEXT NOT NULL);"
        "CREATE TABLE IF NOT EXISTS ai_alert_states(fingerprint TEXT PRIMARY KEY,active INTEGER NOT NULL,generation INTEGER NOT NULL,changed_at INTEGER NOT NULL);"
        "CREATE TABLE IF NOT EXISTS ai_alert_outbox(id TEXT PRIMARY KEY,fingerprint TEXT NOT NULL,state TEXT NOT NULL,"
        "created_at INTEGER NOT NULL,delivered INTEGER NOT NULL DEFAULT 0,lease TEXT,lease_until INTEGER);")) return -1;
    sqlite3_stmt *s=NULL;
    if (prepare(db,&s,"INSERT INTO ai_runtime_config VALUES(?,?,strftime('%s','now')) ON CONFLICT(version) DO UPDATE SET master_key_id=excluded.master_key_id,seen_at=excluded.seen_at")) return -1;
    text(s,1,ai_text(ai_platform_config(),"version")); text(s,2,cfg->ai_master_key_id); return finish(s);
}
static int alert(sqlite3 *db,const char *fingerprint,int active) {
    sqlite3_stmt *s=NULL; int exists=0,previous=0,generation=0;
    if (prepare(db,&s,"SELECT active,generation FROM ai_alert_states WHERE fingerprint=?")) return -1;
    text(s,1,fingerprint); int rc=sqlite3_step(s);
    if (rc==SQLITE_ROW) { exists=1; previous=sqlite3_column_int(s,0); generation=sqlite3_column_int(s,1); }
    sqlite3_finalize(s); if (rc!=SQLITE_ROW && rc!=SQLITE_DONE) return -1;
    if (exists && previous==active) return 0;
    if (prepare(db,&s,"INSERT INTO ai_alert_states VALUES(?,?,?,strftime('%s','now')) ON CONFLICT(fingerprint) DO UPDATE SET active=excluded.active,generation=excluded.generation,changed_at=excluded.changed_at")) return -1;
    text(s,1,fingerprint); sqlite3_bind_int(s,2,active); sqlite3_bind_int(s,3,generation+1); if (finish(s)) return -1;
    if (!exists && !active) return 0; /* First healthy observation is not a recovery. */
    char id[37]; if (ai_uuid(id)) return -1;
    if (prepare(db,&s,"INSERT INTO ai_alert_outbox(id,fingerprint,state,created_at) VALUES(?,?,?,strftime('%s','now'))")) return -1;
    text(s,1,id); text(s,2,fingerprint); text(s,3,active ? "firing" : "resolved"); return finish(s);
}
static int threshold(const char *name,int fallback) {
    const char *v=getenv(name); if (!v) return fallback;
    char *end=NULL; long n=strtol(v,&end,10); return end && !*end && n>0 && n<10000000 ? (int)n : fallback;
}
static int sample(sqlite3 *db,const cJSON *v) {
    const char *id=ai_text(v,"instance"),*service=ai_text(v,"service"),*boot=ai_text(v,"boot_id");
    const cJSON *alive=cJSON_GetObjectItemCaseSensitive(v,"alive");
    int queued=ai_number(v,"queued",-1),running=ai_number(v,"running",-1),uptime=ai_number(v,"uptime_s",-1);
    if (!id || !*id || strlen(id)>100 || !service || (strcmp(service,"c") && strcmp(service,"pi")) ||
        !boot || strlen(boot)>100 || !cJSON_IsBool(alive) || queued<0 || running<0 || uptime<0) return 400;
    sqlite3_stmt *s=NULL;
    if (prepare(db,&s,"INSERT INTO ai_instance_samples VALUES(?,?,?,?,?,?,strftime('%s','now'),?) ON CONFLICT(instance) DO UPDATE SET "
        "service=excluded.service,alive=excluded.alive,queued=excluded.queued,running=excluded.running,uptime=excluded.uptime,seen_at=excluded.seen_at,boot=excluded.boot")) return 503;
    text(s,1,id); text(s,2,service); sqlite3_bind_int(s,3,cJSON_IsTrue(alive)); sqlite3_bind_int(s,4,queued);
    sqlite3_bind_int(s,5,running); sqlite3_bind_int(s,6,uptime); text(s,7,boot); if (finish(s)) return 503;
    char fingerprint[160]; snprintf(fingerprint,sizeof(fingerprint),"%s:down",id);
    if (alert(db,fingerprint,!cJSON_IsTrue(alive))) return 503;
    snprintf(fingerprint,sizeof(fingerprint),"%s:queue",id);
    /* An offline sample does not resolve a pre-existing queue alert. */
    if (cJSON_IsTrue(alive) && alert(db,fingerprint,queued>=threshold("AI_ALERT_QUEUE_THRESHOLD",32))) return 503;
    cJSON *stats=ai_queue_stats(db);
    if (!stats) return 503;
    int count=ai_number(stats,"succeeded_24h",0)+ai_number(stats,"failed_24h",0);
    const cJSON *rate=cJSON_GetObjectItemCaseSensitive(stats,"error_rate_24h");
    const cJSON *latency=cJSON_GetObjectItemCaseSensitive(stats,"latency_avg_ms_24h");
    int errors=count>=threshold("AI_ALERT_MIN_CALLS",20) && rate && rate->valuedouble*100>=threshold("AI_ALERT_ERROR_PERCENT",20);
    int slow=count>=threshold("AI_ALERT_MIN_CALLS",20) && latency && latency->valuedouble>=threshold("AI_ALERT_LATENCY_MS",30000);
    int ok=alert(db,"global:error_rate",errors) || alert(db,"global:latency",slow); cJSON_Delete(stats); return ok ? 503 : 200;
}
static cJSON *dashboard(sqlite3 *db,const AppConfig *cfg) {
    sqlite3_stmt *s=NULL; cJSON *v=cJSON_CreateObject();
    cJSON_AddNumberToObject(v,"now",(double)time(NULL)); cJSON_AddStringToObject(v,"transport",cfg->ai_streams ? "streams" : "http");
    cJSON_AddStringToObject(v,"config_version",ai_text(ai_platform_config(),"version"));
    cJSON_AddStringToObject(v,"statistics_scope",cfg->ai_streams ? "durable_jobs" : "durable_jobs_only_legacy_http_not_included");
    cJSON *stats=ai_queue_stats(db); if (!stats) { cJSON_Delete(v); return NULL; } cJSON_AddItemToObject(v,"ai",stats);
    cJSON *instances=cJSON_AddArrayToObject(v,"instances");
    if (prepare(db,&s,"SELECT instance,service,alive,queued,running,uptime,seen_at,boot FROM ai_instance_samples ORDER BY instance")) { cJSON_Delete(v); return NULL; }
    int rc;
    while ((rc=sqlite3_step(s))==SQLITE_ROW) {
        cJSON *p=cJSON_CreateObject(); cJSON_AddStringToObject(p,"instance",(const char *)sqlite3_column_text(s,0));
        cJSON_AddStringToObject(p,"service",(const char *)sqlite3_column_text(s,1));
        sqlite3_int64 seen=sqlite3_column_int64(s,6);
        cJSON_AddBoolToObject(p,"alive",sqlite3_column_int(s,2) && seen>=(sqlite3_int64)time(NULL)-threshold("AI_MONITOR_STALE_SECONDS",30));
        cJSON_AddNumberToObject(p,"queued",sqlite3_column_int(s,3)); cJSON_AddNumberToObject(p,"running",sqlite3_column_int(s,4));
        cJSON_AddNumberToObject(p,"uptime_s",sqlite3_column_int(s,5)); cJSON_AddNumberToObject(p,"seen_at",(double)seen);
        cJSON_AddStringToObject(p,"boot_id",(const char *)sqlite3_column_text(s,7)); cJSON_AddItemToArray(instances,p);
    }
    sqlite3_finalize(s); if (rc!=SQLITE_DONE) { cJSON_Delete(v); return NULL; }
    cJSON *alerts=cJSON_AddArrayToObject(v,"alerts");
    if (prepare(db,&s,"SELECT fingerprint,active,generation,changed_at FROM ai_alert_states WHERE active=1 ORDER BY fingerprint")) { cJSON_Delete(v); return NULL; }
    while ((rc=sqlite3_step(s))==SQLITE_ROW) {
        cJSON *p=cJSON_CreateObject(); cJSON_AddStringToObject(p,"fingerprint",(const char *)sqlite3_column_text(s,0));
        cJSON_AddBoolToObject(p,"active",sqlite3_column_int(s,1)); cJSON_AddNumberToObject(p,"generation",sqlite3_column_int(s,2));
        cJSON_AddNumberToObject(p,"changed_at",(double)sqlite3_column_int64(s,3)); cJSON_AddItemToArray(alerts,p);
    }
    sqlite3_finalize(s); if (rc!=SQLITE_DONE) { cJSON_Delete(v); return NULL; } return v;
}
enum MHD_Result ai_ops_route(struct MHD_Connection *conn,const char *url,const char *method,const char *body,size_t length,const AppConfig *cfg,sqlite3 *db) {
    if (!strcmp(url,"/api/v1/admin/health-stats")) {
        SessionInfo u;
        if (session_lookup(db,extract_bearer_token(MHD_lookup_connection_value(conn,MHD_HEADER_KIND,"Authorization")),&u)) return ai_error(conn,401,"UNAUTHORIZED");
        if (strcmp(u.role,"admin")) return ai_error(conn,403,"FORBIDDEN");
        if (strcmp(method,"GET")) return ai_error(conn,405,"METHOD_NOT_ALLOWED");
        if (ai_sql(db,"BEGIN")) return ai_error(conn,503,"STORE_BUSY");
        cJSON *v=dashboard(db,cfg); if (!v || ai_sql(db,"COMMIT")) { ai_sql(db,"ROLLBACK"); cJSON_Delete(v); return ai_error(conn,503,"MONITOR_UNAVAILABLE"); }
        return ai_reply(conn,200,v);
    }
    if (!ai_internal_authenticated(conn,cfg)) return ai_error(conn,401,"UNAUTHORIZED");
    if (!strcmp(method,"GET") && !strcmp(url,"/internal/v1/ops/summary")) return ai_reply(conn,200,ai_queue_stats(db));
    if (strcmp(method,"POST")) return ai_error(conn,405,"METHOD_NOT_ALLOWED");
    cJSON *input=length ? ai_parse(body,length) : cJSON_CreateObject(),*out=NULL;
    if (!cJSON_IsObject(input)) { cJSON_Delete(input); return ai_error(conn,400,"INVALID_REQUEST"); }
    if (ai_sql(db,"BEGIN IMMEDIATE")) { cJSON_Delete(input); return ai_error(conn,503,"STORE_BUSY"); }
    int status=200;
    if (!strcmp(url,"/internal/v1/ops/samples")) status=sample(db,input);
    else if (!strcmp(url,"/internal/v1/ops/notifications")) {
        sqlite3_stmt *s=NULL;
        if (prepare(db,&s,"SELECT id,fingerprint,state,created_at FROM ai_alert_outbox WHERE delivered=0 AND (lease_until IS NULL OR lease_until<strftime('%s','now')) ORDER BY created_at,rowid LIMIT 20")) status=503;
        else {
            out=cJSON_CreateObject(); cJSON *list=cJSON_AddArrayToObject(out,"notifications"); int rc;
            while ((rc=sqlite3_step(s))==SQLITE_ROW) {
                cJSON *p=cJSON_CreateObject(); cJSON_AddStringToObject(p,"event_id",(const char *)sqlite3_column_text(s,0));
                cJSON_AddStringToObject(p,"fingerprint",(const char *)sqlite3_column_text(s,1));
                cJSON_AddStringToObject(p,"state",(const char *)sqlite3_column_text(s,2)); cJSON_AddNumberToObject(p,"created_at",(double)sqlite3_column_int64(s,3));
                cJSON_AddItemToArray(list,p);
            }
            sqlite3_finalize(s); if (rc!=SQLITE_DONE) status=503;
            cJSON *p; cJSON_ArrayForEach(p,list) {
                char lease[37]; if (ai_uuid(lease) || prepare(db,&s,"UPDATE ai_alert_outbox SET lease=?,lease_until=strftime('%s','now')+10 WHERE id=? AND delivered=0")) { status=503; break; }
                text(s,1,lease); text(s,2,ai_text(p,"event_id")); if (finish(s)) { status=503; break; }
                cJSON_AddStringToObject(p,"lease",lease);
            }
        }
    } else if (!strcmp(url,"/internal/v1/ops/notified")) {
        const char *id=ai_text(input,"event_id"),*lease=ai_text(input,"lease"); sqlite3_stmt *s=NULL;
        if (!id || !lease) status=400;
        else if (prepare(db,&s,"UPDATE ai_alert_outbox SET delivered=1 WHERE id=? AND lease=?")) status=503;
        else { text(s,1,id); text(s,2,lease); if (finish(s)) status=503; else if (!sqlite3_changes(db)) status=409; }
    } else status=404;
    cJSON_Delete(input);
    if (status==200 && ai_sql(db,"COMMIT")) status=503;
    if (status!=200) { ai_sql(db,"ROLLBACK"); cJSON_Delete(out); return ai_error(conn,status,"MONITOR_UNAVAILABLE"); }
    if (!out) { out=cJSON_CreateObject(); cJSON_AddBoolToObject(out,"ok",1); } return ai_reply(conn,200,out);
}
