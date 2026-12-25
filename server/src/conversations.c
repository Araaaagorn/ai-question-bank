#define _POSIX_C_SOURCE 200809L

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "conversations.h"
#include "account_identity.h"
#include "quota.h"

/* ── 建表 ──
 * created_at 统一用 strftime('%s','now')：仓库要求兼容 SQLite 3.35，
 * 不使用 3.38 才提供的 unixepoch()。
 * (conversation_id, job_id, role) 唯一索引是去重的唯一依据：重复回执、
 * 网络重试与"任务成功但上次写库失败"的补写都落在同一条记录上。 */
static const char schema[] =
    "CREATE TABLE IF NOT EXISTS conversation_nodes("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,"
    " conversation_id TEXT NOT NULL,"
    " owner_user_id INTEGER NOT NULL,"
    " question_id INTEGER NOT NULL,"
    " parent_id INTEGER,"
    " author_user_id INTEGER,"
    " role TEXT NOT NULL CHECK(role IN('user','assistant')),"
    " job_id TEXT,"
    " content TEXT NOT NULL,"
    " status TEXT NOT NULL DEFAULT 'pending'"
    "   CHECK(status IN('pending','succeeded','failed','cancelled')),"
    " is_recommended INTEGER NOT NULL DEFAULT 0 CHECK(is_recommended IN(0,1)),"
    " teaching_mode TEXT CHECK(teaching_mode IN('solve','hint','review')),"
    " created_at INTEGER NOT NULL);"
    "CREATE UNIQUE INDEX IF NOT EXISTS conv_nodes_job_role"
    " ON conversation_nodes(conversation_id,job_id,role);"
    "CREATE INDEX IF NOT EXISTS conv_nodes_tree"
    " ON conversation_nodes(conversation_id,parent_id,id);"
    "CREATE INDEX IF NOT EXISTS conv_nodes_owner"
    " ON conversation_nodes(owner_user_id,id DESC);"
    "CREATE TABLE IF NOT EXISTS notifications("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,"
    " user_id INTEGER NOT NULL,"
    " type TEXT NOT NULL,"
    " dedupe_key TEXT NOT NULL,"
    " title TEXT NOT NULL,"
    " content TEXT NOT NULL DEFAULT '',"
    " link TEXT NOT NULL DEFAULT '',"
    " is_read INTEGER NOT NULL DEFAULT 0 CHECK(is_read IN(0,1)),"
    " created_at INTEGER NOT NULL);"
    "CREATE UNIQUE INDEX IF NOT EXISTS notifications_dedupe"
    " ON notifications(user_id,dedupe_key);"
    "CREATE INDEX IF NOT EXISTS notifications_inbox"
    " ON notifications(user_id,is_read,id DESC);";

