#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "accounts.h"
#include "conversations.h"
#include "audit.h"
#include "auth.h"
#include "db.h"
#include "kv_store.h"
#include "password.h"
#include "session_store.h"

/* 用户白名单投影。按用户名走 KV 主键，按 ID 走 users_id 部分索引。
 * 不把 password_hash 放进列表、响应或审计对象。 */
#define VALID_DEADLINE "f.value=CAST(CAST(f.value AS INTEGER) AS TEXT) " \
                       "AND CAST(f.value AS INTEGER) BETWEEN 1 AND 253402300799 "
#define USER_COLUMNS "CAST(i.value AS INTEGER),i.key_name,coalesce(n.value,i.key_name)," \
                     "r.value,coalesce(s.value,'active'),coalesce(t.value,0)," \
                     "CASE WHEN s.value='disabled' AND " VALID_DEADLINE "THEN f.value END "
#define USER_ROWS " FROM users i " \
    "JOIN users r ON r.key_name=i.key_name AND r.value_name='role' " \
    "LEFT JOIN users n ON n.key_name=i.key_name AND n.value_name='name' " \
    "LEFT JOIN users s ON s.key_name=i.key_name AND s.value_name='status' " \
    "LEFT JOIN users t ON t.key_name=i.key_name AND t.value_name='created_at' " \
    "LEFT JOIN users f ON f.key_name=i.key_name AND f.value_name='freeze_until' " \
    "WHERE i.value_name='id' "

static int thaw_expired(sqlite3 *db, const char *username, int id);

static const char *field(const cJSON *obj, const char *key) {
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, key));
}

static int user_id(const cJSON *obj) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(obj, "id");
    return id ? id->valueint : 0;
}

static cJSON *read_user(sqlite3_stmt *s) {
    cJSON *u = cJSON_CreateObject();
    if (!u || !cJSON_AddNumberToObject(u, "id", sqlite3_column_int(s, 0)) ||
        !cJSON_AddStringToObject(u, "username", (const char *)sqlite3_column_text(s, 1)) ||
        !cJSON_AddStringToObject(u, "name", (const char *)sqlite3_column_text(s, 2)) ||
        !cJSON_AddStringToObject(u, "role", (const char *)sqlite3_column_text(s, 3)) ||
        !cJSON_AddStringToObject(u, "status", (const char *)sqlite3_column_text(s, 4)) ||
        !cJSON_AddNumberToObject(u, "created_at", (double)sqlite3_column_int64(s, 5)) ||
        (sqlite3_column_type(s, 6) != SQLITE_NULL &&
         !cJSON_AddNumberToObject(u, "frozen_until", (double)sqlite3_column_int64(s, 6)))) {
        cJSON_Delete(u);
        return NULL;
    }
    return u;
}

static int lookup(sqlite3 *db, const char *username, int id, cJSON **out) {
    const char *sql = username ? "SELECT " USER_COLUMNS USER_ROWS "AND i.key_name=?1"
                               : "SELECT " USER_COLUMNS USER_ROWS "AND i.value=CAST(?1 AS TEXT)";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return 500;
    if (username) sqlite3_bind_text(stmt, 1, username, -1, SQLITE_STATIC);
    else sqlite3_bind_int(stmt, 1, id);
    int step = sqlite3_step(stmt);
    int status = step == SQLITE_DONE ? 404 : 500;
    if (step == SQLITE_ROW) {
        cJSON *user = read_user(stmt);
        if (user && user_id(user) > 0 && sqlite3_step(stmt) == SQLITE_DONE) {
            *out = user;
            status = 200;
        } else cJSON_Delete(user);
    }
    sqlite3_finalize(stmt);
    return status;
}

int account_get(sqlite3 *db, int id, cJSON *response) {
    if (sqlite3_get_autocommit(db) && thaw_expired(db, NULL, id)) return 500;
    cJSON *u = NULL;
    int status = lookup(db, NULL, id, &u);
    if (status == 200 && !cJSON_AddItemToObject(response, "user", u)) {
        cJSON_Delete(u);
        return 500;
    }
    return status;
}

