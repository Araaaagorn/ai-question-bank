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

/* 运行期统计（T2-D 可观测性）。
 * waits：因池内无空闲连接而进入等待的次数（并发水位指标）；
 * failures：等待超时后返回 NULL 的次数（业务层 503）；
 * busy_events：SQLite 层写锁冲突、busy handler 被调用的累计次数。 */
typedef struct {
    int                size;
    int                in_use;
    unsigned long      waits;
    unsigned long      failures;
    unsigned long long busy_events;
} DbPoolStats;

void db_pool_stats(DbPoolStats *out);
#endif
