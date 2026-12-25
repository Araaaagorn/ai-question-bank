#define _XOPEN_SOURCE 700

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <sqlite3.h>

#include "db.h"
#include "kv_store.h"
#include "password.h"
#include "release.h"
#include "teacher_api.h"

/* 安装只接受安装器管道。密码不进参数、环境、日志或配置文件。 */
static int read_line(char *dst, size_t cap) {
    size_t n = 0;
    for (;;) {
        int c = fgetc(stdin);
        if (c == '\n') {
            dst[n] = 0;
            return n > 0;
        }
        if (c == EOF || c == 0 || n + 1 >= cap) return 0;
        dst[n++] = (char)c;
    }
}

static int available(const char *path) {
    /* 残留日志可能包含尚未归并的业务数据，交给恢复流程处理。 */
    const char *suffix[] = {"", "-wal", "-shm", "-journal"};
    struct stat st;
    for (size_t i = 0; i < sizeof(suffix) / sizeof(*suffix); i++) {
        char *file = sqlite3_mprintf("%s%s", path, suffix[i]);
        if (!file) return 0;
        int missing = lstat(file, &st) < 0 && errno == ENOENT;
        sqlite3_free(file);
        if (!missing) return 0;
    }
    return 1;
}

static int bootstrap(sqlite3 *db, const char *username, const char *hash) {
    const char *schema =
        "CREATE INDEX users_id ON users(value) WHERE value_name='id';"
        "CREATE INDEX users_by_number ON users(CAST(value AS INTEGER)) WHERE value_name='id';"
        "CREATE TABLE aqb_install(version INTEGER PRIMARY KEY);"
        "INSERT INTO aqb_install VALUES(1);";
    if (sqlite3_exec(db, "PRAGMA journal_mode=DELETE; PRAGMA synchronous=FULL; BEGIN IMMEDIATE;",
                     NULL, NULL, NULL) != SQLITE_OK) return -1;
    if (kv_init(db) || teacher_api_init(db) || kv_ensure_namespace(db, "users") || kv_ensure_namespace(db, "qdata") ||
        sqlite3_exec(db, schema, NULL, NULL, NULL) != SQLITE_OK ||
        db_create_named_user(db, username, hash, "admin", username) != 0 ||
        sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return -1;
    }
    return 0;
}

/* 同目录内先建临时文件，事务提交并关闭 SQLite 后再以 link 原子发布。
 * 即使两个安装器同时启动，也只有一个能创建目标文件。 */
static int create_database(const char *path, const char *username, const char *hash) {
    char *tmp = sqlite3_mprintf("%s.init.XXXXXX", path);
    if (!tmp) return -1;
    int fd = mkstemp(tmp);
    if (fd < 0) {
        sqlite3_free(tmp);
        return -1;
    }
    sqlite3 *db = NULL;
    int ok = close(fd) == 0 &&
        sqlite3_open_v2(tmp, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, NULL) == SQLITE_OK &&
        bootstrap(db, username, hash) == 0;
    if (sqlite3_close(db) != SQLITE_OK) ok = 0;
    if (ok) ok = available(path) && link(tmp, path) == 0;
    unlink(tmp);
    if (ok) {
        char *slash = strrchr(tmp, '/');
        slash[1] = '\0';
        int dir = open(tmp, O_RDONLY | O_DIRECTORY);
        ok = dir >= 0 && fsync(dir) == 0;
        if (dir >= 0) close(dir);
    }
    sqlite3_free(tmp);
    return ok ? 0 : -1;
}

int release_init_admin(const char *path) {
    if (!path || path[0] != '/' || !available(path)) {
        fprintf(stderr, "请使用新的绝对数据库路径，已有数据库或日志不能覆盖。\n");
        return 1;
    }
    if (isatty(STDIN_FILENO)) {
        fprintf(stderr, "请通过安装器输入初始管理员账号和密码。\n");
        return 2;
    }
    char user[201], password[513] = {0}, hash[PASSWORD_HASH_CAP] = {0};
    int rc = 1;
    if (!read_line(user, sizeof(user)) || !read_line(password, sizeof(password)) ||
        fgetc(stdin) != EOF || ferror(stdin) || !release_credentials_valid(user, password)) {
        fprintf(stderr, "管理员账号须为 1 至 50 个字符。密码至少 12 位、至多 512 字节，"
                        "须含英文字母和数字且与账号不同。\n");
        rc = 2;
    } else if (password_encode(password, hash) || create_database(path, user, hash)) {
        fprintf(stderr, "初始化未完成，请检查数据目录权限及剩余空间。请勿覆盖已有文件。\n");
    } else {
        rc = 0;
    }
    OPENSSL_cleanse(password, sizeof(password));
    OPENSSL_cleanse(hash, sizeof(hash));
    return rc;
}

