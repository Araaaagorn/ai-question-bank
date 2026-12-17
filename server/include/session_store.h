#ifndef AIQB_SESSION_STORE_H
#define AIQB_SESSION_STORE_H

#include <stddef.h>
#include <sqlite3.h>

/* Session 存储后端（T2-A）：会话从进程内存迁到 SQLite 的 sessions 表，
 * 使同一台机器上的多个 C 实例共享登录态。
 *
 * 设计约束（见 docs/并行化改造-T2-0状态外置决策.md §D6）：
 *  - 全部函数由调用方传入 sqlite3*（每请求独占连接，T0-3 契约 §4 约定 1），
 *    存储层自身不 acquire/release，也不持有全局连接；
 *  - 只做数据存取，不生成 token、不判断业务语义（token 生成留在 auth.c）；
 *  - 返回码区分「冲突」与「错误」，供 auth.c 决定是否换 token 重试。
 */

/* 建表 + 索引；启动期调用一次（幂等）。返回 0 成功 / -1 失败。 */
int session_store_init(sqlite3 *db);

/* 插入一条会话记录。
 * 返回 1 成功 / 0 token 主键冲突（调用方换 token 重试）/ -1 其他错误。 */
int session_store_insert(sqlite3 *db, const char *token, int user_id,
                         const char *role, const char *name,
                         long long created_at, long long expires_at);

/* 读取账号仍有效且角色未变的会话并把身份拷进调用方缓冲区。过期时惰性失效。
 * 返回 1 命中 / 0 未命中或已过期 / -1 错误。 */
int session_store_read(sqlite3 *db, const char *token, long long now,
                       int *user_id, char *role, size_t role_cap,
                       char *name, size_t name_cap);

/* 惰性失效：把该 token 下已过期但仍 active 的记录置为 active=0。
 * 返回受影响行数，错误返回 -1。 */
int session_store_deactivate_expired(sqlite3 *db, const char *token, long long now);

/* 删除指定 token（登出）。返回受影响行数，错误返回 -1。 */
int session_store_delete(sqlite3 *db, const char *token);

/* 同一写事务内批量撤权或同步显示名。返回受影响行数，错误返回 -1。 */
int session_store_revoke_user(sqlite3 *db, int user_id);
int session_store_rename_user(sqlite3 *db, int user_id, const char *name);

/* 清理已过期或已失效的记录，返回删除行数，错误返回 -1。 */
int session_store_purge(sqlite3 *db, long long now);

/* 统计当前有效会话数（active=1 且未过期），错误返回 -1。 */
int session_store_count_active(sqlite3 *db, long long now);

#endif /* AIQB_SESSION_STORE_H */