int conversations_init(sqlite3 *db) {
    if (db == NULL) return -1;
    sqlite3_busy_timeout(db, 5000);
    if (sqlite3_exec(db, schema, NULL, NULL, NULL) != SQLITE_OK) return -1;
    /* 旧库只加可空字段。并发实例可能已率先完成迁移，按最终列是否存在判断。 */
    if (sqlite3_table_column_metadata(db, NULL, "conversation_nodes", "teaching_mode",
                                      NULL, NULL, NULL, NULL, NULL) == SQLITE_OK) return 0;
    if (sqlite3_exec(db, "ALTER TABLE conversation_nodes ADD COLUMN teaching_mode TEXT "
                         "CHECK(teaching_mode IN('solve','hint','review'))",
                     NULL, NULL, NULL) == SQLITE_OK) return 0;
    return sqlite3_table_column_metadata(db, NULL, "conversation_nodes", "teaching_mode",
                                         NULL, NULL, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

/* ── 小工具 ── */

static int prepare(sqlite3 *db, const char *sql, sqlite3_stmt **out) {
    return sqlite3_prepare_v2(db, sql, -1, out, NULL) == SQLITE_OK ? 0 : -1;
}

/* 按 UTF-8 边界截断，避免把多字节字符切成半个。 */
static char *truncate_utf8(const char *text, size_t limit) {
    if (text == NULL) return NULL;
    size_t len = strlen(text);
    if (len <= limit) return strdup(text);
    size_t cut = limit;
    while (cut > 0 && ((unsigned char)text[cut] & 0xC0) == 0x80) cut--;
    char *out = malloc(cut + 1);
    if (out == NULL) return NULL;
    memcpy(out, text, cut);
    out[cut] = '\0';
    return out;
}

static int add_int64(cJSON *object, const char *name, sqlite3_int64 value) {
    return cJSON_AddNumberToObject(object, name, (double)value) != NULL ? 0 : -1;
}

/* ── 节点写入 ── */

static sqlite3_int64 last_assistant(sqlite3 *db, const char *conversation_id) {
    sqlite3_stmt *st = NULL;
    sqlite3_int64 id = 0;
    if (prepare(db, "SELECT id FROM conversation_nodes WHERE conversation_id=?1 AND role='assistant'"
                    " ORDER BY id DESC LIMIT 1", &st) == 0) {
        sqlite3_bind_text(st, 1, conversation_id, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) id = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    return id;
}

static sqlite3_int64 find_node_id(sqlite3 *db, const char *job_id, const char *role) {
    sqlite3_stmt *st = NULL;
    sqlite3_int64 id = 0;
    if (prepare(db, "SELECT id FROM conversation_nodes WHERE job_id=?1 AND role=?2"
                    " ORDER BY id DESC LIMIT 1", &st) == 0) {
        sqlite3_bind_text(st, 1, job_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, role, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) id = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    return id;
}

int conversation_begin(sqlite3 *db, const ConversationTurn *turn) {
    if (db == NULL || turn == NULL || turn->conversation_id == NULL || turn->job_id == NULL ||
        turn->message == NULL || turn->user_id <= 0 || turn->question_id <= 0) return -1;
    sqlite3_int64 parent = turn->parent_node_id;
    if (parent <= 0) parent = last_assistant(db, turn->conversation_id);
    sqlite3_stmt *st = NULL;
    if (prepare(db, "INSERT INTO conversation_nodes(conversation_id,owner_user_id,question_id,"
                    "parent_id,author_user_id,role,job_id,content,status,is_recommended,teaching_mode,created_at)"
                    " VALUES(?1,?2,?3,?4,?2,'user',?5,?6,'pending',0,?7,"
                    " CAST(strftime('%s','now') AS INTEGER))"
                    " ON CONFLICT(conversation_id,job_id,role) DO NOTHING", &st)) return -1;
    sqlite3_bind_text(st, 1, turn->conversation_id, -1, SQLITE_STATIC);
    sqlite3_bind_int(st, 2, turn->user_id);
    sqlite3_bind_int(st, 3, turn->question_id);
    if (parent > 0) sqlite3_bind_int64(st, 4, parent);
    else sqlite3_bind_null(st, 4);
    sqlite3_bind_text(st, 5, turn->job_id, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 6, turn->message, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 7, turn->mode, -1, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : -1;
}

int conversation_settle(sqlite3 *db, const char *job_id, const char *status, const char *reply) {
    if (db == NULL || job_id == NULL || status == NULL) return -1;
    const char *terminal = NULL;
    if (strcmp(status, "succeeded") == 0) terminal = "succeeded";
    else if (strcmp(status, "failed") == 0) terminal = "failed";
    else if (strcmp(status, "cancelled") == 0) terminal = "cancelled";
    else return 0;  /* queued/running/未知状态不落终态 */

    sqlite3_int64 node = find_node_id(db, job_id, "user");
    if (node <= 0) return 0;  /* 节点未落库（例如提交回执丢失）时不臆造记录 */

    char conversation[64] = {0};
    int owner = 0, question = 0;
    sqlite3_stmt *st = NULL;
    if (prepare(db, "SELECT conversation_id,owner_user_id,question_id FROM conversation_nodes"
                    " WHERE id=?1", &st)) return -1;
    sqlite3_bind_int64(st, 1, node);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *value = (const char *)sqlite3_column_text(st, 0);
        if (value != NULL) snprintf(conversation, sizeof(conversation), "%s", value);
        owner = sqlite3_column_int(st, 1);
        question = sqlite3_column_int(st, 2);
    }
    sqlite3_finalize(st);
    if (conversation[0] == '\0' || owner <= 0) return -1;

    if (prepare(db, "UPDATE conversation_nodes SET status=?1 WHERE id=?2", &st)) return -1;
    sqlite3_bind_text(st, 1, terminal, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, node);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return -1;
    if (strcmp(terminal, "succeeded") != 0 || reply == NULL) return 0;

    /* 助手节点只在任务成功时创建；重复回执由唯一索引吸收。 */
    if (prepare(db, "INSERT INTO conversation_nodes(conversation_id,owner_user_id,question_id,"
                    "parent_id,author_user_id,role,job_id,content,status,is_recommended,created_at)"
                    " VALUES(?1,?2,?3,?4,NULL,'assistant',?5,?6,'succeeded',0,"
                    " CAST(strftime('%s','now') AS INTEGER))"
                    " ON CONFLICT(conversation_id,job_id,role) DO NOTHING", &st)) return -1;
    sqlite3_bind_text(st, 1, conversation, -1, SQLITE_STATIC);
    sqlite3_bind_int(st, 2, owner);
    sqlite3_bind_int(st, 3, question);
    sqlite3_bind_int64(st, 4, node);
    sqlite3_bind_text(st, 5, job_id, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 6, reply, -1, SQLITE_STATIC);
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : -1;
}

int conversation_expire(sqlite3 *db, const char *job_id) {
    if (db == NULL || job_id == NULL) return -1;
    sqlite3_stmt *st = NULL;
    if (prepare(db, "UPDATE conversation_nodes SET status='failed'"
                    " WHERE job_id=?1 AND role='user' AND status='pending'", &st)) return -1;
    sqlite3_bind_text(st, 1, job_id, -1, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : -1;
}

/* ── 节点树 ── */

cJSON *conversation_tree(sqlite3 *db, int user_id, const char *conversation_id, int *status) {
    *status = 404;
    if (db == NULL || conversation_id == NULL || conversation_id[0] == '\0') return NULL;

    sqlite3_stmt *st = NULL;
    if (prepare(db, "SELECT owner_user_id,question_id,teaching_mode FROM conversation_nodes"
                    " WHERE conversation_id=?1 ORDER BY id LIMIT 1", &st)) { *status = 500; return NULL; }
    sqlite3_bind_text(st, 1, conversation_id, -1, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    int owner = rc == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
    int question = rc == SQLITE_ROW ? sqlite3_column_int(st, 1) : 0;
    const char *mode = rc == SQLITE_ROW ? (const char *)sqlite3_column_text(st, 2) : NULL;
    const char *teaching_mode = mode && !strcmp(mode, "hint") ? "hint" :
                                mode && !strcmp(mode, "review") ? "review" : "solve";
    sqlite3_finalize(st);
    if (rc != SQLITE_ROW || owner != user_id) return NULL;  /* 404：不泄露存在性 */

    cJSON *root = cJSON_CreateObject(), *nodes = cJSON_CreateArray(), *edges = cJSON_CreateArray();
    if (root == NULL || nodes == NULL || edges == NULL) {
        cJSON_Delete(root); cJSON_Delete(nodes); cJSON_Delete(edges);
        *status = 500; return NULL;
    }
    if (cJSON_AddStringToObject(root, "conversation_id", conversation_id) == NULL ||
        cJSON_AddStringToObject(root, "mode", teaching_mode) == NULL ||
        add_int64(root, "question_id", question) != 0) {
        cJSON_Delete(root); cJSON_Delete(nodes); cJSON_Delete(edges);
        *status = 500; return NULL;
    }

    /* 先收集 assistant 已存在的父节点：用于标记"等回复"的用户节点。
     * 数量级为单会话 24 条以内，线性扫描足够。 */
    sqlite3_int64 answered[64];
    size_t answered_count = 0;

    if (prepare(db, "SELECT id,parent_id,role,author_user_id,job_id,content,status,"
                    "is_recommended,created_at FROM conversation_nodes"
                    " WHERE conversation_id=?1 ORDER BY id", &st)) {
        cJSON_Delete(root); cJSON_Delete(nodes); cJSON_Delete(edges);
        *status = 500; return NULL;
    }
    sqlite3_bind_text(st, 1, conversation_id, -1, SQLITE_STATIC);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        sqlite3_int64 id = sqlite3_column_int64(st, 0);
        int has_parent = sqlite3_column_type(st, 1) != SQLITE_NULL;
        sqlite3_int64 parent = has_parent ? sqlite3_column_int64(st, 1) : 0;
        const char *role = (const char *)sqlite3_column_text(st, 2);
        const char *job = (const char *)sqlite3_column_text(st, 4);
        const char *content = (const char *)sqlite3_column_text(st, 5);
        const char *state = (const char *)sqlite3_column_text(st, 6);
        cJSON *node = cJSON_CreateObject();
        if (node == NULL) break;
        add_int64(node, "id", id);
        if (has_parent) add_int64(node, "parent_id", parent);
        else cJSON_AddNullToObject(node, "parent_id");
        cJSON_AddStringToObject(node, "role", role != NULL ? role : "user");
        cJSON_AddStringToObject(node, "content", content != NULL ? content : "");
        cJSON_AddStringToObject(node, "status", state != NULL ? state : "pending");
        if (job != NULL) cJSON_AddStringToObject(node, "job_id", job);
        else cJSON_AddNullToObject(node, "job_id");
        cJSON_AddBoolToObject(node, "is_recommended", sqlite3_column_int(st, 7) != 0);
        add_int64(node, "created_at", sqlite3_column_int64(st, 8));
        if (role != NULL && strcmp(role, "assistant") == 0 && has_parent) {
            if (answered_count < sizeof(answered) / sizeof(answered[0])) answered[answered_count++] = parent;
        }
        cJSON_AddItemToArray(nodes, node);
        if (has_parent) {
            cJSON *edge = cJSON_CreateObject();
            if (edge == NULL) break;
            add_int64(edge, "parent_id", parent);
            add_int64(edge, "child_id", id);
            cJSON_AddItemToArray(edges, edge);
        }
    }
    sqlite3_finalize(st);

    /* 二次遍历补 awaiting_reply：用户节点有 job_id 但没有 assistant 子节点。 */
    cJSON *node = NULL;
    cJSON_ArrayForEach(node, nodes) {
        cJSON *role = cJSON_GetObjectItemCaseSensitive(node, "role");
        cJSON *job = cJSON_GetObjectItemCaseSensitive(node, "job_id");
        if (!cJSON_IsString(role) || strcmp(role->valuestring, "user") != 0 ||
            !cJSON_IsString(job)) continue;
        cJSON *id = cJSON_GetObjectItemCaseSensitive(node, "id");
        int replied = 0;
        for (size_t i = 0; i < answered_count; i++) {
            if (id != NULL && (sqlite3_int64)id->valuedouble == answered[i]) { replied = 1; break; }
        }
        cJSON_AddBoolToObject(node, "awaiting_reply", !replied);
    }
    cJSON_AddItemToObject(root, "nodes", nodes);
    cJSON_AddItemToObject(root, "edges", edges);
    *status = 200;
    return root;
}

cJSON *conversation_history(sqlite3 *db, int user_id, const char *conversation_id,
                            int question_id, sqlite3_int64 node_id, int *status) {
    *status = 404;
    if (db == NULL || conversation_id == NULL || node_id <= 0) return NULL;

    sqlite3_stmt *st = NULL;
    if (prepare(db, "SELECT conversation_id,owner_user_id,question_id FROM conversation_nodes"
                    " WHERE id=?1", &st)) { *status = 500; return NULL; }
    sqlite3_bind_int64(st, 1, node_id);
    int rc = sqlite3_step(st);
    int ok = 0;
    if (rc == SQLITE_ROW) {
        const char *conversation = (const char *)sqlite3_column_text(st, 0);
        ok = conversation != NULL && strcmp(conversation, conversation_id) == 0 &&
             sqlite3_column_int(st, 1) == user_id && sqlite3_column_int(st, 2) == question_id;
    }
    sqlite3_finalize(st);
    if (!ok) return NULL;  /* 跨用户/跨题/跨会话一律 404 */

    /* 根到父节点：沿 parent_id 上溯，成功态消息才进入推理上下文。 */
    if (prepare(db, "WITH RECURSIVE path(id,parent_id,role,content,status,depth) AS ("
                    " SELECT id,parent_id,role,content,status,0 FROM conversation_nodes WHERE id=?1"
                    " UNION ALL"
                    " SELECT n.id,n.parent_id,n.role,n.content,n.status,path.depth+1"
                    " FROM conversation_nodes n JOIN path ON n.id=path.parent_id"
                    " WHERE path.depth<64)"
                    " SELECT role,content FROM path WHERE status='succeeded'"
                    " ORDER BY depth DESC", &st)) { *status = 500; return NULL; }
    sqlite3_bind_int64(st, 1, node_id);
    cJSON *history = cJSON_CreateArray();
    if (history == NULL) { sqlite3_finalize(st); *status = 500; return NULL; }
    size_t bytes = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char *role = (const char *)sqlite3_column_text(st, 0);
        const char *content = (const char *)sqlite3_column_text(st, 1);
        if (role == NULL || content == NULL) continue;
        bytes += strlen(content);
        if (bytes > 64000 || cJSON_GetArraySize(history) >= 24) {
            sqlite3_finalize(st);
            cJSON_Delete(history);
            *status = 409;
            return NULL;
        }
        cJSON *item = cJSON_CreateObject();
        if (item == NULL) continue;
        cJSON_AddStringToObject(item, "role", role);
        cJSON_AddStringToObject(item, "content", content);
        cJSON_AddItemToArray(history, item);
    }
    sqlite3_finalize(st);
    *status = 200;
    return history;
}

int conversation_recommend(sqlite3 *db, int user_id, sqlite3_int64 node_id, int value, int *status) {
    *status = 404;
    if (db == NULL || node_id <= 0) return -1;
    sqlite3_stmt *st = NULL;
    if (prepare(db, "SELECT owner_user_id,role FROM conversation_nodes WHERE id=?1", &st)) {
        *status = 500; return -1;
    }
    sqlite3_bind_int64(st, 1, node_id);
    int rc = sqlite3_step(st);
    int owner = rc == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
    const char *role = rc == SQLITE_ROW ? (const char *)sqlite3_column_text(st, 1) : NULL;
    int assistant = role != NULL && strcmp(role, "assistant") == 0;
    sqlite3_finalize(st);
    if (rc != SQLITE_ROW || owner != user_id) return -1;
    if (!assistant) { *status = 400; return -1; }  /* 只允许标记助手回复 */

    if (prepare(db, "UPDATE conversation_nodes SET is_recommended=?1 WHERE id=?2 AND owner_user_id=?3",
                &st)) { *status = 500; return -1; }
    sqlite3_bind_int(st, 1, value ? 1 : 0);
    sqlite3_bind_int64(st, 2, node_id);
    sqlite3_bind_int(st, 3, user_id);
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    *status = rc == SQLITE_DONE ? 200 : 500;
    return rc == SQLITE_DONE ? 0 : -1;
}

/* ── 通知 ── */

int notifications_create(sqlite3 *db, int user_id, const char *type, const char *dedupe_key,
                         const char *title, const char *content, const char *link) {
    if (db == NULL || user_id <= 0 || type == NULL || dedupe_key == NULL || title == NULL) return -1;
    sqlite3_stmt *st = NULL;
    if (prepare(db, "INSERT INTO notifications(user_id,type,dedupe_key,title,content,link,is_read,"
                    "created_at) VALUES(?1,?2,?3,?4,?5,?6,0,CAST(strftime('%s','now') AS INTEGER))"
                    " ON CONFLICT(user_id,dedupe_key) DO NOTHING", &st)) return -1;
    sqlite3_bind_int(st, 1, user_id);
    sqlite3_bind_text(st, 2, type, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, dedupe_key, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 4, title, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 5, content != NULL ? content : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 6, link != NULL ? link : "", -1, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : -1;
}

static int unread_count(sqlite3 *db, int user_id) {
    sqlite3_stmt *st = NULL;
    int count = 0;
    if (prepare(db, "SELECT count(*) FROM notifications WHERE user_id=?1 AND is_read=0", &st) == 0) {
        sqlite3_bind_int(st, 1, user_id);
        if (sqlite3_step(st) == SQLITE_ROW) count = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    return count;
}

cJSON *notifications_list(sqlite3 *db, int user_id, int unread_only, int limit, int *status) {
    *status = 500;
    if (db == NULL || user_id <= 0) { *status = 401; return NULL; }
    if (limit < 1 || limit > 100) limit = 20;
    sqlite3_stmt *st = NULL;
    const char *sql = unread_only
        ? "SELECT id,type,title,content,link,is_read,created_at FROM notifications"
          " WHERE user_id=?1 AND is_read=0 ORDER BY id DESC LIMIT ?2"
        : "SELECT id,type,title,content,link,is_read,created_at FROM notifications"
          " WHERE user_id=?1 ORDER BY id DESC LIMIT ?2";
    if (prepare(db, sql, &st)) return NULL;
    sqlite3_bind_int(st, 1, user_id);
    sqlite3_bind_int(st, 2, limit);
    cJSON *root = cJSON_CreateObject(), *items = cJSON_CreateArray();
    if (root == NULL || items == NULL) {
        cJSON_Delete(root); cJSON_Delete(items); return NULL;
    }
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        cJSON *item = cJSON_CreateObject();
        if (item == NULL) break;
        add_int64(item, "id", sqlite3_column_int64(st, 0));
        cJSON_AddStringToObject(item, "type", (const char *)sqlite3_column_text(st, 1));
        cJSON_AddStringToObject(item, "title", (const char *)sqlite3_column_text(st, 2));
        cJSON_AddStringToObject(item, "content", (const char *)sqlite3_column_text(st, 3));
        cJSON_AddStringToObject(item, "link", (const char *)sqlite3_column_text(st, 4));
        cJSON_AddBoolToObject(item, "is_read", sqlite3_column_int(st, 5) != 0);
        add_int64(item, "created_at", sqlite3_column_int64(st, 6));
        cJSON_AddItemToArray(items, item);
    }
    sqlite3_finalize(st);
    cJSON_AddItemToObject(root, "items", items);
    cJSON_AddNumberToObject(root, "unread", unread_count(db, user_id));
    *status = 200;
    return root;
}

int notifications_mark(sqlite3 *db, int user_id, const cJSON *input, int *updated, int *status) {
    *status = 400;
    *updated = 0;
    if (db == NULL || user_id <= 0) { *status = 401; return -1; }
    cJSON *all = cJSON_GetObjectItemCaseSensitive(input, "all");
    cJSON *ids = cJSON_GetObjectItemCaseSensitive(input, "ids");
    if (!cJSON_IsBool(all) && !cJSON_IsArray(ids)) return -1;
    sqlite3_stmt *st = NULL;
    if (cJSON_IsBool(all) && cJSON_IsTrue(all)) {
        if (prepare(db, "UPDATE notifications SET is_read=1 WHERE user_id=?1 AND is_read=0", &st)) {
            *status = 500; return -1;
        }
        sqlite3_bind_int(st, 1, user_id);
        int rc = sqlite3_step(st);
        if (rc == SQLITE_DONE) *updated = sqlite3_changes(db);
        sqlite3_finalize(st);
        *status = rc == SQLITE_DONE ? 200 : 500;
        return rc == SQLITE_DONE ? 0 : -1;
    }
    int count = cJSON_GetArraySize(ids);
    if (count < 1 || count > 100) return -1;
    if (prepare(db, "UPDATE notifications SET is_read=1 WHERE id=?1 AND user_id=?2 AND is_read=0", &st)) {
        *status = 500; return -1;
    }
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_GetArrayItem(ids, i);
        if (!cJSON_IsNumber(item) || item->valuedouble <= 0) {
            sqlite3_finalize(st); return -1;
        }
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)item->valuedouble);
        sqlite3_bind_int(st, 2, user_id);
        if (sqlite3_step(st) == SQLITE_DONE) *updated += sqlite3_changes(db);
    }
    sqlite3_finalize(st);
    *status = 200;
    return 0;
}

/* ── 个人中心 ── */

static int quota_reset_text(time_t now, char *out, size_t capacity) {
    sqlite3_int64 day = ((sqlite3_int64)now + 28800) / 86400;
    time_t reset = (time_t)((day + 1) * 86400 - 28800);
    struct tm utc;
    if (gmtime_r(&reset, &utc) == NULL) return -1;
    return strftime(out, capacity, "%Y-%m-%dT%H:%M:%SZ", &utc) > 0 ? 0 : -1;
}

cJSON *me_quota(sqlite3 *db, int user_id, const AppConfig *cfg, int *status) {
    *status = 500;
    if (db == NULL || user_id <= 0 || cfg == NULL) { *status = 401; return NULL; }
    time_t now = time(NULL);
    if (now < 0) return NULL;
    sqlite3_int64 day = ((sqlite3_int64)now + 28800) / 86400;
    int limit = cfg->ai_student_daily_limit;
    char reset[32] = "";
    if (quota_reset_text(now, reset, sizeof(reset)) != 0) return NULL;

    cJSON *root = cJSON_CreateObject();
    cJSON *teachers = root ? cJSON_AddArrayToObject(root, "teachers") : NULL;
    if (!teachers || !cJSON_AddNumberToObject(root, "limit", limit) ||
        !cJSON_AddStringToObject(root, "reset_at", reset) ||
        !cJSON_AddStringToObject(root, "timezone", "Asia/Shanghai")) {
        cJSON_Delete(root);
        return NULL;
    }

    /* 与转赠和调用共用有效身份判断。禁用、冻结、角色变更时不再列出，
     * 恢复后按原凭证绑定和当日流水重新计算，不重置额度。 */
    sqlite3_stmt *st = NULL;
    if (prepare(db, "SELECT c.teacher_id,c.model,coalesce(n.value,c.owner_key)"
                    " FROM teacher_ai_credentials c"
                    " LEFT JOIN users n ON n.key_name=c.owner_key AND n.value_name='name'"
                    " WHERE c.enabled=1 AND c.owner_key IN ("
                    ACTIVE_IDENTITY_SQL("c.teacher_id", "'teacher'")
                    ") ORDER BY c.teacher_id", &st)) {
        cJSON_Delete(root); return NULL;
    }
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        int teacher = sqlite3_column_int(st, 0);
        QuotaState q;
        if (quota_personal(db, teacher, user_id, day, limit, &q)) break;
        int used = q.used + q.donated;
        cJSON *item = cJSON_CreateObject();
        if (!item || add_int64(item, "teacher_id", teacher) ||
            !cJSON_AddStringToObject(item, "name", (const char *)sqlite3_column_text(st, 2)) ||
            !cJSON_AddStringToObject(item, "model", (const char *)sqlite3_column_text(st, 1)) ||
            !cJSON_AddNumberToObject(item, "limit", q.limit) ||
            !cJSON_AddNumberToObject(item, "donated", q.donated) ||
            !cJSON_AddNumberToObject(item, "used", used) ||
            !cJSON_AddNumberToObject(item, "remaining", q.remaining) ||
            !cJSON_AddStringToObject(item, "reset_at", reset) ||
            !cJSON_AddNumberToObject(item, "call_count", q.used) ||
            !cJSON_AddItemToArray(teachers, item)) {
            cJSON_Delete(item);
            break;
        }
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { cJSON_Delete(root); return NULL; }
    *status = 200;
    return root;
}

cJSON *me_activity(sqlite3 *db, int user_id, int limit, int *status) {
    *status = 500;
    if (db == NULL || user_id <= 0) { *status = 401; return NULL; }
    if (limit < 1 || limit > 50) limit = 20;

    cJSON *root = cJSON_CreateObject(), *asked = cJSON_CreateArray(),
           *submissions = cJSON_CreateArray();
    if (root == NULL || asked == NULL || submissions == NULL) {
        cJSON_Delete(root); cJSON_Delete(asked); cJSON_Delete(submissions);
        return NULL;
    }

    sqlite3_stmt *st = NULL;
    if (prepare(db, "SELECT n.id,n.conversation_id,n.question_id,n.content,n.status,n.created_at,"
                    " EXISTS(SELECT 1 FROM conversation_nodes a WHERE a.parent_id=n.id"
                    "        AND a.role='assistant')"
                    " FROM conversation_nodes n WHERE n.owner_user_id=?1 AND n.role='user'"
                    " ORDER BY n.id DESC LIMIT ?2", &st)) goto fail;
    sqlite3_bind_int(st, 1, user_id);
    sqlite3_bind_int(st, 2, limit);
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        char *preview = truncate_utf8((const char *)sqlite3_column_text(st, 3), 120);
        cJSON *item = cJSON_CreateObject();
        if (item == NULL) { free(preview); break; }
        add_int64(item, "node_id", sqlite3_column_int64(st, 0));
        cJSON_AddStringToObject(item, "conversation_id", (const char *)sqlite3_column_text(st, 1));
        add_int64(item, "question_id", sqlite3_column_int64(st, 2));
        cJSON_AddStringToObject(item, "message", preview != NULL ? preview : "");
        cJSON_AddStringToObject(item, "status", (const char *)sqlite3_column_text(st, 4));
        cJSON_AddBoolToObject(item, "has_reply", sqlite3_column_int(st, 6) != 0);
        add_int64(item, "created_at", sqlite3_column_int64(st, 5));
        free(preview);
        cJSON_AddItemToArray(asked, item);
    }
    sqlite3_finalize(st);
    st = NULL;
    if (rc != SQLITE_DONE) goto fail;

    if (prepare(db, "SELECT id,status,content,approved_question_id,target_question_id,updated_at"
                    " FROM submissions WHERE student_id=?1 ORDER BY id DESC LIMIT ?2", &st)) goto fail;
    sqlite3_bind_int(st, 1, user_id);
    sqlite3_bind_int(st, 2, limit);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        char *preview = truncate_utf8((const char *)sqlite3_column_text(st, 2), 120);
        cJSON *item = cJSON_CreateObject();
        if (item == NULL) { free(preview); break; }
        add_int64(item, "id", sqlite3_column_int64(st, 0));
        cJSON_AddStringToObject(item, "status", (const char *)sqlite3_column_text(st, 1));
        cJSON_AddStringToObject(item, "content", preview != NULL ? preview : "");
        add_int64(item, "approved_question_id", sqlite3_column_int64(st, 3));
        add_int64(item, "target_question_id", sqlite3_column_int64(st, 4));
        add_int64(item, "updated_at", sqlite3_column_int64(st, 5));
        free(preview);
        cJSON_AddItemToArray(submissions, item);
    }
    sqlite3_finalize(st);
    st = NULL;
    if (rc != SQLITE_DONE) goto fail;

    sqlite3_int64 calls = 0;
    if (prepare(db, "SELECT COALESCE(SUM(used),0) FROM teacher_ai_usage"
                    " WHERE student_id=?1 AND day=?2", &st)) goto fail;
    sqlite3_bind_int(st, 1, user_id);
    sqlite3_bind_int64(st, 2, ((sqlite3_int64)time(NULL) + 28800) / 86400);
    if (sqlite3_step(st) == SQLITE_ROW) calls = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    cJSON_AddItemToObject(root, "questions", asked);
    cJSON_AddItemToObject(root, "submissions", submissions);
    cJSON_AddNumberToObject(root, "ai_calls_today", (double)calls);
    *status = 200;
    return root;

fail:
    sqlite3_finalize(st);
    cJSON_Delete(root); cJSON_Delete(asked); cJSON_Delete(submissions);
    return NULL;
}
