#define _POSIX_C_SOURCE 200809L
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "quota.h"
#include "account_identity.h"

#define RESERVE 4096
#define STRINGIFY_(x) #x
#define STRINGIFY(x) STRINGIFY_(x)
#define DEBITS " FROM teacher_ai_charges c JOIN ai_quota_debits d ON d.charge_id=c.id "
#define CONSUMED "(SELECT count(*)" DEBITS "WHERE d.donation_id=g.id AND c.released=0)"
#define TOKENS "COALESCE(d.input_tokens+d.output_tokens," STRINGIFY(RESERVE) ")"

static int run(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}
static int prepare(sqlite3 *db, const char *sql, sqlite3_stmt **s) {
    return sqlite3_prepare_v2(db, sql, -1, s, NULL) == SQLITE_OK ? 0 : -1;
}
static int finish(sqlite3_stmt *s) {
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    return rc == SQLITE_DONE ? 0 : -1;
}
static int price(void) {
    const char *p = getenv("AI_BUDGET_MICRO_CNY_PER_TOKEN");
    if (!p || !*p || strlen(p) > 7 || strspn(p, "0123456789") != strlen(p)) return 0;
    int n = atoi(p);
    return n <= 1000000 ? n : 0;
}
static int donations_enabled(void) {
    const char *s = getenv("AI_DONATIONS_ENABLED");
    return s && !strcmp(s, "1");
}
static int number(const cJSON *json, const char *field, int fallback) {
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(json, field);
    return !n ? fallback : cJSON_IsNumber(n) && n->valuedouble == n->valueint ? n->valueint : -1;
}
static const char *text(const cJSON *json, const char *field) {
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, field));
}

int quota_init(sqlite3 *db) {
    return run(db,
        "CREATE TABLE IF NOT EXISTS ai_quota_limits(teacher_id INTEGER NOT NULL,"
        " scope TEXT NOT NULL,target_id INTEGER NOT NULL,calls INTEGER NOT NULL CHECK(calls>0),"
        " tokens INTEGER NOT NULL,cents INTEGER NOT NULL,PRIMARY KEY(teacher_id,scope,target_id));"
        "CREATE TABLE IF NOT EXISTS ai_donations(id INTEGER PRIMARY KEY,student_id INTEGER NOT NULL,"
        " teacher_id INTEGER NOT NULL,day INTEGER NOT NULL,amount INTEGER NOT NULL CHECK(amount>0),"
        " created_at INTEGER NOT NULL,idem TEXT NOT NULL,UNIQUE(student_id,idem));"
        "CREATE INDEX IF NOT EXISTS ai_gifts_today ON ai_donations(teacher_id,day,student_id);"
        "CREATE TABLE IF NOT EXISTS ai_quota_debits(charge_id INTEGER PRIMARY KEY,"
        " question_id INTEGER NOT NULL,donation_id INTEGER,unit_price INTEGER NOT NULL,"
        " job_id TEXT UNIQUE,input_tokens INTEGER,output_tokens INTEGER);"
        "CREATE INDEX IF NOT EXISTS ai_gifts_used ON ai_quota_debits(donation_id) WHERE donation_id IS NOT NULL;"
        "CREATE INDEX IF NOT EXISTS ai_charges_daily ON teacher_ai_charges(teacher_id,day,student_id);");
}

