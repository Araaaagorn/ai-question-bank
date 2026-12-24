#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include "ai_queue.h"
#include "teacher_api.h"
#include "quota.h"
#include "questions.h"
#include "ai_access.h"
#include "audit.h"

static int prepare(sqlite3 *db,sqlite3_stmt **s,const char *sql) { return sqlite3_prepare_v2(db,sql,-1,s,NULL)==SQLITE_OK ? 0 : -1; }
static void bind_text(sqlite3_stmt *s,int i,const char *p) { sqlite3_bind_text(s,i,p ? p : "",-1,SQLITE_TRANSIENT); }
static int finish(sqlite3_stmt *s) { int ok=sqlite3_step(s)==SQLITE_DONE; sqlite3_finalize(s); return ok ? 0 : -1; }
static int uuid(const char *p) {
    if (!p || strlen(p)!=36 || p[14]!='4' || !strchr("89ab",p[19])) return 0;
    for (int i=0;i<36;i++) if (i==8 || i==13 || i==18 || i==23) { if (p[i]!='-') return 0; }
        else if (!strchr("0123456789abcdef",p[i])) return 0;
    return 1;
}
int ai_queue_init(sqlite3 *db) {
    return ai_sql(db,
        "CREATE TABLE IF NOT EXISTS ai_conversations(id TEXT PRIMARY KEY,owner INTEGER NOT NULL,question INTEGER NOT NULL,"
        "mode TEXT NOT NULL,credential_version INTEGER NOT NULL,teacher INTEGER NOT NULL,history TEXT NOT NULL DEFAULT '[]',"
        "rounds INTEGER NOT NULL DEFAULT 0 CHECK(rounds>=0),active_job TEXT,touched INTEGER NOT NULL);"
        "CREATE TABLE IF NOT EXISTS ai_jobs(id TEXT PRIMARY KEY,owner INTEGER NOT NULL,teacher INTEGER NOT NULL,question INTEGER NOT NULL,"
        "conversation TEXT NOT NULL,mode TEXT NOT NULL,request TEXT NOT NULL,status TEXT NOT NULL CHECK(status IN('queued','running','succeeded','failed','cancelled')),"
        "charge_id INTEGER,created INTEGER NOT NULL,started INTEGER,finished INTEGER,lease TEXT,lease_until INTEGER,"
        "attempts INTEGER NOT NULL DEFAULT 0,provider_started INTEGER NOT NULL DEFAULT 0,cancel_requested INTEGER NOT NULL DEFAULT 0,"
        "result TEXT,error_code TEXT,input_tokens INTEGER,output_tokens INTEGER,latency_ms INTEGER,"
        "idempotency TEXT NOT NULL,digest TEXT NOT NULL,UNIQUE(owner,idempotency));"
        "CREATE INDEX IF NOT EXISTS ai_jobs_status ON ai_jobs(status,created);"
        "CREATE INDEX IF NOT EXISTS ai_jobs_recent ON ai_jobs(created);"
        "CREATE TABLE IF NOT EXISTS ai_job_outbox(job TEXT PRIMARY KEY,delivered INTEGER NOT NULL DEFAULT 0,"
        "last_sent INTEGER NOT NULL DEFAULT 0,attempts INTEGER NOT NULL DEFAULT 0);"
        "CREATE TABLE IF NOT EXISTS ai_dead_letters(job TEXT PRIMARY KEY,reason TEXT NOT NULL,created INTEGER NOT NULL);"
        "CREATE TABLE IF NOT EXISTS ai_budget_links(job TEXT PRIMARY KEY,reservation TEXT NOT NULL,status TEXT NOT NULL);"
    );
}
static cJSON *view(sqlite3 *db,const char *id,int owner) {
    sqlite3_stmt *s=NULL;
    if (prepare(db,&s,"SELECT id,conversation,question,status,mode,result,error_code FROM ai_jobs WHERE id=? AND owner=?")) return NULL;
    bind_text(s,1,id); sqlite3_bind_int(s,2,owner); cJSON *v=NULL;
    if (sqlite3_step(s)==SQLITE_ROW) {
        v=cJSON_CreateObject();
        cJSON_AddStringToObject(v,"job_id",(const char *)sqlite3_column_text(s,0));
        cJSON_AddStringToObject(v,"conversation_id",(const char *)sqlite3_column_text(s,1));
        cJSON_AddNumberToObject(v,"question_id",sqlite3_column_int(s,2));
        cJSON_AddStringToObject(v,"status",(const char *)sqlite3_column_text(s,3));
        cJSON_AddStringToObject(v,"mode",(const char *)sqlite3_column_text(s,4));
        if (sqlite3_column_type(s,5)==SQLITE_TEXT) {
            cJSON *result=cJSON_Parse((const char *)sqlite3_column_text(s,5));
            const char *names[]={"reply","model","usage","hint_level"};
            for (int i=0;i<4;i++) {
                cJSON *part=cJSON_DetachItemFromObjectCaseSensitive(result,names[i]); if (part) cJSON_AddItemToObject(v,names[i],part);
            }
            cJSON_Delete(result);
        }
        if (sqlite3_column_type(s,6)==SQLITE_TEXT) {
            cJSON_AddStringToObject(v,"code",(const char *)sqlite3_column_text(s,6));
            cJSON_AddStringToObject(v,"error","解答未完成，请重试或检查配置");
            cJSON_AddNumberToObject(v,"http_status",502);
        }
    }
    sqlite3_finalize(s); return v;
}
static int actor(sqlite3 *db,int id,char role[16]) {
    sqlite3_stmt *s=NULL;
    if (prepare(db,&s,"SELECT r.value FROM users i JOIN users r ON r.key_name=i.key_name AND r.value_name='role' "
        "WHERE i.value_name='id' AND i.value=CAST(? AS TEXT) AND coalesce((SELECT value FROM users s WHERE s.key_name=i.key_name AND s.value_name='status'),'active')='active' "
        "AND (SELECT count(*) FROM users t WHERE t.value_name='id' AND t.value=i.value)=1")) return -1;
    sqlite3_bind_int(s,1,id); int ok=sqlite3_step(s)==SQLITE_ROW;
    if (ok) snprintf(role,16,"%s",sqlite3_column_text(s,0));
    sqlite3_finalize(s); return ok ? 0 : -1;
}
static int terminal(sqlite3 *db,const char *id,const char *status,const char *code,int refund) {
    sqlite3_stmt *s=NULL; sqlite3_int64 charge=0; int owner=0;
    if (prepare(db,&s,"SELECT charge_id,owner FROM ai_jobs WHERE id=? AND status IN('queued','running')")) return -1;
    bind_text(s,1,id); int rc=sqlite3_step(s);
    if (rc==SQLITE_ROW) { charge=sqlite3_column_int64(s,0); owner=sqlite3_column_int(s,1); }
    sqlite3_finalize(s); if (rc==SQLITE_DONE) return 0; if (rc!=SQLITE_ROW) return -1;
    if (refund && teacher_api_refund_in_transaction(db,charge)) return -1;
    if (prepare(db,&s,"UPDATE ai_jobs SET status=?,error_code=?,finished=strftime('%s','now'),latency_ms=max(0,(strftime('%s','now')-created)*1000) WHERE id=? AND status IN('queued','running')")) return -1;
    bind_text(s,1,status); if (code) bind_text(s,2,code); else sqlite3_bind_null(s,2); bind_text(s,3,id);
    if (finish(s)) return -1;
    if (prepare(db,&s,"UPDATE ai_conversations SET active_job=NULL WHERE active_job=?")) return -1;
    bind_text(s,1,id); if (finish(s)) return -1;
    cJSON *v=view(db,id,owner); char *json=v ? cJSON_PrintUnformatted(v) : NULL; cJSON_Delete(v);
    int ok=json ? audit_chat(db,owner,"GET",200,json) : -1; free(json);
    return ok;
}
int ai_queue_expire(sqlite3 *db,const AppConfig *cfg) {
    (void)cfg;
    sqlite3_stmt *s=NULL;
    if (prepare(db,&s,"SELECT id,provider_started,attempts FROM ai_jobs WHERE status='running' AND lease_until<strftime('%s','now') LIMIT 100")) return -1;
    cJSON *expired=cJSON_CreateArray(); int rc;
    while ((rc=sqlite3_step(s))==SQLITE_ROW) {
        cJSON *v=cJSON_CreateObject(); cJSON_AddStringToObject(v,"id",(const char *)sqlite3_column_text(s,0));
        cJSON_AddNumberToObject(v,"started",sqlite3_column_int(s,1)); cJSON_AddNumberToObject(v,"attempts",sqlite3_column_int(s,2)); cJSON_AddItemToArray(expired,v);
    }
    sqlite3_finalize(s); if (rc!=SQLITE_DONE) { cJSON_Delete(expired); return -1; }
    const cJSON *v; int ok=0;
    cJSON_ArrayForEach(v,expired) {
        const char *id=ai_text(v,"id"); int started=ai_number(v,"started",1),tries=ai_number(v,"attempts",3);
        if (started || tries>=3) {
            const char *reason=started ? "AI_RESULT_UNKNOWN" : "AI_RETRY_EXHAUSTED";
            if (terminal(db,id,"failed",reason,!started)) { ok=-1; break; }
            if (prepare(db,&s,"INSERT OR IGNORE INTO ai_dead_letters VALUES(?,?,strftime('%s','now'))")) { ok=-1; break; }
            bind_text(s,1,id); bind_text(s,2,reason); if (finish(s)) { ok=-1; break; }
        } else {
            if (prepare(db,&s,"UPDATE ai_jobs SET status='queued',lease=NULL,lease_until=NULL,started=NULL WHERE id=? AND status='running'")) { ok=-1; break; }
            bind_text(s,1,id); if (finish(s)) { ok=-1; break; }
            if (prepare(db,&s,"UPDATE ai_job_outbox SET delivered=0 WHERE job=?")) { ok=-1; break; }
            bind_text(s,1,id); if (finish(s)) { ok=-1; break; }
        }
    }
    cJSON_Delete(expired); return ok;
}
static int valid_input(const cJSON *v) {
    if (!cJSON_IsObject(v)) return 0;
    const cJSON *p; cJSON_ArrayForEach(p,v)
        if (strcmp(p->string,"question_id") && strcmp(p->string,"message") && strcmp(p->string,"mode") && strcmp(p->string,"student_answer") && strcmp(p->string,"conversation_id")) return 0;
    const char *m=ai_text(v,"message"),*mode=ai_text(v,"mode"),*answer=ai_text(v,"student_answer"),*conv=ai_text(v,"conversation_id");
    if (ai_number(v,"question_id",0)<1 || !m || !*m || strlen(m)>16000 || (mode && strcmp(mode,"solve") && strcmp(mode,"hint") && strcmp(mode,"review")) ||
        (conv && !uuid(conv)) || (answer && (!*answer || strlen(answer)>16000))) return 0;
    if (mode && ((!strcmp(mode,"review"))!=(answer!=NULL))) return 0;
    if (!mode && !conv && answer) return 0;
    size_t chars=0; int nonspace=0;
    for (const unsigned char *p=(const unsigned char *)m;*p;p++) { if ((*p&192)!=128) chars++; if (!isspace(*p)) nonspace=1; }
    if (chars>4000 || !nonspace) return 0;
    if (answer) {
        chars=0; nonspace=0;
        for (const unsigned char *p=(const unsigned char *)answer;*p;p++) { if ((*p&192)!=128) chars++; if (!isspace(*p)) nonspace=1; }
        if (chars>4000 || !nonspace) return 0;
    }
    return 1;
}
static int submit(sqlite3 *db,const AppConfig *cfg,const SessionInfo *user,const cJSON *input,const char *idem,cJSON **out,const char **code) {
    *code="AI_QUEUE_UNAVAILABLE"; *out=NULL;
    char role[16]; if (actor(db,user->user_id,role) || strcmp(role,user->role)) { *code="UNAUTHORIZED"; return 401; }
    char *serialized=cJSON_PrintUnformatted(input); if (!serialized) return 503;
    unsigned char hash[32]; unsigned int size=0; char digest[65];
    int hashed=EVP_Digest(serialized,strlen(serialized),hash,&size,EVP_sha256(),NULL); free(serialized);
    if (!hashed || size!=32) return 503;
    for (int i=0;i<32;i++) snprintf(digest+i*2,3,"%02x",hash[i]);
    sqlite3_stmt *s=NULL;
    if (prepare(db,&s,"SELECT id,digest FROM ai_jobs WHERE owner=? AND idempotency=?")) return 503;
    sqlite3_bind_int(s,1,user->user_id); bind_text(s,2,idem); int rc=sqlite3_step(s);
    if (rc==SQLITE_ROW) {
        char id[37]; snprintf(id,sizeof(id),"%s",sqlite3_column_text(s,0));
        int matches=!strcmp(digest,(const char *)sqlite3_column_text(s,1)); sqlite3_finalize(s);
        if (!matches) { *code="IDEMPOTENCY_CONFLICT"; return 409; }
        *out=view(db,id,user->user_id); return *out ? 202 : 503;
    }
    sqlite3_finalize(s); if (rc!=SQLITE_DONE) return 503;
    if (prepare(db,&s,"SELECT count(*) FROM ai_jobs WHERE status IN('queued','running')")) return 503;
    rc=sqlite3_step(s); int count=rc==SQLITE_ROW ? sqlite3_column_int(s,0) : cfg->ai_job_limit; sqlite3_finalize(s);
    if (count>=cfg->ai_job_limit) { *code="AI_BUSY"; return 503; }
    int qid=ai_number(input,"question_id",0),owner=0; cJSON *q=NULL;
    int status=question_read(db,qid,&q,NULL,&owner);
    if (status!=200) { cJSON_Delete(q); *code="QUESTION_NOT_FOUND"; return status; }
    int teacher_mode=cfg->ai_routing_mode && !strcmp(cfg->ai_routing_mode,"teacher");
    TeacherExecution execution={0}; cJSON *access=NULL;
    if (teacher_mode) {
        *code=teacher_api_resolve_in_transaction(cfg,db,user->user_id,user->role,qid,0,&execution,&access); cJSON_Delete(access); access=NULL;
        if (*code) { cJSON_Delete(q); return teacher_api_error_status(*code); }
    } else {
        AiAccess grant;
        if (ai_access_get(db,user->user_id,(sqlite3_int64)time(NULL),&grant)) { cJSON_Delete(q); *code="AI_ACCESS_UNAVAILABLE"; return 503; }
        if (grant.status!=AI_ACCESS_ACTIVE) { cJSON_Delete(q); *code=ai_access_error_code(grant.status); return 403; }
        snprintf(execution.model,sizeof(execution.model),"%s",getenv("AI_MODEL") ? getenv("AI_MODEL") : "deepseek-flash");
    }
    cJSON *parameters=NULL;
    status=ai_parameters(db,owner,qid,execution.model,ai_text(q,"type"),&parameters,code);
    teacher_api_clear(&execution);
    if (status!=200) { cJSON_Delete(q); return status; }
    char *text=cJSON_PrintUnformatted(input); cJSON *moderation=NULL;
    int verdict=text ? ai_moderate(text,"chat",&moderation) : -1; free(text); cJSON_Delete(moderation);
    if (verdict!=0) { cJSON_Delete(q); cJSON_Delete(parameters); *code=verdict<0 ? "MODERATION_UNAVAILABLE" : verdict==1 ? "CONTENT_FLAGGED" : "CONTENT_BLOCKED"; return verdict<0 ? 503 : 422; }
    const char *requested=ai_text(input,"conversation_id"); char mode_buffer[16]="solve";
    const char *explicit_mode=ai_text(input,"mode");
    if (explicit_mode) snprintf(mode_buffer,sizeof(mode_buffer),"%s",explicit_mode);
    const char *mode=mode_buffer;
    char conversation[37],job[37];
    if (ai_uuid(job) || (!requested && ai_uuid(conversation))) { cJSON_Delete(q); cJSON_Delete(parameters); return 503; }
    if (requested) snprintf(conversation,sizeof(conversation),"%s",requested);
    int existing_version=0;
    if (requested) {
        if (prepare(db,&s,"SELECT mode,active_job,rounds,length(CAST(history AS BLOB)),credential_version,teacher FROM ai_conversations WHERE id=? AND owner=? AND question=?")) { cJSON_Delete(q); cJSON_Delete(parameters); return 503; }
        bind_text(s,1,conversation); sqlite3_bind_int(s,2,user->user_id); sqlite3_bind_int(s,3,qid); rc=sqlite3_step(s);
        status=200;
        if (rc!=SQLITE_ROW) { *code="CONVERSATION_NOT_FOUND"; status=rc==SQLITE_DONE ? 404 : 503; }
        else if (explicit_mode && strcmp(mode,(const char *)sqlite3_column_text(s,0))) { *code="CONVERSATION_MODE_MISMATCH"; status=409; }
        else if (sqlite3_column_type(s,1)!=SQLITE_NULL) { *code="CONVERSATION_BUSY"; status=409; }
        else if (sqlite3_column_int(s,2)>=12 || sqlite3_column_int64(s,3)>=AI_HISTORY_BYTES_MAX) { *code="CONVERSATION_LIMIT"; status=409; }
        else if (sqlite3_column_int(s,5)!=owner) { *code="AI_CREDENTIAL_CHANGED"; status=409; }
        if (rc==SQLITE_ROW) {
            existing_version=sqlite3_column_int(s,4);
            if (!explicit_mode) snprintf(mode_buffer,sizeof(mode_buffer),"%s",sqlite3_column_text(s,0));
        }
        sqlite3_finalize(s);
        if (status!=200) { cJSON_Delete(q); cJSON_Delete(parameters); return status; }
    }
    if ((!strcmp(mode,"review"))!=(ai_text(input,"student_answer")!=NULL)) { cJSON_Delete(q); cJSON_Delete(parameters); *code="INVALID_REQUEST"; return 400; }
    if (teacher_mode) {
        *code=teacher_api_resolve_in_transaction(cfg,db,user->user_id,user->role,qid,1,&execution,&access); cJSON_Delete(access);
        if (*code) { cJSON_Delete(q); cJSON_Delete(parameters); return teacher_api_error_status(*code); }
        if (requested && existing_version!=execution.version) { teacher_api_clear(&execution); cJSON_Delete(q); cJSON_Delete(parameters); *code="AI_CREDENTIAL_CHANGED"; return 409; }
    }
    if (!requested) {
        if (prepare(db,&s,"INSERT INTO ai_conversations(id,owner,question,mode,credential_version,teacher,touched) VALUES(?,?,?,?,?,?,strftime('%s','now'))")) goto failed;
        bind_text(s,1,conversation); sqlite3_bind_int(s,2,user->user_id); sqlite3_bind_int(s,3,qid); bind_text(s,4,mode);
        sqlite3_bind_int(s,5,execution.version); sqlite3_bind_int(s,6,owner); if (finish(s)) goto failed;
    }
    cJSON *request=cJSON_Duplicate(input,1);
    cJSON_DeleteItemFromObjectCaseSensitive(request,"question_id");
    cJSON_DeleteItemFromObjectCaseSensitive(q,"answer"); cJSON_DeleteItemFromObjectCaseSensitive(q,"analysis");
    cJSON_DeleteItemFromObjectCaseSensitive(q,"status");
    cJSON_AddItemToObject(request,"question",q); q=NULL;
    cJSON_AddNumberToObject(request,"user_id",user->user_id);
    cJSON_AddItemToObject(request,"parameters",parameters); parameters=NULL;
    cJSON_DeleteItemFromObjectCaseSensitive(request,"conversation_id"); cJSON_AddStringToObject(request,"conversation_id",conversation);
    cJSON_DeleteItemFromObjectCaseSensitive(request,"mode"); cJSON_AddStringToObject(request,"mode",mode);
    if (!teacher_mode) cJSON_AddBoolToObject(request,"platform_execution",1);
    int needs_budget=cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(request,"parameters"),"cost_models"));
    char *payload=cJSON_PrintUnformatted(request); cJSON_Delete(request);
    if (!payload) goto failed;
    if (prepare(db,&s,"INSERT INTO ai_jobs(id,owner,teacher,question,conversation,mode,request,status,charge_id,created,idempotency,digest) VALUES(?,?,?,?,?,?,?,'queued',?,strftime('%s','now'),?,?)")) { free(payload); goto failed; }
    bind_text(s,1,job); sqlite3_bind_int(s,2,user->user_id); sqlite3_bind_int(s,3,owner); sqlite3_bind_int(s,4,qid);
    bind_text(s,5,conversation); bind_text(s,6,mode); bind_text(s,7,payload); free(payload);
    sqlite3_bind_int64(s,8,execution.charge_id); bind_text(s,9,idem); bind_text(s,10,digest);
    if (finish(s) || (execution.charge_id && quota_receipt(db,execution.charge_id,user->user_id,job,NULL)))
        goto failed;
    if (prepare(db,&s,"UPDATE ai_conversations SET active_job=?,touched=strftime('%s','now') WHERE id=? AND active_job IS NULL")) goto failed;
    bind_text(s,1,job); bind_text(s,2,conversation); if (finish(s) || sqlite3_changes(db)!=1) goto failed;
    if (prepare(db,&s,"INSERT INTO ai_job_outbox(job) VALUES(?)")) goto failed;
    bind_text(s,1,job); if (finish(s)) goto failed;
    if (needs_budget) {
        if (prepare(db,&s,"INSERT INTO ai_budget_links(job,reservation,status) VALUES(?,'','pending')")) goto failed;
        bind_text(s,1,job); if (finish(s)) goto failed;
    }
    *out=view(db,job,user->user_id);
    char *response=*out ? cJSON_PrintUnformatted(*out) : NULL;
    int audited=response ? audit_chat(db,user->user_id,"POST",202,response) : -1; free(response);
    teacher_api_clear(&execution);
    *code="AI_QUEUE_UNAVAILABLE"; return !audited && *out ? 202 : 503;
