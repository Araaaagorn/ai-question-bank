/*
 * 对话节点 / 通知 / 个人中心存储层单元测试（C2–C5）
 * 直接使用 :memory: SQLite，不启动服务进程。
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sqlite3.h>

#include "cJSON.h"
#include "config.h"
#include "quota.h"
#include "conversations.h"

static int total_pass = 0;
static int total_fail = 0;

#define TEST(name) do { printf("  [TEST] %s ... ", name); fflush(stdout); } while (0)
#define PASS() do { printf("✓\n"); total_pass++; } while (0)
#define FAIL(...) do { printf("✘  "); printf(__VA_ARGS__); printf("\n"); total_fail++; } while (0)
#define ASSERT_TRUE(cond, msg) do { if (!(cond)) { FAIL("%s", msg); return; } } while (0)

static int exec_sql(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

static int count(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    int value = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    if (sqlite3_step(st) == SQLITE_ROW) value = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return value;
}

static cJSON *item(cJSON *object, const char *name) {
    return cJSON_GetObjectItemCaseSensitive(object, name);
}

static const char *text_of(cJSON *object, const char *name) {
    cJSON *value = item(object, name);
    return cJSON_IsString(value) ? value->valuestring : NULL;
}

static void setup(sqlite3 **out) {
    sqlite3 *db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        fprintf(stderr, "open failed\n");
        exit(2);
    }
    sqlite3_busy_timeout(db, 2000);
    const char *schema =
        "CREATE TABLE users(key_name TEXT,value_name TEXT,value TEXT);"
        "INSERT INTO users VALUES('u1','id','1'),('u1','name','学生甲'),"
        " ('u2','id','3'),('u2','name','学生乙'),('t2','id','2'),('t2','name','张老师'),"
        " ('t2','role','teacher');"
        "CREATE TABLE teacher_ai_credentials(teacher_id INTEGER PRIMARY KEY,owner_key TEXT NOT NULL,"
        " model TEXT NOT NULL,enabled INTEGER NOT NULL);"
        "INSERT INTO teacher_ai_credentials VALUES(2,'t2','deepseek-chat',1);"
        "CREATE TABLE teacher_ai_usage(student_id INTEGER,teacher_id INTEGER,day INTEGER,used INTEGER,"
        " PRIMARY KEY(student_id,teacher_id,day));"
        "CREATE TABLE submissions(id INTEGER PRIMARY KEY,student_id INTEGER,status TEXT,content TEXT,"
        " approved_question_id INTEGER,target_question_id INTEGER,updated_at INTEGER);";
    if (exec_sql(db, schema) != 0 ||
        exec_sql(db, "CREATE TABLE teacher_ai_charges(id INTEGER PRIMARY KEY,student_id INTEGER,teacher_id INTEGER,day INTEGER,released INTEGER)") != 0 ||
        quota_init(db) != 0) {
        fprintf(stderr, "schema failed\n");
        exit(2);
    }
    *out = db;
}

static void test_init(sqlite3 *db) {
    TEST("conversations_init 幂等建表");
    ASSERT_TRUE(conversations_init(db) == 0, "首次初始化应成功");
    ASSERT_TRUE(conversations_init(db) == 0, "重复初始化应幂等");
    PASS();
}

static void test_mode_upgrade(sqlite3 *db) {
    TEST("迁移旧节点表时保留历史并兼容缺失的教学模式");
    /* 这个测试在最后执行，仅移除测试内存库中本次新增的列来模拟升级。 */
    ASSERT_TRUE(exec_sql(db, "ALTER TABLE conversation_nodes DROP COLUMN teaching_mode") == 0,
                "模拟旧表结构");
    ASSERT_TRUE(conversations_init(db) == 0 && conversations_init(db) == 0, "升级应幂等");
    int status = 0;
    cJSON *tree = conversation_tree(db, 1, "c-1", &status);
    ASSERT_TRUE(tree && status == 200 && cJSON_GetArraySize(item(tree, "nodes")) == 3,
                "旧消息不丢失");
    ASSERT_TRUE(text_of(tree, "mode") && !strcmp(text_of(tree, "mode"), "solve"), "旧模式回退");
    cJSON_Delete(tree);
    PASS();
}