int quota_personal(sqlite3 *db, int teacher, int user, sqlite3_int64 day, int base, QuotaState *q) {
    memset(q, 0, sizeof(*q));
    sqlite3_stmt *s = NULL;
    if (prepare(db,
        "SELECT (SELECT calls FROM ai_quota_limits WHERE teacher_id=?1 AND"
        " (scope='teacher' OR (scope='student' AND target_id=?2 AND ?1<>?2))"
        " ORDER BY scope='student' DESC LIMIT 1),"
        " COALESCE((SELECT used FROM teacher_ai_usage WHERE teacher_id=?1 AND student_id=?2 AND day=?3),0),"
        " COALESCE((SELECT sum(amount) FROM ai_donations WHERE teacher_id=?1 AND student_id=?2 AND day=?3),0)", &s))
        return -1;
    sqlite3_bind_int(s, 1, teacher);
    sqlite3_bind_int(s, 2, user);
    sqlite3_bind_int64(s, 3, day);
    if (sqlite3_step(s) != SQLITE_ROW) { sqlite3_finalize(s); return -1; }
    int custom = sqlite3_column_type(s, 0) != SQLITE_NULL;
    q->applies = teacher != user || custom;
    q->limit = custom ? sqlite3_column_int(s, 0) : base;
    q->used = sqlite3_column_int(s, 1);
    q->donated = sqlite3_column_int(s, 2);
    sqlite3_finalize(s);
    int gifts = 0, spent = 0;
    if (teacher == user) {
        /* A returned debit no longer consumes a gift. No mutable balance to
         * repair if a release is retried or arrives after midnight. */
        if (prepare(db, "SELECT count(*),count(d.donation_id),"
            " (SELECT g.id FROM ai_donations g WHERE g.teacher_id=?1 AND g.day=?2"
            " AND g.amount>" CONSUMED " ORDER BY g.id LIMIT 1),"
            " (SELECT COALESCE(sum(g.amount),0) FROM ai_donations g WHERE g.teacher_id=?1 AND g.day=?2)"
            DEBITS "WHERE c.teacher_id=?1 AND c.student_id=?1 AND c.day=?2 AND c.released=0", &s)) return -1;
        sqlite3_bind_int(s, 1, teacher);
        sqlite3_bind_int64(s, 2, day);
        if (sqlite3_step(s) != SQLITE_ROW) { sqlite3_finalize(s); return -1; }
        spent = sqlite3_column_int(s, 1);
        q->used = sqlite3_column_int(s, 0) - spent;
        q->donation = sqlite3_column_int64(s, 2);
        sqlite3_int64 total = sqlite3_column_int64(s, 3);
        sqlite3_finalize(s);
        if (total < spent || total > INT_MAX - q->limit) return -1;
        gifts = (int)total;
    }
    q->remaining = q->limit - q->used - q->donated;
    if (q->remaining < 0) q->remaining = 0;
    q->remaining += gifts - spent;
    q->used += spent;
    q->limit += gifts;
    q->blocked = q->applies && !q->remaining;
    return 0;
}

int quota_check(sqlite3 *db, int teacher, int user, int question, sqlite3_int64 day,
                int base, QuotaState *q) {
    if (quota_personal(db, teacher, user, day, base, q)) return -1;
    /* Each matching rule is an independent ceiling. "student" replaces
     * "teacher" only for that user. pool and question apply to everyone. */
    sqlite3_stmt *s = NULL;
    if (prepare(db,
        "SELECT l.scope,l.calls,l.tokens,l.cents,count(d.charge_id),COALESCE(sum(" TOKENS "),0),"
        " COALESCE(sum(" TOKENS "*d.unit_price),0),min(d.unit_price)"
        " FROM ai_quota_limits l LEFT JOIN (SELECT c.teacher_id,c.student_id,d.*" DEBITS
        " WHERE c.teacher_id=?1 AND c.day=?3 AND c.released=0) d ON"
        " l.scope='pool' OR (l.scope='question' AND d.question_id=?4)"
        " OR (l.scope IN ('teacher','student') AND d.student_id=?2)"
        " WHERE l.teacher_id=?1 AND (l.scope='pool' OR (l.scope='question' AND l.target_id=?4)"
        " OR (l.scope='student' AND l.target_id=?2 AND ?1<>?2)"
        " OR (l.scope='teacher' AND NOT EXISTS (SELECT 1 FROM ai_quota_limits x"
        " WHERE x.teacher_id=?1 AND x.scope='student' AND x.target_id=?2 AND ?1<>?2)))"
        " GROUP BY l.scope", &s)) return -1;
    sqlite3_bind_int(s, 1, teacher);
    sqlite3_bind_int(s, 2, user);
    sqlite3_bind_int64(s, 3, day);
    sqlite3_bind_int(s, 4, question);
    int rc, rate = price();
    while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
        const char *scope = (const char *)sqlite3_column_text(s, 0);
        int calls = sqlite3_column_int(s, 1), tokens = sqlite3_column_int(s, 2);
        sqlite3_int64 cents = sqlite3_column_int64(s, 3);
        int count = sqlite3_column_int(s, 4);
        if (!strcmp(scope, "question") || !strcmp(scope, "pool")) {
            if (count >= calls) q->blocked = 1;
            if (calls - count < q->remaining) q->remaining = calls - count;
        }
        if (count && tokens && sqlite3_column_int64(s, 5) + RESERVE > tokens) q->blocked = 1;
        if (cents && (!rate || (count && !sqlite3_column_int(s, 7)) ||
            sqlite3_column_int64(s, 6) + (sqlite3_int64)RESERVE * rate > cents * 10000)) q->blocked = 1;
    }
    sqlite3_finalize(s);
    if (q->blocked) q->remaining = 0;
    return rc == SQLITE_DONE ? 0 : -1;
}