/* 本人接口专有投影。一次查询保持昵称与资料来自同一快照，兼容尚未填写的旧账号。 */
int account_profile(sqlite3 *db, int id, cJSON *response) {
    const char *sql = "SELECT " USER_COLUMNS
        ",coalesce((SELECT value FROM users WHERE key_name=i.key_name AND value_name='avatar'),'books')"
        ",coalesce((SELECT value FROM users WHERE key_name=i.key_name AND value_name='subject'),'')"
        ",coalesce((SELECT value FROM users WHERE key_name=i.key_name AND value_name='bio'),'')"
        USER_ROWS "AND i.value=CAST(?1 AS TEXT)";
    sqlite3_stmt *s = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK) return 500;
    int step = sqlite3_bind_int(s, 1, id) == SQLITE_OK ? sqlite3_step(s) : SQLITE_ERROR;
    cJSON *user = step == SQLITE_ROW ? read_user(s) : NULL;
    int ok = user && cJSON_AddStringToObject(user, "avatar", (const char *)sqlite3_column_text(s, 7)) &&
             cJSON_AddStringToObject(user, "subject", (const char *)sqlite3_column_text(s, 8)) &&
             cJSON_AddStringToObject(user, "bio", (const char *)sqlite3_column_text(s, 9)) &&
             sqlite3_step(s) == SQLITE_DONE && cJSON_AddItemToObject(response, "user", user);
    sqlite3_finalize(s);
    if (!ok) cJSON_Delete(user);
    return ok ? 200 : step == SQLITE_DONE ? 404 : 500;
}

static int exec(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK;
}

static int finish(sqlite3 *db, int status) {
    if (status < 400) {
        if (exec(db, "COMMIT")) return status;
        status = 500;
    }
    exec(db, "ROLLBACK");
    return status;
}

/* count 和分页使用同一 WAL 快照。关键词用字面子串，% 和 _ 不作通配符。 */
#define FILTERS "AND (?1 IS NULL OR r.value=?1) AND (?2 IS NULL OR coalesce(s.value,'active')=?2) " \
                "AND (?3 IS NULL OR instr(i.key_name,?3)>0 OR instr(n.value,?3)>0) "
int account_list(sqlite3 *db, const char *role, const char *status, const char *keyword,
                 int page, int page_size, cJSON *response) {
    if (thaw_expired(db, NULL, 0)) return 500;
    static const char *queries[] = {
        "SELECT count(*)" USER_ROWS FILTERS,
        "SELECT " USER_COLUMNS USER_ROWS FILTERS "ORDER BY CAST(i.value AS INTEGER) DESC LIMIT ?4 OFFSET ?5"
    };
    cJSON *users = cJSON_AddArrayToObject(response, "users");
    if (!users || !cJSON_AddNumberToObject(response, "page", page) ||
        !cJSON_AddNumberToObject(response, "page_size", page_size) || !exec(db, "BEGIN")) return 500;
    sqlite3_stmt *stmt = NULL;
    for (int i = 0; i < 2; i++) {
        int all = i == 0 && !role && !status && !keyword;
        const char *sql = all ? "SELECT count(*) FROM users WHERE value_name='id'" : queries[i];
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) goto fail;
        if (!all) {
            sqlite3_bind_text(stmt, 1, role, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 2, status, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 3, keyword, -1, SQLITE_STATIC);
        }
        if (i == 0) {
            if (sqlite3_step(stmt) != SQLITE_ROW ||
                !cJSON_AddNumberToObject(response, "total", sqlite3_column_int(stmt, 0))) goto fail;
        } else {
            sqlite3_bind_int(stmt, 4, page_size);
            sqlite3_bind_int64(stmt, 5, (sqlite3_int64)(page - 1) * page_size);
            int step;
            while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
                cJSON *user = read_user(stmt);
                if (!user || !cJSON_AddItemToArray(users, user)) { cJSON_Delete(user); goto fail; }
            }
            if (step != SQLITE_DONE) goto fail;
        }
        sqlite3_finalize(stmt);
        stmt = NULL;
    }
    return finish(db, 200);
fail:
    sqlite3_finalize(stmt);
    return finish(db, 500);
}

static int record(sqlite3 *db, int actor, const char *module, const char *action, int id, int status) {
    char target[16];
    snprintf(target, sizeof(target), "%d", id);
    return audit_record(db, actor, module, action, id > 0 ? target : NULL, status);
}