/* 只检查安装事务已建好的表，其他模块在首次启动时才建表。
 * 所有检查使用同一快照。校验失败时不得初始化或重建缺失的表。 */
static int initialized(const AppConfig *cfg, int read_only) {
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL;
    const char *sql =
        "SELECT 1 FROM aqb_install WHERE version=1 AND (SELECT COUNT(*) FROM aqb_install)=1"
        " AND (SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name IN ("
        " 'aqb_install','kv_tables','users','qdata','counters','teacher_ai_credentials',"
        " 'teacher_ai_usage','teacher_ai_charges','teacher_ai_audit','ai_quota_limits',"
        " 'ai_donations','ai_quota_debits'))=12"
        " AND (SELECT COUNT(*) FROM kv_tables WHERE namespace IN ('users','qdata'))=2"
        " AND EXISTS(SELECT 1 FROM users r JOIN users h ON r.key_name=h.key_name"
        " JOIN users s ON r.key_name=s.key_name JOIN users i ON r.key_name=i.key_name"
        " WHERE r.value_name='role' AND r.value='admin' AND r.key_name<>''"
        " AND h.value_name='password_hash' AND h.value GLOB '$argon2id$v=*$m=*,t=*,p=*$?*$?*'"
        " AND s.value_name='status' AND s.value='active'"
        " AND i.value_name='id' AND CAST(i.value AS INTEGER) BETWEEN 1 AND 2147483647"
        " AND i.value=CAST(CAST(i.value AS INTEGER) AS TEXT)"
        " AND (SELECT COUNT(*) FROM users u WHERE u.value_name='id' AND u.value=i.value)=1)";
    int flags = read_only ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE;
    int ok = sqlite3_open_v2(cfg->db_path, &db, flags | SQLITE_OPEN_NOFOLLOW, NULL) == SQLITE_OK &&
             sqlite3_db_readonly(db, "main") == read_only &&
             sqlite3_busy_timeout(db, 5000) == SQLITE_OK &&
             sqlite3_exec(db, "BEGIN", NULL, NULL, NULL) == SQLITE_OK &&
             sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK &&
             sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    if (ok && teacher_api_verify_all(cfg, db) < 0) {
        fprintf(stderr, "教师凭证校验失败，请检查原加密主密钥与数据库是否匹配。\n");
        ok = 0;
    }
    sqlite3_close(db);
    return ok;
}

int release_validate(const AppConfig *cfg, int read_only) {
    if (cfg->db_path[0] != '/' || cfg->web_root[0] != '/') {
        fprintf(stderr, "请显式指定 DATABASE_PATH 和 WEB_ROOT 的绝对路径。\n");
        return -1;
    }
    const char *key = cfg->ai_key_encryption_key;
    size_t token_len = strlen(cfg->ai_service_token);
    if (token_len < 32 || token_len > 128 || strlen(key) != 64 ||
        strspn(key, "0123456789abcdefABCDEF") != 64 || !strcmp(key, cfg->ai_service_token)) {
        fprintf(stderr, "请检查 AI_SERVICE_TOKEN 和 AI_KEY_ENCRYPTION_KEY 配置。\n");
        return -1;
    }
    if (cfg->ai_streams || strcmp(cfg->ai_routing_mode, "teacher")) {
        fprintf(stderr, "此发行版仅支持 teacher 与 HTTP 模式。\n");
        return -1;
    }
    struct stat st;
    char *web = realpath(cfg->web_root, NULL);
    char *data = realpath(cfg->db_path, NULL);
    int ok = web && data && stat(web, &st) == 0 && S_ISDIR(st.st_mode) &&
             strcmp(web, "/") &&
             (strncmp(web, data, strlen(web)) || data[strlen(web)] != '/') &&
             lstat(cfg->db_path, &st) == 0 && S_ISREG(st.st_mode) && initialized(cfg, read_only);
    free(web);
    free(data);
    if (!ok)
        fprintf(stderr, "请检查网页目录和独立的数据目录。正式数据库需先完成安装或从备份恢复。\n");
    return ok ? 0 : -1;
}