int quota_reserve(sqlite3 *db, sqlite3_int64 charge, int question, sqlite3_int64 donation) {
    sqlite3_stmt *s = NULL;
    if (sqlite3_get_autocommit(db) || prepare(db,
        "INSERT INTO ai_quota_debits(charge_id,question_id,donation_id,unit_price) VALUES(?,?,?,?)", &s)) return -1;
    sqlite3_bind_int64(s, 1, charge);
    sqlite3_bind_int(s, 2, question);
    if (donation) sqlite3_bind_int64(s, 3, donation);
    sqlite3_bind_int(s, 4, price());
    return finish(s);
}

int quota_receipt(sqlite3 *db, sqlite3_int64 charge, int owner, const char *job, const cJSON *usage) {
    if (!job || !*job || strlen(job) > 128) return 0;
    int in = number(usage, "input_tokens", -1), out = number(usage, "output_tokens", -1);
    if (!charge && (in < 0 || out < 0)) return 0;
    sqlite3_stmt *s = NULL;
    if (prepare(db, "UPDATE ai_quota_debits SET job_id=?1,input_tokens=?2,output_tokens=?3"
        " WHERE input_tokens IS NULL AND ((?4>0 AND charge_id=?4 AND (job_id IS NULL OR job_id=?1))"
        " OR (?4=0 AND job_id=?1)) AND EXISTS"
        " (SELECT 1 FROM teacher_ai_charges WHERE id=charge_id AND student_id=?5 AND released=0)", &s)) return -1;
    sqlite3_bind_text(s, 1, job, -1, SQLITE_TRANSIENT);
    if (in >= 0 && out >= 0) {
        sqlite3_bind_int(s, 2, in);
        sqlite3_bind_int(s, 3, out);
    }
    sqlite3_bind_int64(s, 4, charge);
    sqlite3_bind_int(s, 5, owner);
    return finish(s);
}

static int active(sqlite3 *db, int id, const char *role) {
    sqlite3_stmt *s = NULL;
    if (prepare(db, ACTIVE_IDENTITY_SQL("?1", "?2"), &s)) return 0;
    sqlite3_bind_int(s, 1, id);
    sqlite3_bind_text(s, 2, role, -1, SQLITE_STATIC);
    int ok = sqlite3_step(s) == SQLITE_ROW;
    sqlite3_finalize(s);
    return ok;
}

/* All row sets below use fixed SELECTs of public text and numeric fields.
 * A NULL value means no receipt or no configured unit price. */
static int rows(sqlite3 *db, cJSON *out, const char *name, const char *sql,
                sqlite3_int64 actor, sqlite3_int64 day) {
    sqlite3_stmt *s = NULL;
    cJSON *list = cJSON_AddArrayToObject(out, name);
    if (!list || prepare(db, sql, &s)) return -1;
    sqlite3_bind_int64(s, 1, actor);
    if (sqlite3_bind_parameter_count(s) > 1) sqlite3_bind_int64(s, 2, day);
    int rc;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
        cJSON *item = cJSON_CreateObject();
        if (!item || !cJSON_AddItemToArray(list, item)) { cJSON_Delete(item); break; }
        for (int i = 0; i < sqlite3_column_count(s); ++i) {
            const char *key = sqlite3_column_name(s, i);
            int type = sqlite3_column_type(s, i);
            cJSON *value = type == SQLITE_TEXT
                ? cJSON_AddStringToObject(item, key, (const char *)sqlite3_column_text(s, i))
                : type == SQLITE_NULL ? cJSON_AddNullToObject(item, key)
                : cJSON_AddNumberToObject(item, key, sqlite3_column_double(s, i));
            if (!value) { sqlite3_finalize(s); return -1; }
        }
    }
    sqlite3_finalize(s);
    return rc == SQLITE_DONE ? 0 : -1;
}