/* 登录、详情只检查目标账号，列表按用户名顺序处理到期项。无到期项时不加写锁。
 * 取得写锁后重查，避免另一实例已改为永久禁用时误解冻。缺失或损坏的期限不自动恢复。 */
#define EXPIRED "SELECT f.key_name,CAST(i.value AS INTEGER) FROM users f " \
    "JOIN users i ON i.key_name=f.key_name AND i.value_name='id' " \
    "JOIN users s ON s.key_name=f.key_name AND s.value_name='status' AND s.value='disabled' " \
    "WHERE f.value_name='freeze_until' AND " VALID_DEADLINE \
    "AND CAST(f.value AS INTEGER)<=CAST(strftime('%s','now') AS INTEGER) "
static int thaw_expired(sqlite3 *db, const char *username, int id) {
    const char *sql = username ? EXPIRED "AND f.key_name=?1" :
                      id ? EXPIRED "AND i.value=CAST(?1 AS TEXT)" :
                      EXPIRED "AND f.key_name>?1 ORDER BY f.key_name LIMIT 1";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    int rc = id ? sqlite3_bind_int(stmt, 1, id)
                : sqlite3_bind_text(stmt, 1, username ? username : "", -1, SQLITE_STATIC);
    int step = rc == SQLITE_OK ? sqlite3_step(stmt) : SQLITE_ERROR;
    int own = step == SQLITE_ROW && sqlite3_get_autocommit(db);
    if (own) {
        sqlite3_reset(stmt);
        if (!exec(db, "BEGIN IMMEDIATE")) { sqlite3_finalize(stmt); return -1; }
        step = sqlite3_step(stmt);
    }
    while (step == SQLITE_ROW) {
        int target = sqlite3_column_int(stmt, 1);
        const char *key = (const char *)sqlite3_column_text(stmt, 0);
        char *name = key ? strdup(key) : NULL;
        sqlite3_reset(stmt);
        if (!name || target <= 0 || kv_delete(db, "users", name, "freeze_until") ||
            kv_set(db, "users", name, "status", "active") ||
            record(db, 0, "users", "auto_unfreeze", target, 200)) {
            free(name);
            step = SQLITE_ERROR;
            break;
        }
        if (username || id) { free(name); step = SQLITE_DONE; break; }
        rc = sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
        free(name);
        step = rc == SQLITE_OK ? sqlite3_step(stmt) : SQLITE_ERROR;
    }
    sqlite3_finalize(stmt);
    if (own) return finish(db, step == SQLITE_DONE ? 200 : 500) == 200 ? 0 : -1;
    return step == SQLITE_DONE ? 0 : -1;
}

static int issue_token(sqlite3 *db, cJSON *user, cJSON *response) {
    char token[SESSION_TOKEN_LEN + 1];
    return session_create(db, user_id(user), field(user, "role"), field(user, "name"),
                          token, sizeof(token)) || !cJSON_AddStringToObject(response, "token", token);
}

/* 使用 UPDATE 保持原行。若单次迁移写入失败，回到保存点且确认旧值仍在，
 * 允许已验证的登录继续，下次登录重试；事务本身出错则拒绝签发会话。 */
static int update_password(sqlite3 *db, const char *username, const char *hash) {
    sqlite3_stmt *s = NULL;
    const char *sql = "UPDATE users SET value=?2,updated_at=datetime('now') "
                      "WHERE key_name=?1 AND value_name='password_hash'";
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK) return -1;
    int ok = sqlite3_bind_text(s, 1, username, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_bind_text(s, 2, hash, -1, SQLITE_STATIC) == SQLITE_OK &&
             sqlite3_step(s) == SQLITE_DONE && sqlite3_changes(db) == 1;
    sqlite3_finalize(s);
    return ok ? 0 : -1;
}

static int migrate(sqlite3 *db, const char *username, const char *before, const char *after) {
    if (!exec(db, "SAVEPOINT rehash")) return -1;
    if (update_password(db, username, after)) {
        if (!exec(db, "ROLLBACK TO rehash")) return -1;
        char *stored = db_query_password_hash(db, username);
        int preserved = stored && strcmp(stored, before) == 0;
        free(stored);
        if (!preserved) return -1;
        fprintf(stderr, "[accounts] 密码升级未写入，保留原值并在下次登录重试\n");
    }
    return exec(db, "RELEASE rehash") ? 0 : -1;
}