failed:
    teacher_api_clear(&execution); cJSON_Delete(q); cJSON_Delete(parameters); *code="AI_QUEUE_UNAVAILABLE"; return 503;
}
enum MHD_Result ai_queue_public(struct MHD_Connection *conn,const char *url,const char *method,const char *body,size_t length,const AppConfig *cfg,sqlite3 *db,const SessionInfo *user) {
    cJSON *input=NULL,*out=NULL; const char *code="AI_QUEUE_UNAVAILABLE"; int status=200;
    int post=!strcmp(url,"/api/v1/chat") && !strcmp(method,"POST");
    char generated[37]; const char *idem=MHD_lookup_connection_value(conn,MHD_HEADER_KIND,"Idempotency-Key");
    if (post) {
        const char *media=MHD_lookup_connection_value(conn,MHD_HEADER_KIND,"Content-Type");
        if (!media || strncasecmp(media,"application/json",16) || (media[16] && media[16]!=';')) return ai_error(conn,415,"UNSUPPORTED_MEDIA_TYPE");
        input=ai_parse(body,length);
        if (!valid_input(input)) { cJSON_Delete(input); return ai_error(conn,400,"INVALID_REQUEST"); }
        if (!idem) { if (ai_uuid(generated)) { cJSON_Delete(input); return ai_error(conn,503,"RANDOM_UNAVAILABLE"); } idem=generated; }
        if (!uuid(idem)) { cJSON_Delete(input); return ai_error(conn,400,"INVALID_IDEMPOTENCY_KEY"); }
    }
    const char *id=post ? NULL : url+strlen("/api/v1/chat/");
    if (!post && !uuid(id)) { cJSON_Delete(input); return ai_error(conn,404,"JOB_NOT_FOUND"); }
    if (ai_sql(db,!strcmp(method,"GET") ? "BEGIN" : "BEGIN IMMEDIATE")) { cJSON_Delete(input); return ai_error(conn,503,"STORE_BUSY"); }
    SessionInfo fresh;
    if (session_lookup(db,extract_bearer_token(MHD_lookup_connection_value(conn,MHD_HEADER_KIND,"Authorization")),&fresh) || fresh.user_id!=user->user_id || strcmp(fresh.role,user->role)) { status=401; code="UNAUTHORIZED"; }
    else if (post) status=submit(db,cfg,user,input,idem,&out,&code);
    else {
        out=view(db,id,user->user_id);
        if (!out) { status=404; code="JOB_NOT_FOUND"; }
        else if (!strcmp(method,"DELETE")) {
            const char *state=ai_text(out,"status");
            if (state && (!strcmp(state,"queued") || !strcmp(state,"running"))) {
                sqlite3_stmt *s=NULL;
                if (prepare(db,&s,"SELECT provider_started FROM ai_jobs WHERE id=?")) status=503;
                else {
                    bind_text(s,1,id); int rc=sqlite3_step(s); int started=rc==SQLITE_ROW ? sqlite3_column_int(s,0) : 1; sqlite3_finalize(s);
                    if (terminal(db,id,"cancelled",NULL,!started)) status=503;
                    if (prepare(db,&s,"UPDATE ai_jobs SET cancel_requested=1 WHERE id=?")) status=503;
                    else { bind_text(s,1,id); if (finish(s)) status=503; }
                    cJSON_Delete(out); out=view(db,id,user->user_id);
                }
            }
        }
    }
    cJSON_Delete(input);
    if (status<400 && ai_sql(db,"COMMIT")) { status=503; code="AI_QUEUE_UNAVAILABLE"; }
    if (status>=400) {
        ai_sql(db,"ROLLBACK");
        if (post && audit_chat(db,user->user_id,"POST",status,NULL)) fprintf(stderr,"[ai-queue] rejection_audit_failed\n");
        cJSON_Delete(out); return ai_error(conn,status,code);
    }
    return ai_reply(conn,status,out);
}
static int claim(sqlite3 *db,const AppConfig *cfg,const char *id,cJSON **out,const char **code) {
    sqlite3_stmt *s=NULL; *code="JOB_NOT_CLAIMABLE";
    if (prepare(db,&s,"SELECT owner,request,conversation,attempts FROM ai_jobs WHERE id=? AND status='queued'")) return 503;
    bind_text(s,1,id); int rc=sqlite3_step(s);
    if (rc!=SQLITE_ROW) { sqlite3_finalize(s); return rc==SQLITE_DONE ? 409 : 503; }
    int owner=sqlite3_column_int(s,0); cJSON *request=cJSON_Parse((const char *)sqlite3_column_text(s,1));
    char conv[37]; snprintf(conv,sizeof(conv),"%s",sqlite3_column_text(s,2)); sqlite3_finalize(s);
    if (!request) return 503;
    char role[16]; TeacherExecution execution={0}; cJSON *access=NULL;
    int platform_mode=cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(request,"platform_execution"));
    cJSON_DeleteItemFromObjectCaseSensitive(request,"platform_execution");
    const char *error=NULL;
    if (actor(db,owner,role)) error="AI_ACCESS_REVOKED";
    else if (!platform_mode) error=teacher_api_resolve_in_transaction(cfg,db,owner,role,ai_number(cJSON_GetObjectItemCaseSensitive(request,"question"),"id",0),-1,&execution,&access);
    else {
        AiAccess grant; if (ai_access_get(db,owner,(sqlite3_int64)time(NULL),&grant) || grant.status!=AI_ACCESS_ACTIVE) error="AI_ACCESS_REVOKED";
    }
    cJSON_Delete(access);
    if (prepare(db,&s,"SELECT history,rounds,credential_version,teacher FROM ai_conversations WHERE id=? AND active_job=?")) { teacher_api_clear(&execution); cJSON_Delete(request); return 503; }
    bind_text(s,1,conv); bind_text(s,2,id); rc=sqlite3_step(s);
    cJSON *history=rc==SQLITE_ROW ? cJSON_Parse((const char *)sqlite3_column_text(s,0)) : NULL;
    int rounds=rc==SQLITE_ROW ? sqlite3_column_int(s,1) : 0;
    if (rc!=SQLITE_ROW || (!platform_mode && (sqlite3_column_int(s,2)!=execution.version || sqlite3_column_int(s,3)!=execution.teacher_id))) error="AI_CREDENTIAL_CHANGED";
    sqlite3_finalize(s);
    if (error) {
        teacher_api_clear(&execution); cJSON_Delete(history); cJSON_Delete(request);
        if (terminal(db,id,"failed",error,1)) return 503;
        *out=cJSON_CreateObject(); cJSON_AddBoolToObject(*out,"discard",1); cJSON_AddStringToObject(*out,"code",error); return 200;
    }
    if (!cJSON_IsArray(history)) { cJSON_Delete(history); cJSON_Delete(request); teacher_api_clear(&execution); return 503; }
    if (!platform_mode) {
        cJSON *e=cJSON_AddObjectToObject(request,"execution");
        cJSON_AddNumberToObject(e,"teacher_id",execution.teacher_id); cJSON_AddNumberToObject(e,"version",execution.version);
        cJSON_AddStringToObject(e,"api_key",execution.api_key); cJSON_AddStringToObject(e,"model",execution.model);
    }
    teacher_api_clear(&execution);
    char lease[37]; if (ai_uuid(lease)) { teacher_api_clear_request(request); cJSON_Delete(request); cJSON_Delete(history); return 503; }
    if (prepare(db,&s,"UPDATE ai_jobs SET status='running',started=strftime('%s','now'),lease=?,lease_until=strftime('%s','now')+?,attempts=attempts+1 WHERE id=? AND status='queued'")) { teacher_api_clear_request(request); cJSON_Delete(request); cJSON_Delete(history); return 503; }
    bind_text(s,1,lease); sqlite3_bind_int(s,2,cfg->ai_lease_seconds); bind_text(s,3,id);
    if (finish(s) || sqlite3_changes(db)!=1) { teacher_api_clear_request(request); cJSON_Delete(request); cJSON_Delete(history); return 503; }
    *out=cJSON_CreateObject(); cJSON_AddStringToObject(*out,"job_id",id); cJSON_AddStringToObject(*out,"lease",lease);
    cJSON_AddItemToObject(*out,"request",request); cJSON_AddItemToObject(*out,"history",history);
    cJSON_AddNumberToObject(*out,"rounds",rounds); return 200;
}
static int completion(sqlite3 *db,const char *id,const char *lease,const cJSON *body,const char **code) {
    *code="LEASE_LOST"; sqlite3_stmt *s=NULL; int owner=0;
    if (prepare(db,&s,"SELECT owner,status,lease,provider_started,lease_until FROM ai_jobs WHERE id=?")) return 503;
    bind_text(s,1,id); int rc=sqlite3_step(s);
    if (rc!=SQLITE_ROW) { sqlite3_finalize(s); return 404; }
    owner=sqlite3_column_int(s,0); const char *state=(const char *)sqlite3_column_text(s,1);
    int matches=sqlite3_column_type(s,2)==SQLITE_TEXT && !strcmp(lease,(const char *)sqlite3_column_text(s,2));
    int running=!strcmp(state,"running"),started=sqlite3_column_int(s,3);
    int expired=sqlite3_column_int64(s,4)<(sqlite3_int64)time(NULL);
    sqlite3_finalize(s);
    if (!matches || (running && expired)) return 409;
    if (!running) return 200; /* Retry after commit+lost response never rewrites terminal state. */
    const char *status=ai_text(body,"status");
    if (!status || (strcmp(status,"succeeded") && strcmp(status,"failed"))) { *code="INVALID_REQUEST"; return 400; }
    if (!strcmp(status,"failed")) {
        const char *known[]={"AI_TIMEOUT","AI_UPSTREAM_ERROR","AI_OUTPUT_LIMIT","AI_CALL_LIMIT","AI_RATE_LIMITED","AI_INVALID_RESPONSE","AI_BUDGET_UNAVAILABLE","AI_BUDGET_EXCEEDED","CONVERSATION_LIMIT"};
        const char *error="AI_UPSTREAM_ERROR",*given=ai_text(body,"code");
        for (size_t i=0;i<sizeof(known)/sizeof(known[0]);i++) if (given && !strcmp(given,known[i])) error=known[i];
        return terminal(db,id,"failed",error,!started) ? 503 : 200;
    }
    const cJSON *result=cJSON_GetObjectItemCaseSensitive(body,"result"),*history=cJSON_GetObjectItemCaseSensitive(body,"history");
    const char *reply=ai_text(result,"reply"),*model=ai_text(result,"model");
    if (!reply || !*reply || strlen(reply)>65536 || !model || strlen(model)>200 || !cJSON_IsArray(history)) { *code="INVALID_RESULT"; return 400; }
    const cJSON *usage=cJSON_GetObjectItemCaseSensitive(result,"usage");
    int in=ai_number(usage,"input_tokens",-1),out=ai_number(usage,"output_tokens",-1);
    if (in<0 || out<0) { *code="INVALID_RESULT"; return 400; }
    char *messages=cJSON_PrintUnformatted(history);
    cJSON *public=cJSON_CreateObject();
    cJSON_AddStringToObject(public,"reply",reply); cJSON_AddStringToObject(public,"model",model);
    cJSON_AddItemToObject(public,"usage",cJSON_Duplicate(usage,1));
    char *json=cJSON_PrintUnformatted(public); cJSON_Delete(public);
    if (!messages || strlen(messages)>AI_HISTORY_BYTES_MAX || !json) { free(messages); free(json); *code="INVALID_RESULT"; return 400; }
    if (prepare(db,&s,"UPDATE ai_conversations SET history=?,rounds=rounds+1,touched=strftime('%s','now') WHERE active_job=?")) { free(messages); free(json); return 503; }
    bind_text(s,1,messages); bind_text(s,2,id); free(messages); if (finish(s) || sqlite3_changes(db)!=1) { free(json); return 503; }
    if (prepare(db,&s,"UPDATE ai_jobs SET result=?,input_tokens=?,output_tokens=? WHERE id=?")) { free(json); return 503; }
    bind_text(s,1,json); sqlite3_bind_int(s,2,in); sqlite3_bind_int(s,3,out); bind_text(s,4,id); free(json);
    if (finish(s) || quota_receipt(db,0,owner,id,usage) || terminal(db,id,"succeeded",NULL,0)) return 503;
    (void)owner; return 200;
}
enum MHD_Result ai_queue_internal(struct MHD_Connection *conn,const char *url,const char *method,const char *body,size_t length,const AppConfig *cfg,sqlite3 *db) {
    if (!ai_internal_authenticated(conn,cfg)) return ai_error(conn,401,"UNAUTHORIZED");
    if (!cfg->ai_streams) return ai_error(conn,409,"QUEUE_TRANSPORT_DISABLED");
    const char *suffix=url+strlen("/internal/v1/queue");
    cJSON *input=length ? ai_parse(body,length) : NULL,*out=NULL; const char *code="AI_QUEUE_UNAVAILABLE"; int status=200;
    if (strcmp(method,"POST") || (length && !input)) { cJSON_Delete(input); return ai_error(conn,400,"INVALID_REQUEST"); }
    int read_only=!strcmp(suffix,"/budget-outbox");
    if (ai_sql(db,read_only ? "BEGIN" : "BEGIN IMMEDIATE")) { cJSON_Delete(input); return ai_error(conn,503,"STORE_BUSY"); }
    if (!strcmp(suffix,"/outbox") && ai_queue_expire(db,cfg)) status=503;
    else if (!strcmp(suffix,"/budget-outbox")) {
        sqlite3_stmt *s=NULL;
        if (prepare(db,&s,"SELECT j.id,b.reservation,j.status,j.provider_started,j.input_tokens,j.output_tokens,j.teacher FROM ai_budget_links b JOIN ai_jobs j ON j.id=b.job WHERE b.status!='finalized' AND j.status IN('succeeded','failed','cancelled') ORDER BY j.created LIMIT 100")) status=503;
        else {
            out=cJSON_CreateObject(); cJSON *list=cJSON_AddArrayToObject(out,"reservations"); int rc;
            while ((rc=sqlite3_step(s))==SQLITE_ROW) {
                cJSON *v=cJSON_CreateObject(); cJSON_AddStringToObject(v,"request_id",(const char *)sqlite3_column_text(s,0));
                cJSON_AddStringToObject(v,"reservation_id",(const char *)sqlite3_column_text(s,1));
                const char *state=(const char *)sqlite3_column_text(s,2);
                cJSON_AddStringToObject(v,"outcome",!strcmp(state,"succeeded") ? "succeeded" : sqlite3_column_int(s,3) ? "unknown" : "release");
                cJSON_AddNumberToObject(v,"input_tokens",sqlite3_column_int(s,4)); cJSON_AddNumberToObject(v,"output_tokens",sqlite3_column_int(s,5));
                cJSON_AddNumberToObject(v,"teacher_id",sqlite3_column_int(s,6)); cJSON_AddItemToArray(list,v);
            }
            sqlite3_finalize(s); if (rc!=SQLITE_DONE) status=503;
        }
    }
    else if (!strcmp(suffix,"/outbox")) {
        sqlite3_stmt *s=NULL;
        /* delivered events are periodically republished until claimed, so Redis loss is repairable. */
        if (prepare(db,&s,"SELECT o.job FROM ai_job_outbox o JOIN ai_jobs j ON j.id=o.job WHERE j.status='queued' AND (o.delivered=0 OR o.last_sent<strftime('%s','now')-10) ORDER BY j.created LIMIT 100")) status=503;
        else {
            out=cJSON_CreateObject(); cJSON *list=cJSON_AddArrayToObject(out,"jobs"); int rc;
            while ((rc=sqlite3_step(s))==SQLITE_ROW) cJSON_AddItemToArray(list,cJSON_CreateString((const char *)sqlite3_column_text(s,0)));
            sqlite3_finalize(s); if (rc!=SQLITE_DONE) status=503;
        }
    } else {
        const char *id=ai_text(input,"job_id"),*lease=ai_text(input,"lease");
        if (!uuid(id)) { status=400; code="INVALID_REQUEST"; }
        else if (!strcmp(suffix,"/published")) {
            sqlite3_stmt *s=NULL;
            if (prepare(db,&s,"UPDATE ai_job_outbox SET delivered=1,last_sent=strftime('%s','now'),attempts=attempts+1 WHERE job=?")) status=503;
            else { bind_text(s,1,id); if (finish(s)) status=503; }
        } else if (!strcmp(suffix,"/claim")) status=claim(db,cfg,id,&out,&code);
        else if (!strcmp(suffix,"/budget-finalized")) {
            sqlite3_stmt *s=NULL;
            if (prepare(db,&s,"UPDATE ai_budget_links SET status='finalized' WHERE job=? AND EXISTS(SELECT 1 FROM ai_jobs WHERE id=? AND status IN('succeeded','failed','cancelled'))")) status=503;
            else { bind_text(s,1,id); bind_text(s,2,id); if (finish(s)) status=503; }
        }
        else if (!uuid(lease)) { status=400; code="INVALID_REQUEST"; }
        else if (!strcmp(suffix,"/budget-reserved")) {
            const char *reservation=ai_text(input,"reservation"); sqlite3_stmt *s=NULL;
            if (!reservation || !*reservation || strlen(reservation)>128) { status=400; code="INVALID_REQUEST"; }
            else if (prepare(db,&s,"UPDATE ai_budget_links SET reservation=?,status='reserved' WHERE job=? AND status IN('pending','reserved') AND EXISTS(SELECT 1 FROM ai_jobs WHERE id=? AND lease=? AND status='running' AND provider_started=0 AND lease_until>=strftime('%s','now'))")) status=503;
            else { bind_text(s,1,reservation); bind_text(s,2,id); bind_text(s,3,id); bind_text(s,4,lease); if (finish(s)) status=503; else if (!sqlite3_changes(db)) { status=409; code="LEASE_LOST"; } }
        }
        else if (!strcmp(suffix,"/complete")) status=completion(db,id,lease,input,&code);
        else if (!strcmp(suffix,"/heartbeat") || !strcmp(suffix,"/start")) {
            sqlite3_stmt *s=NULL;
            const char *sql=!strcmp(suffix,"/start") ?
                "UPDATE ai_jobs SET provider_started=1,lease_until=strftime('%s','now')+? WHERE id=? AND lease=? AND status='running' AND cancel_requested=0 AND lease_until>=strftime('%s','now')" :
                "UPDATE ai_jobs SET lease_until=strftime('%s','now')+? WHERE id=? AND lease=? AND status='running' AND cancel_requested=0 AND lease_until>=strftime('%s','now')";
            if (prepare(db,&s,sql)) status=503;
            else { sqlite3_bind_int(s,1,cfg->ai_lease_seconds); bind_text(s,2,id); bind_text(s,3,lease); if (finish(s)) status=503; else if (sqlite3_changes(db)!=1) { status=409; code="LEASE_LOST"; } }
        } else { status=404; code="NOT_FOUND"; }
    }
    cJSON_Delete(input);
    /* A claim that rejects stale credentials commits its safe failure+refund. */
    if (status<400 && ai_sql(db,"COMMIT")) status=503;
    if (status>=400) { ai_sql(db,"ROLLBACK"); cJSON_Delete(out); return ai_error(conn,status,code); }
    if (!out) { out=cJSON_CreateObject(); cJSON_AddBoolToObject(out,"ok",1); }
    enum MHD_Result response=ai_reply(conn,status,out); return response;
}
cJSON *ai_queue_stats(sqlite3 *db) {
    sqlite3_stmt *s=NULL;
    if (prepare(db,&s,"SELECT sum(status='queued'),sum(status='running'),count(*),sum(status='succeeded'),sum(status='failed'),"
        "coalesce(avg(CASE WHEN finished IS NOT NULL THEN latency_ms END),0),coalesce(sum(input_tokens),0),coalesce(sum(output_tokens),0) FROM ai_jobs WHERE created>=strftime('%s','now')-86400")) return NULL;
    cJSON *v=NULL;
    if (sqlite3_step(s)==SQLITE_ROW) {
        v=cJSON_CreateObject(); const char *names[]={"queued_24h","running_24h","calls_24h","succeeded_24h","failed_24h","latency_avg_ms_24h","input_tokens_24h","output_tokens_24h"};
        for (int i=0;i<8;i++) cJSON_AddNumberToObject(v,names[i],fmax(0,sqlite3_column_double(s,i)));
        int completed=sqlite3_column_int(s,3)+sqlite3_column_int(s,4);
        cJSON_AddNumberToObject(v,"error_rate_24h",completed ? (double)sqlite3_column_int(s,4)/completed : 0);
    }
    sqlite3_finalize(s); if (!v) return NULL;
    if (prepare(db,&s,"SELECT sum(status='queued'),sum(status='running'),(SELECT count(*) FROM ai_dead_letters) FROM ai_jobs")) { cJSON_Delete(v); return NULL; }
    if (sqlite3_step(s)==SQLITE_ROW) {
        cJSON_AddNumberToObject(v,"queued",fmax(0,sqlite3_column_double(s,0)));
        cJSON_AddNumberToObject(v,"running",fmax(0,sqlite3_column_double(s,1)));
        cJSON_AddNumberToObject(v,"dead_letters",fmax(0,sqlite3_column_double(s,2)));
    }
    sqlite3_finalize(s); return v;
}