static void test_nodes(sqlite3 *db) {
    TEST("首问落根节点 + 成功才写助手节点 + 按 job/role 去重");
    ConversationTurn turn = {.conversation_id = "c-1", .job_id = "j-1", .user_id = 1,
                             .question_id = 7, .parent_node_id = 0, .message = "第一问", .mode = "hint"};
    ASSERT_TRUE(conversation_begin(db, &turn) == 0, "首次写入 user 节点");
    ASSERT_TRUE(conversation_begin(db, &turn) == 0, "重复回执不应报错");
    ASSERT_TRUE(count(db, "SELECT count(*) FROM conversation_nodes") == 1, "重复回执只能有一个 user 节点");
    ASSERT_TRUE(count(db, "SELECT count(*) FROM conversation_nodes WHERE parent_id IS NULL") == 1,
                "首问必须是根节点");

    ASSERT_TRUE(conversation_settle(db, "j-1", "succeeded", "第一答") == 0, "终态回写");
    ASSERT_TRUE(conversation_settle(db, "j-1", "succeeded", "第一答") == 0, "重复回执幂等");
    ASSERT_TRUE(count(db, "SELECT count(*) FROM conversation_nodes WHERE role='assistant'") == 1,
                "重复成功回执只能补写一个助手节点");

    ConversationTurn failed = {.conversation_id = "c-1", .job_id = "j-2", .user_id = 1,
                               .question_id = 7, .parent_node_id = 0, .message = "第二问"};
    ASSERT_TRUE(conversation_begin(db, &failed) == 0, "第二个 user 节点");
    ASSERT_TRUE(count(db, "SELECT parent_id FROM conversation_nodes WHERE job_id='j-2'") ==
                count(db, "SELECT id FROM conversation_nodes WHERE role='assistant'"),
                "无显式父节点时应接到最后一条助手回复");
    ASSERT_TRUE(conversation_settle(db, "j-2", "cancelled", NULL) == 0, "取消回写");
    ASSERT_TRUE(count(db, "SELECT count(*) FROM conversation_nodes WHERE job_id='j-2'") == 1,
                "取消不产生助手节点");
    PASS();
}

static void test_tree(sqlite3 *db) {
    TEST("节点树：nodes+edges、跨用户 404、推荐仅限助手");
    int status = 0;
    cJSON *tree = conversation_tree(db, 1, "c-1", &status);
    ASSERT_TRUE(tree != NULL && status == 200, "本人应能读到节点树");
    ASSERT_TRUE(cJSON_IsString(item(tree, "mode")) && !strcmp(item(tree, "mode")->valuestring, "hint"),
                "历史节点树应返回首问时的教学模式");
    cJSON *nodes = item(tree, "nodes");
    cJSON *edges = item(tree, "edges");
    ASSERT_TRUE(cJSON_GetArraySize(nodes) == 3, "应有 3 个节点");
    ASSERT_TRUE(cJSON_GetArraySize(edges) == 2, "一问一答 + 续问各产生一条父子边");
    cJSON *awaiting = NULL;
    cJSON *node = NULL;
    cJSON_ArrayForEach(node, nodes) {
        if (cJSON_IsTrue(item(node, "awaiting_reply"))) awaiting = node;
    }
    ASSERT_TRUE(awaiting != NULL, "取消/未完成的任务应标记 awaiting_reply");
    cJSON_Delete(tree);

    tree = conversation_tree(db, 2, "c-1", &status);
    ASSERT_TRUE(tree == NULL && status == 404, "他人会话一律 404");
    tree = conversation_tree(db, 1, "c-missing", &status);
    ASSERT_TRUE(tree == NULL && status == 404, "不存在会话返回 404");

    long long assistant = 0, user = 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT id,role FROM conversation_nodes ORDER BY id", -1, &st, NULL);
    while (sqlite3_step(st) == SQLITE_ROW) {
        long long id = sqlite3_column_int64(st, 0);
        const char *role = (const char *)sqlite3_column_text(st, 1);
        if (!strcmp(role, "assistant")) assistant = id;
        if (!strcmp(role, "user") && !user) user = id;
    }
    sqlite3_finalize(st);
    ASSERT_TRUE(conversation_recommend(db, 1, assistant, 1, &status) == 0 && status == 200,
                "本人可标记助手回复为推荐");
    ASSERT_TRUE(conversation_recommend(db, 1, user, 1, &status) != 0 && status == 400,
                "user 节点不可标记推荐");
    ASSERT_TRUE(conversation_recommend(db, 2, assistant, 1, &status) != 0 && status == 404,
                "他人节点 404");
    PASS();
}

