#include <stdio.h>
#include "submissions.h"

/* 迁移与建表共用 SQLite 写锁，多个进程同时启动时不会重复迁移。
 * 不依赖 JSON1 或 unixepoch()，兼容仓库要求的 SQLite 3.35。 */
static const char schema[] =
    "CREATE TABLE IF NOT EXISTS submissions("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,student_id INTEGER NOT NULL,"
    " target_teacher_id INTEGER,target_question_id INTEGER,"
    " base_question_version INTEGER,base_question TEXT,"
    " content TEXT NOT NULL,type TEXT NOT NULL,answer TEXT NOT NULL,"
    " analysis TEXT NOT NULL,options TEXT NOT NULL,knowledge_points TEXT NOT NULL,"
    " status TEXT NOT NULL DEFAULT 'pending' CHECK(status IN('pending','approved','rejected')),"
    " attempt INTEGER NOT NULL DEFAULT 1 CHECK(attempt>0),"
    " reviewer_id INTEGER,review_comment TEXT,owner_teacher_id INTEGER,"
    " approved_question_id INTEGER,legacy_question_id INTEGER UNIQUE,"
    " created_at INTEGER NOT NULL DEFAULT(strftime('%s','now')),"
    " updated_at INTEGER NOT NULL DEFAULT(strftime('%s','now')));"
    "CREATE INDEX IF NOT EXISTS sub_student ON submissions(student_id,id DESC);"
    "CREATE INDEX IF NOT EXISTS sub_student_state ON submissions(student_id,status,id DESC);"
    "CREATE INDEX IF NOT EXISTS sub_queue ON submissions(status,id DESC);"
    "CREATE INDEX IF NOT EXISTS sub_target ON submissions(target_teacher_id,status,id DESC);"
    "CREATE INDEX IF NOT EXISTS sub_published ON submissions(approved_question_id);"
    "CREATE INDEX IF NOT EXISTS sub_user_id ON users(value) WHERE value_name='id';"
    "CREATE TABLE IF NOT EXISTS submission_policies("
    " teacher_id INTEGER PRIMARY KEY,allow_submission INTEGER NOT NULL DEFAULT 1,"
    " require_review INTEGER NOT NULL DEFAULT 1);"
    /* M5 以 target_type、target_id、attempt 写入本轮结论，不接收客户端复核标记。 */
    "CREATE TABLE IF NOT EXISTS moderation_reviews("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,target_type TEXT NOT NULL,target_id INTEGER NOT NULL,"
    " attempt INTEGER NOT NULL DEFAULT 1,content TEXT,auto_result TEXT,"
    " status TEXT NOT NULL DEFAULT 'pending' CHECK(status IN('pending','approved','rejected')),"
    " reviewer_id INTEGER,comment TEXT,created_at INTEGER NOT NULL DEFAULT(strftime('%s','now')),"
    " reviewed_at INTEGER);"
    "CREATE UNIQUE INDEX IF NOT EXISTS sub_moderation ON moderation_reviews(target_id,attempt)"
    " WHERE target_type='submission';"
    /* 事务发件箱：消费者只会读到已提交的结果。撤回不复用 ID，不重复投递同一轮。 */
    "CREATE TABLE IF NOT EXISTS submission_events("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,submission_id INTEGER NOT NULL,"
    " attempt INTEGER NOT NULL,status TEXT NOT NULL,student_id INTEGER NOT NULL,"
    " reviewer_id INTEGER,approved_question_id INTEGER,"
    " created_at INTEGER NOT NULL DEFAULT(strftime('%s','now')),UNIQUE(submission_id,attempt));";

#define OLD(field) "max(CASE value_name WHEN '" field "' THEN value END)"
static const char migrate[] =
    /* 删除旧草稿前先保留题号上界。新旧库混合时计数器只前进。 */
    "CREATE TABLE IF NOT EXISTS counters(name TEXT PRIMARY KEY,value INTEGER NOT NULL);"
    "INSERT INTO counters(name,value) SELECT 'qdata',coalesce(max(CAST(key_name AS INTEGER)),0)"
    " FROM qdata WHERE 1 ON CONFLICT(name) DO UPDATE SET value=max(value,excluded.value);"
    "INSERT INTO submissions(student_id,content,type,answer,analysis,options,knowledge_points,"
    " status,reviewer_id,owner_teacher_id,approved_question_id,legacy_question_id,created_at,updated_at)"
    " SELECT " OLD("submitted_by") "," OLD("content") "," OLD("type") "," OLD("answer") ","
    " coalesce(" OLD("analysis") ",''),coalesce(" OLD("options") ",'[]'),"
    " coalesce(" OLD("knowledge_points") ",'[]'),"
    " CASE " OLD("status") " WHEN 'active' THEN 'approved' ELSE " OLD("status") " END,"
    " nullif(" OLD("reviewed_by") ",''),CASE WHEN " OLD("status") "='active' THEN " OLD("teacher_id") " END,"
    " CASE WHEN " OLD("status") "='active' THEN key_name END,key_name,"
    " coalesce(strftime('%s',min(created_at)),strftime('%s','now')),"
    " coalesce(strftime('%s',max(updated_at)),strftime('%s','now'))"
    " FROM qdata q WHERE key_name IN (SELECT key_name FROM qdata WHERE"
    " (value_name='status' AND value IN ('pending','rejected')) OR value_name='reviewed_by')"
    " AND NOT EXISTS(SELECT 1 FROM submissions s WHERE s.approved_question_id=CAST(q.key_name AS INTEGER))"
    " GROUP BY key_name HAVING CAST(" OLD("submitted_by") " AS INTEGER)>0"
    " AND (" OLD("status") " IN ('pending','rejected') OR (" OLD("status") "='active'"
    " AND CAST(" OLD("reviewed_by") " AS INTEGER)>0))"
    " ON CONFLICT(legacy_question_id) DO NOTHING;"
    /* 仅迁移成功且尚未入库的旧稿从 qdata 移出，历史通过题保留原 ID、原归属。 */
    "DELETE FROM qdata WHERE key_name IN (SELECT CAST(legacy_question_id AS TEXT) FROM submissions"
    " WHERE legacy_question_id IS NOT NULL AND status IN ('pending','rejected'))"
    " AND key_name IN (SELECT key_name FROM qdata WHERE value_name='status' AND value IN ('pending','rejected'));";

int submissions_init(sqlite3 *db) {
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) return -1;
    if (sqlite3_exec(db, schema, NULL, NULL, NULL) == SQLITE_OK &&
        sqlite3_exec(db, migrate, NULL, NULL, NULL) == SQLITE_OK &&
        sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) return 0;
    fprintf(stderr, "[submissions] init failed (%d)\n", sqlite3_extended_errcode(db));
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return -1;
}
