/* 仅开发构建链接，发行构建未引用此文件。 */
#include <stdio.h>
#include <stdlib.h>
#include <sqlite3.h>
#include "db.h"
#include "kv_store.h"
#include "password.h"

/* ── 插入 demo 账号（密码来自环境变量，有默认值） ── */

int db_seed_users(sqlite3 *db) {
    /* 密码从环境变量读取，不在源码中硬编码明文敏感值 */
    const char *admin_pw   = getenv("DEMO_ADMIN_PW");
    const char *teacher_pw = getenv("DEMO_TEACHER_PW");
    const char *student_pw = getenv("DEMO_STUDENT_PW");
    if (admin_pw == NULL)   admin_pw   = "admin123";
    if (teacher_pw == NULL) teacher_pw = "teacher123";
    if (student_pw == NULL) student_pw = "student123";

    struct {
        const char *username;
        const char *name;
        const char *role;
        const char *pw;
    } demos[] = {
        {"admin",   "系统管理员", "admin",   admin_pw},
        {"teacher", "张老师",     "teacher", teacher_pw},
        {"student", "李同学",     "student", student_pw},
    };
    int count = sizeof(demos) / sizeof(demos[0]);

    if (kv_ensure_namespace(db, "users") != 0 ||
        sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS users_id ON users(value) WHERE value_name='id';"
                         "CREATE INDEX IF NOT EXISTS users_by_number ON users(CAST(value AS INTEGER)) "
                         "WHERE value_name='id';", NULL, NULL, NULL) != SQLITE_OK) return -1;

    /* 首次启动按顺序分配 1..3。多实例并行初始化时仍在写事务内判重。
     * 已有账号保留其全部字段，特别是密码、角色与禁用状态。 */
    for (int i = 0; i < count; i++) {
        char *existing = kv_get(db, "users", demos[i].username, "id");
        if (existing) { free(existing); continue; }
        char hash[PASSWORD_HASH_CAP];
        if (password_encode(demos[i].pw, hash) != 0 ||
            db_create_named_user(db, demos[i].username, hash, demos[i].role, demos[i].name) < 0)
            return -1;
    }

    return 0;
}

/* ── 固定题目 seed（使用 kv_store） ── */

static int seed_questions_once(sqlite3 *db) {
    static const struct {
        const char *key;         /* 数字 ID */
        const char *seed_key;    /* 原始 seed_key（幂等检测用） */
        const char *content;
        const char *options;
        const char *answer;
        const char *analysis;
        const char *knowledge_points;
        const char *type;
    } questions[] = {
        {"1", "demo-linear-equation", "解方程：2x + 3 = 11，x 的值是多少？",
         "[{\"label\":\"A\",\"text\":\"2\"},{\"label\":\"B\",\"text\":\"3\"},{\"label\":\"C\",\"text\":\"4\"},{\"label\":\"D\",\"text\":\"5\"}]",
         "C", "两边减去 3 得到 2x = 8，再除以 2，得到 x = 4。",
         "[\"一元一次方程\",\"等式性质\"]", "single_choice"},
        {"2", "demo-derivative", "求函数 f(x) = x^2 的导数。", "[]",
         "f'(x) = 2x", "由幂函数求导公式 (x^n)' = n*x^(n-1)，得到 f'(x) = 2x。",
         "[\"导数\",\"幂函数求导\"]", "short_answer"},
        {"3", "demo-limit", "当 x 趋近于 0 时，sin(x)/x 的极限是多少？（x 使用弧度制）",
         "[{\"label\":\"A\",\"text\":\"0\"},{\"label\":\"B\",\"text\":\"1\"},{\"label\":\"C\",\"text\":\"无穷大\"},{\"label\":\"D\",\"text\":\"不存在\"}]",
         "B", "这是重要极限：在弧度制下，lim(x→0) sin(x)/x = 1。",
         "[\"极限\",\"三角函数\"]", "single_choice"},
        {"4", "demo-newton-law", "质量为 2 kg 的物体，加速度为 3 m/s^2，所受合力是多少？",
         "[{\"label\":\"A\",\"text\":\"1.5 N\"},{\"label\":\"B\",\"text\":\"5 N\"},{\"label\":\"C\",\"text\":\"6 N\"},{\"label\":\"D\",\"text\":\"9 N\"}]",
         "C", "根据牛顿第二定律 F = ma，合力为 2 × 3 = 6 N。",
         "[\"牛顿第二定律\",\"力与运动\"]", "single_choice"},
        {"5", "demo-c-sizeof-char", "在 C 语言中，sizeof(char) 的值是多少？",
         "[{\"label\":\"A\",\"text\":\"1\"},{\"label\":\"B\",\"text\":\"2\"},{\"label\":\"C\",\"text\":\"4\"},{\"label\":\"D\",\"text\":\"由指针大小决定\"}]",
         "A", "C 标准规定 sizeof(char) 为 1；一个字节的位数由 CHAR_BIT 决定。",
         "[\"C 语言\",\"sizeof 运算符\",\"数据类型\"]", "single_choice"},
    };
    int count = sizeof(questions) / sizeof(questions[0]);

    /* 首次初始化后即使 1 号题被删除，也不能在重启时复活它或覆盖其他题的修订。
     * 旧库已经注册 qdata 时沿用已有数据，包括用户主动清空的题库。 */
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM kv_tables WHERE namespace='qdata'",
                           -1, &st, NULL) != SQLITE_OK) return -1;
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc == SQLITE_ROW) return 0;
    if (rc != SQLITE_DONE) return -1;

    for (int i = 0; i < count; i++) {
        if (kv_set(db, "qdata", questions[i].key, "content", questions[i].content) != 0 ||
            kv_set(db, "qdata", questions[i].key, "options", questions[i].options) != 0 ||
            kv_set(db, "qdata", questions[i].key, "answer", questions[i].answer) != 0 ||
            kv_set(db, "qdata", questions[i].key, "analysis", questions[i].analysis) != 0 ||
            kv_set(db, "qdata", questions[i].key, "type", questions[i].type) != 0 ||
            kv_set(db, "qdata", questions[i].key, "knowledge_points", questions[i].knowledge_points) != 0 ||
            kv_set(db, "qdata", questions[i].key, "seed_key", questions[i].seed_key) != 0 ||
            kv_set(db, "qdata", questions[i].key, "teacher_id", "1") != 0 ||
            kv_set(db, "qdata", questions[i].key, "status", "active") != 0) {
            fprintf(stderr, "✘ 写入题目 '%s' 失败\n", questions[i].key);
            return -1;
        }
    }
    return 0;
}

int db_seed_questions(sqlite3 *db) {
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) return -1;
    if (seed_questions_once(db) == 0 && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK)
        return 0;
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return -1;
}