static void test_history(sqlite3 *db) {
    TEST("分叉历史只继承根到父节点的成功路径");
    int status = 0;
    long long assistant = 0;
    sqlite3_stmt *st = NULL;
    sqlite3_prepare_v2(db, "SELECT id FROM conversation_nodes WHERE role='assistant'", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) assistant = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    cJSON *history = conversation_history(db, 1, "c-1", 7, assistant, &status);
    ASSERT_TRUE(history != NULL && status == 200, "本人同题同会话应返回历史");
    ASSERT_TRUE(cJSON_GetArraySize(history) == 2, "根到父节点应含一问一答");
    ASSERT_TRUE(!strcmp(text_of(cJSON_GetArrayItem(history, 0), "role"), "user"), "首条是学生提问");
    ASSERT_TRUE(!strcmp(text_of(cJSON_GetArrayItem(history, 0), "content"), "第一问"), "历史内容正确");
    cJSON_Delete(history);

    history = conversation_history(db, 1, "c-1", 8, assistant, &status);
    ASSERT_TRUE(history == NULL && status == 404, "跨题返回 404");
    history = conversation_history(db, 2, "c-1", 7, assistant, &status);
    ASSERT_TRUE(history == NULL && status == 404, "跨用户返回 404");
    history = conversation_history(db, 1, "c-other", 7, assistant, &status);
    ASSERT_TRUE(history == NULL && status == 404, "跨会话返回 404");
    PASS();
}

static void test_notifications(sqlite3 *db) {
    TEST("通知按 (user,dedupe) 去重、已读幂等");
    ASSERT_TRUE(notifications_create(db, 1, "submission_review", "s:1", "审核结果", "通过", "/#submissions") == 0,
                "首次投递");
    ASSERT_TRUE(notifications_create(db, 1, "submission_review", "s:1", "审核结果", "通过", "/#submissions") == 0,
                "重复投递不报错");
    ASSERT_TRUE(count(db, "SELECT count(*) FROM notifications WHERE user_id=1") == 1, "重复事件只保留一条");

    int status = 0;
    cJSON *list = notifications_list(db, 1, 0, 20, &status);
    ASSERT_TRUE(list != NULL && status == 200, "列表可读");
    ASSERT_TRUE(cJSON_GetArraySize(item(list, "items")) == 1, "只返回本人一条");
    ASSERT_TRUE((int)item(list, "unread")->valuedouble == 1, "未读数 1");
    long long id = (long long)item(cJSON_GetArrayItem(item(list, "items"), 0), "id")->valuedouble;
    cJSON_Delete(list);

    cJSON *payload = cJSON_CreateObject();
    cJSON *ids = cJSON_AddArrayToObject(payload, "ids");
    cJSON_AddItemToArray(ids, cJSON_CreateNumber((double)id));
    int updated = 0;
    ASSERT_TRUE(notifications_mark(db, 1, payload, &updated, &status) == 0 && updated == 1, "首次标记生效");
    ASSERT_TRUE(notifications_mark(db, 1, payload, &updated, &status) == 0 && updated == 0, "重复标记不再计数");
    cJSON_Delete(payload);

    cJSON *other = cJSON_CreateObject();
    cJSON_AddBoolToObject(other, "all", 1);
    ASSERT_TRUE(notifications_mark(db, 2, other, &updated, &status) == 0 && updated == 0, "只影响本人");
    cJSON_Delete(other);
    ASSERT_TRUE(count(db, "SELECT unread FROM (SELECT count(*) AS unread FROM notifications WHERE user_id=1 AND is_read=0)") == 0,
                "已读后未读数归零");
    PASS();
}