static int save_limit(sqlite3 *db, const SessionInfo *actor, const cJSON *body, const char **code) {
    const char *scope = text(body, "scope");
    int admin = !strcmp(actor->role, "admin");
    int teacher = number(body, "teacher_id", actor->user_id);
    int target = number(body, "target_id", 0);
    int calls = number(body, "calls", 0), tokens = number(body, "tokens", 0);
    int cents = number(body, "cents", 0);
    const cJSON *reset = cJSON_GetObjectItemCaseSensitive(body, "reset");
    *code = "INVALID_REQUEST";
    if (!scope || (reset && !cJSON_IsBool(reset)) || teacher <= 0 || target < 0) return 400;
    int pool = !strcmp(scope, "pool"), student = !strcmp(scope, "student");
    int question = !strcmp(scope, "question");
    if (!pool && !student && !question && strcmp(scope, "teacher")) return 400;
    if (admin != pool || (!admin && actor->user_id != teacher)) {
        *code = "FORBIDDEN"; return 403;
    }
    if (!active(db, teacher, "teacher") || (student && !active(db, target, "student"))) {
        *code = "QUOTA_TARGET_UNAVAILABLE"; return 404;
    }
    if ((question || student) != (target > 0)) return 400;
    sqlite3_stmt *s = NULL;
    if (question) {
        if (prepare(db, "SELECT 1 FROM qdata WHERE key_name=CAST(? AS TEXT) AND value_name='teacher_id'"
            " AND value=CAST(? AS TEXT)", &s)) return 503;
        sqlite3_bind_int(s, 1, target);
        sqlite3_bind_int(s, 2, teacher);
        int rc = sqlite3_step(s);
        sqlite3_finalize(s);
        if (rc != SQLITE_ROW) { *code = "QUOTA_TARGET_UNAVAILABLE"; return 404; }
    }
    int remove = cJSON_IsTrue(reset);
    if (remove && (calls || tokens || cents)) return 400;
    if (!remove && (calls < 1 || calls > 10000 || tokens > 1000000000 ||
        (tokens && tokens < RESERVE) || cents < 0 || cents > 100000000)) return 400;
    if (cents && !price()) { *code = "QUOTA_PRICE_REQUIRED"; return 400; }
    if (prepare(db, remove ?
        "DELETE FROM ai_quota_limits WHERE teacher_id=? AND scope=? AND target_id=?" :
        "INSERT INTO ai_quota_limits(teacher_id,scope,target_id,calls,tokens,cents) VALUES(?,?,?,?,?,?)"
        " ON CONFLICT(teacher_id,scope,target_id) DO UPDATE SET calls=excluded.calls,"
        " tokens=excluded.tokens,cents=excluded.cents", &s)) return 503;
    sqlite3_bind_int(s, 1, teacher);
    sqlite3_bind_text(s, 2, scope, -1, SQLITE_STATIC);
    sqlite3_bind_int(s, 3, target);
    if (!remove) {
        sqlite3_bind_int(s, 4, calls);
        sqlite3_bind_int(s, 5, tokens);
        sqlite3_bind_int(s, 6, cents);
    }
    return finish(s) ? 503 : 200;
}