int account_login(sqlite3 *db, const char *username, const char *password, cJSON *response) {
    if (thaw_expired(db, username, 0)) return 500;
    int status = 500, id = 0;
    /* 两个实例同时升级同一旧摘要时，后提交者重新验证一次新摘要。 */
    for (int attempt = 0; attempt < 2; attempt++) {
        cJSON *user = NULL;
        int found = lookup(db, username, 0, &user);
        if (found != 200) { status = found == 404 ? 401 : 500; break; }
        id = user_id(user);
        int active = !strcmp(field(user, "status"), "active");
        cJSON_Delete(user);
        user = NULL;
        if (!active) { status = 401; break; }

        char upgraded[PASSWORD_HASH_CAP];
        char *hash = db_query_password_hash(db, username);
        int legacy = 0, valid = password_verify(password, hash, &legacy);
        if (valid != 1 || (legacy && password_encode(password, upgraded)) ||
            !exec(db, "BEGIN IMMEDIATE")) {
            status = valid == 0 ? 401 : 500;
            free(hash);
            break;
        }
        char *current = db_query_password_hash(db, username);
        int changed = current && strcmp(current, hash);
        if (changed) {
            free(current);
            free(hash);
            status = finish(db, 401);
            if (legacy && !attempt) continue;
            break;
        }
        status = 500;
        if (current && lookup(db, NULL, id, &user) == 200) {
            if (strcmp(field(user, "username"), username) || strcmp(field(user, "status"), "active"))
                status = 401;
            else if ((!legacy || !migrate(db, username, hash, upgraded)) &&
                     !issue_token(db, user, response) &&
                     !record(db, id, "auth", "login", id, 200) &&
                     cJSON_AddItemToObject(response, "user", user)) {
                user = NULL;
                status = 200;
            }
        }
        free(hash);
        free(current);
        cJSON_Delete(user);
        status = finish(db, status);
        break;
    }
    if (status != 200 && record(db, id, "auth", "login", id, status))
        fprintf(stderr, "[accounts] 登录失败事件写入失败\n");
    return status;
}

int account_create(sqlite3 *db, const char *admin_token, const char *username,
                   const char *name, const char *role, const char *password, cJSON *response) {
    if (!admin_token && strcmp(role, "student")) return 403;
    char hash[PASSWORD_HASH_CAP];
    if (password_encode(password, hash) || !exec(db, "BEGIN IMMEDIATE")) return 500;
    SessionInfo actor = {0};
    if (admin_token) {
        if (session_lookup(db, admin_token, &actor)) return finish(db, 401);
        if (strcmp(actor.role, "admin")) return finish(db, 403);
    }
    int rc = db_create_named_user(db, username, hash, role, name);
    if (rc) return finish(db, rc == 1 ? 409 : 500);
    cJSON *user = NULL;
    if (lookup(db, username, 0, &user) != 200) return finish(db, 500);
    int id = user_id(user);
    if (!admin_token &&
        notifications_create(db, id, "system", "system:welcome", "欢迎使用 AI 题库",
                             "在题目页开始提问，个人中心可查看额度、学习记录与投稿进度。",
                             "/#me") != 0)
        fprintf(stderr, "[accounts] welcome_notify_failed\n");
    if ((!admin_token && issue_token(db, user, response)) ||
        record(db, admin_token ? actor.user_id : id, "users", admin_token ? "create" : "register", id, 201) ||
        !cJSON_AddItemToObject(response, "user", user)) {
        cJSON_Delete(user);
        return finish(db, 500);
    }
    return finish(db, 201);
}

static int check_old(sqlite3 *db, int id, const char *old_password, char **before) {
    cJSON *user = NULL;
    int status = lookup(db, NULL, id, &user);
    if (status != 200) return status;
    *before = db_query_password_hash(db, field(user, "username"));
    cJSON_Delete(user);
    int legacy = 0, valid = password_verify(old_password, *before, &legacy);
    return valid == 1 ? 200 : valid == 0 ? 401 : 500;
}