static void test_me(sqlite3 *db) {
    TEST("个人中心只聚合本人数据，额度口径与重置时间正确");
    ASSERT_TRUE(exec_sql(db, "INSERT INTO submissions VALUES(1,1,'pending','我的投稿',0,7,1700000000),"
                             "(2,2,'approved','别人的投稿',9,8,1700000000)") == 0, "插入投稿");

    int status = 0;
    {
        /* 额度按上海自然日统计：测试数据必须落在当天，才能与 me_quota 对齐。 */
        char usage_sql[160];
        long long day = ((long long)time(NULL) + 28800) / 86400;
        snprintf(usage_sql, sizeof(usage_sql),
                 "INSERT INTO teacher_ai_usage VALUES(1,2,%lld,3)", day);
        ASSERT_TRUE(exec_sql(db, usage_sql) == 0, "插入今日用量");
    }
    cJSON *activity = me_activity(db, 1, 20, &status);
    ASSERT_TRUE(activity != NULL && status == 200, "学习记录可读");
    cJSON *questions = item(activity, "questions");
    ASSERT_TRUE(cJSON_GetArraySize(questions) == 2, "本人的两次提问");
    cJSON *submissions = item(activity, "submissions");
    ASSERT_TRUE(cJSON_GetArraySize(submissions) == 1, "只返回本人投稿");
    ASSERT_TRUE(!strcmp(text_of(cJSON_GetArrayItem(submissions, 0), "content"), "我的投稿"), "投稿内容正确");
    ASSERT_TRUE(item(activity, "ai_calls_today") != NULL, "返回今日调用数");
    cJSON_Delete(activity);

    AppConfig config = {0};
    config.ai_student_daily_limit = 20;
    cJSON *quota = me_quota(db, 1, &config, &status);
    ASSERT_TRUE(quota != NULL && status == 200, "额度可读");
    cJSON *teachers = item(quota, "teachers");
    ASSERT_TRUE(cJSON_GetArraySize(teachers) == 1, "只列出已启用的教师配置");
    cJSON *teacher = cJSON_GetArrayItem(teachers, 0);
    ASSERT_TRUE((int)item(teacher, "limit")->valuedouble == 20, "limit 取全局配置");
    ASSERT_TRUE((int)item(teacher, "remaining")->valuedouble == 17, "remaining 按已用量计算");
    ASSERT_TRUE(text_of(quota, "reset_at") != NULL && strlen(text_of(quota, "reset_at")) == 20,
                "reset_at 为 UTC ISO 串");
    ASSERT_TRUE(!strcmp(text_of(quota, "timezone"), "Asia/Shanghai"), "时区口径");
    cJSON_Delete(quota);
    PASS();
}

static void test_quota_identity(sqlite3 *db) {
    TEST("只列出身份与凭证均有效的教师，恢复后不重置已用次数");
    const struct { const char *sql; int visible; } cases[] = {
        {"INSERT INTO users VALUES('t2','status','disabled')", 0},
        {"UPDATE users SET value='active' WHERE key_name='t2' AND value_name='status'", 1},
        {"UPDATE users SET value='student' WHERE key_name='t2' AND value_name='role'", 0},
        {"UPDATE users SET value='teacher' WHERE key_name='t2' AND value_name='role'", 1},
        {"UPDATE teacher_ai_credentials SET enabled=0", 0},
        {"UPDATE teacher_ai_credentials SET enabled=1,owner_key='u2'", 0},
        {"UPDATE teacher_ai_credentials SET owner_key='t2'", 1},
        {"INSERT INTO users VALUES('duplicate','id','2')", 0},
        {"DELETE FROM users WHERE key_name='duplicate'", 1}
    };
    AppConfig cfg = {0};
    cfg.ai_student_daily_limit = 20;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        ASSERT_TRUE(exec_sql(db, cases[i].sql) == 0, "切换身份或凭证");
        int status = 0;
        cJSON *quota = me_quota(db, 1, &cfg, &status);
        cJSON *teachers = item(quota, "teachers");
        cJSON *t = cJSON_GetArrayItem(teachers, 0);
        int ok = status == 200 && cJSON_IsArray(teachers) &&
                 cJSON_GetArraySize(teachers) == cases[i].visible &&
                 (!cases[i].visible || (text_of(t, "name") && !strcmp(text_of(t, "name"), "张老师") &&
                    cJSON_GetNumberValue(item(t, "remaining")) == 17));
        cJSON_Delete(quota);
        ASSERT_TRUE(ok, "个人中心教师可见范围及恢复后的余额");
    }
    PASS();
}

int main(void) {
    sqlite3 *db = NULL;
    setup(&db);
    test_init(db);
    test_nodes(db);
    test_tree(db);
    test_history(db);
    test_notifications(db);
    test_me(db);
    test_quota_identity(db);
    test_mode_upgrade(db);
    sqlite3_close(db);
    printf("通过: %d  失败: %d\n", total_pass, total_fail);
    return total_fail == 0 ? 0 : 1;
}