static int donate(sqlite3 *db, int user, const AppConfig *cfg, const cJSON *body,
                  sqlite3_int64 day, sqlite3_int64 now, cJSON *out, const char **code) {
    int teacher = number(body, "teacher_id", 0), amount = number(body, "amount", 0);
    const char *idem = text(body, "idempotency_key");
    *code = "INVALID_REQUEST";
    if (teacher <= 0 || amount <= 0 || amount > 10000 || !idem || strlen(idem) < 8 ||
        strlen(idem) > 80 || strspn(idem, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != strlen(idem))
        return 400;
    sqlite3_stmt *s = NULL;
    if (prepare(db, "SELECT id,teacher_id,amount,day FROM ai_donations WHERE student_id=? AND idem=?", &s)) return 503;
    sqlite3_bind_int(s, 1, user);
    sqlite3_bind_text(s, 2, idem, -1, SQLITE_STATIC);
    int rc = sqlite3_step(s);
    int replay = rc == SQLITE_ROW;
    sqlite3_int64 id = 0, expires = (day + 1) * 86400 - 28800;
    if (rc == SQLITE_ROW) {
        /* 响应丢失后的确认必须返回原流水，即使跨日或站点已停止新转赠。 */
        id = sqlite3_column_int64(s, 0);
        expires = (sqlite3_column_int64(s, 3) + 1) * 86400 - 28800;
        int match = teacher == sqlite3_column_int(s, 1) && amount == sqlite3_column_int(s, 2);
        sqlite3_finalize(s);
        if (!match) { *code = "IDEMPOTENCY_CONFLICT"; return 409; }
    } else {
        sqlite3_finalize(s);
        if (rc != SQLITE_DONE) return 503;
        /* 新客户端绑定 /me/quota 的结算日。旧请求未落库时不能消耗次日额度。
         * 不用 cJSON.valueint 读取 Unix 秒，以支持 2038 年后的时间。 */
        const cJSON *deadline = cJSON_GetObjectItemCaseSensitive(body, "expires_at");
        if (deadline) {
            double value = cJSON_GetNumberValue(deadline);
            if (!(value > 0 && value <= 9007199254740991.0) || (sqlite3_int64)value != value)
                return 400;
            if ((sqlite3_int64)value != expires) { *code = "DONATION_EXPIRED"; return 409; }
        }
        if (!donations_enabled()) { *code = "DONATIONS_DISABLED"; return 403; }
        if (prepare(db, "SELECT 1 FROM teacher_ai_credentials WHERE teacher_id=?1 AND enabled=1"
            " AND owner_key IN (" ACTIVE_IDENTITY_SQL("?1", "'teacher'") ")", &s)) return 503;
        sqlite3_bind_int(s, 1, teacher);
        rc = sqlite3_step(s);
        sqlite3_finalize(s);
        if (rc != SQLITE_ROW) { *code = "QUOTA_TARGET_UNAVAILABLE"; return 404; }
        QuotaState q;
        if (quota_personal(db, teacher, user, day, cfg->ai_student_daily_limit, &q)) return 503;
        if (amount > q.remaining) { *code = "DONATION_INSUFFICIENT_QUOTA"; return 400; }
        if (prepare(db, "INSERT INTO ai_donations(student_id,teacher_id,day,amount,created_at,idem)"
            " VALUES(?,?,?,?,?,?)", &s)) return 503;
        sqlite3_bind_int(s, 1, user);
        sqlite3_bind_int(s, 2, teacher);
        sqlite3_bind_int64(s, 3, day);
        sqlite3_bind_int(s, 4, amount);
        sqlite3_bind_int64(s, 5, now);
        sqlite3_bind_text(s, 6, idem, -1, SQLITE_STATIC);
        if (finish(s)) return 503;
        id = sqlite3_last_insert_rowid(db);
    }
    cJSON *gift = cJSON_AddObjectToObject(out, "donation");
    if (!gift || !cJSON_AddNumberToObject(gift, "id", (double)id) ||
        !cJSON_AddNumberToObject(gift, "teacher_id", teacher) ||
        !cJSON_AddNumberToObject(gift, "amount", amount) ||
        !cJSON_AddNumberToObject(gift, "expires_at", (double)expires)) return 503;
    return replay ? 200 : 201;
}

static int dashboard(sqlite3 *db, const AppConfig *cfg, const SessionInfo *actor, cJSON *out, sqlite3_int64 day) {
    int active_mode = cfg->ai_routing_mode && !strcmp(cfg->ai_routing_mode, "teacher");
    if (!cJSON_AddBoolToObject(out, "teacher_mode", active_mode) ||
        !cJSON_AddBoolToObject(out, "donations_enabled", active_mode && donations_enabled()) ||
        !cJSON_AddNumberToObject(out, "daily", cfg->ai_student_daily_limit) ||
        !cJSON_AddNumberToObject(out, "unit_price", price()) ||
        !cJSON_AddNumberToObject(out, "reserve", RESERVE)) return 503;
    if (!strcmp(actor->role, "student")) return 200;
    int teacher = !strcmp(actor->role, "teacher") ? actor->user_id : 0;
    if (rows(db, out, "rules", "SELECT teacher_id,scope,target_id,calls,tokens,cents FROM ai_quota_limits"
            " WHERE ?1=0 OR teacher_id=?1 ORDER BY teacher_id,scope,target_id", teacher, day) ||
        rows(db, out, "today",
            "SELECT count(*) AS calls,count(*) FILTER(WHERE c.student_id=c.teacher_id) AS own,"
            " count(*) FILTER(WHERE d.input_tokens IS NULL) AS pending,"
            " sum(d.input_tokens+d.output_tokens) AS tokens,"
            " CASE WHEN min(d.unit_price)>0 THEN sum((d.input_tokens+d.output_tokens)*d.unit_price) END AS micros"
            DEBITS "WHERE (?1=0 OR c.teacher_id=?1) AND c.day=?2 AND c.released=0", teacher, day)) return 503;
    return 200;
}

int quota_request(sqlite3 *db, const AppConfig *cfg, const char *token, const SessionInfo *actor,
                  const char *path, const cJSON *body, cJSON **out, const char **code) {
    *code = "QUOTA_UNAVAILABLE";
    *out = cJSON_CreateObject();
    int student = !strcmp(actor->role, "student"), teacher = !strcmp(actor->role, "teacher");
    int limits = !strcmp(path, "/api/v1/ai/quotas"), gifts = !strcmp(path, "/api/v1/donations");
    if (!*out) return 503;
    if ((limits && body && student) || (gifts && !student && (body || !teacher)) ||
        (!limits && !gifts && !teacher)) { *code = "FORBIDDEN"; return 403; }
    if (body && (!cfg->ai_routing_mode || strcmp(cfg->ai_routing_mode, "teacher"))) {
        *code = "TEACHER_MODE_REQUIRED"; return 409;
    }
    if (run(db, body ? "BEGIN IMMEDIATE" : "BEGIN")) return 503;
    sqlite3_int64 now = (sqlite3_int64)time(NULL), day = (now + 28800) / 86400;
    int status = 200;
    /* 等待写锁时，原会话可能因退出或改密而撤销，账号本身仍然正常。
     * 在同一事务内重读原令牌，核对最初的身份后才能写规则或转赠。 */
    SessionInfo current;
    if (session_lookup(db, token, &current) || current.user_id != actor->user_id ||
        strcmp(current.role, actor->role)) {
        status = 401;
        *code = "UNAUTHORIZED";
    } else if (limits) {
        if (body) status = save_limit(db, actor, body, code);
        if (status == 200) status = dashboard(db, cfg, actor, *out, day);
    } else if (gifts && body) status = donate(db, actor->user_id, cfg, body, day, now, *out, code);
    else if (gifts) {
#define GIFTS "SELECT g.id,g.teacher_id,g.student_id,g.amount,g.created_at,(g.day+1)*86400-28800 AS expires_at," \
              CONSUMED " AS used,g.day<?2 AS expired FROM ai_donations g WHERE "
        if (rows(db, *out, "donations", student ?
                GIFTS "g.student_id=?1 ORDER BY g.id DESC LIMIT 100" :
                GIFTS "g.teacher_id=?1 ORDER BY g.id DESC LIMIT 100", actor->user_id, day)) status = 503;
#undef GIFTS
    } else if (rows(db, *out, "usage", "SELECT c.id AS charge_id,c.created_at,c.released,"
        " d.question_id,d.donation_id" DEBITS
        " WHERE c.teacher_id=?1 AND d.donation_id IS NOT NULL ORDER BY c.id DESC LIMIT 100",
        actor->user_id, day)) status = 503;
    if (status < 400 && run(db, "COMMIT")) status = 503;
    if (status >= 400) run(db, "ROLLBACK");
    if (status == 503) *code = "QUOTA_UNAVAILABLE";
    return status;
}