/* 密码更新、禁用、改角色与全部会话撤销一起提交。修改显示名只同步快照。 */
static int apply_change(sqlite3 *db, const cJSON *user, AccountChange change,
                        const char *value, const char *before, const cJSON *profile, cJSON *response) {
    const char *username = field(user, "username");
    int id = user_id(user);
    if (change == ACCOUNT_PASSWORD || change == ACCOUNT_RESET) {
        if (before) {
            char *current = db_query_password_hash(db, username);
            int match = current && !strcmp(current, before);
            free(current);
            if (!match) return 401;
        }
        if (update_password(db, username, value) || session_store_revoke_user(db, id) < 0 ||
            !cJSON_AddStringToObject(response, "status", "ok")) return 500;
        return 200;
    }
    if (change == ACCOUNT_FREEZE) {
        if (strcmp(field(user, "status"), "active")) return 409;
        time_t now = time(NULL);
        if (now <= 0) return 500;
        char deadline[32];
        snprintf(deadline, sizeof deadline, "%lld", (long long)now + 86400);
        if (kv_set(db, "users", username, "freeze_until", deadline)) return 500;
    } else if (change == ACCOUNT_STATUS && kv_delete(db, "users", username, "freeze_until")) {
        /* 手动恢复及改为永久禁用均须清除旧期限，即使 status 仍是 disabled。 */
        return 500;
    }
    const char *key = change == ACCOUNT_NAME ? "name" : change == ACCOUNT_ROLE ? "role" : "status";
    if (strcmp(field(user, key), value)) {
        if (kv_set(db, "users", username, key, value)) return 500;
        int rc = change == ACCOUNT_NAME ? session_store_rename_user(db, id, value)
                                        : session_store_revoke_user(db, id);
        if (rc < 0) return 500;
    }
    if (change == ACCOUNT_NAME) {
        /* 仅写入白名单字段。旧客户端只传 name 时保留已存资料。 */
        const char *keys[] = { "avatar", "subject", "bio" };
        for (size_t i = 0; i < sizeof keys / sizeof keys[0]; ++i) {
            const char *text = field(profile, keys[i]);
            if (text && kv_set(db, "users", username, keys[i], text)) return 500;
        }
        return account_profile(db, id, response);
    }
    return account_get(db, id, response);
}

int account_edit(sqlite3 *db, const char *token, int id, AccountChange change,
                 const char *value, const char *old_password, const cJSON *profile, cJSON *response) {
    static const char *actions[] = {"profile", "role", "status", "change_password", "reset_password", "freeze_24h"};
    char encoded[PASSWORD_HASH_CAP], *before = NULL;
    int status = 500;
    if (change == ACCOUNT_PASSWORD) {
        status = check_old(db, id, old_password, &before);
        if (status != 200) {
            if (status == 401) cJSON_AddStringToObject(response, "code", "INVALID_OLD_PASSWORD");
            free(before);
            return status;
        }
    }
    if (change == ACCOUNT_PASSWORD || change == ACCOUNT_RESET) {
        if (password_encode(value, encoded)) { free(before); return 500; }
        value = encoded;
    }
    if (!exec(db, "BEGIN IMMEDIATE")) { free(before); return 500; }
    SessionInfo actor;
    cJSON *user = NULL;
    int self = change == ACCOUNT_NAME || change == ACCOUNT_PASSWORD;
    if (session_lookup(db, token, &actor)) status = 401;
    else if (self ? actor.user_id != id : strcmp(actor.role, "admin")) status = 403;
    else if (actor.user_id == id &&
             ((change == ACCOUNT_ROLE && strcmp(value, "admin")) ||
              (change == ACCOUNT_STATUS && strcmp(value, "active")) || change == ACCOUNT_FREEZE)) status = 409;
    else if (!self && thaw_expired(db, NULL, id)) status = 500;
    else {
        status = lookup(db, NULL, id, &user);
        if (status == 200) status = apply_change(db, user, change, value, before, profile, response);
        if (status == 200 && record(db, actor.user_id, "users", actions[change], id, 200)) status = 500;
    }
    free(before);
    cJSON_Delete(user);
    return finish(db, status);
}
