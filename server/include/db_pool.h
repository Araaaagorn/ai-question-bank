#ifndef AIQB_DB_POOL_H
#define AIQB_DB_POOL_H
#include <sqlite3.h>

/* 初始化连接池：打开 path 的 pool_size 个连接，启用 WAL 与 busy_timeout。
 * 必须在派生任何请求线程之前调用（main.c 启动期）。
 * 返回 0 成功 / -1 失败。 */
int db_pool_init(const char *path, int pool_size, long busy_timeout_ms);

/* 获取当前调用线程独占的连接；失败返回 NULL。
 * 连接生命周期由路由边界统一管理（见 T0-3 契约 §4 约定 1）。 */
sqlite3 *db_acquire(void);

/* 归还连接；归还后调用方不得再使用该句柄。 */
void db_release(sqlite3 *db);

/* 关闭连接池（进程退出时，main.c 收尾）。 */
void db_pool_close(void);
#endif
