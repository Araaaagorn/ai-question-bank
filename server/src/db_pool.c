#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sqlite3.h>

#include "db_pool.h"

/* 连接池（T1-A，T0-3 契约 §2.1 D1 / §3.1）：
 *  - db_acquire 返回的连接在 db_release 前归当前线程独占，事务
 *    （BEGIN IMMEDIATE…COMMIT）天然绑定线程，不会被其他线程串扰；
 *  - 同一线程在一个请求内多次 acquire 返回同一连接（借用计数，§3.1）；
 *  - 池耗尽时阻塞等待，超过 busy_timeout 量级后返回 NULL（业务层按 503 处理）；
 *  - 每个连接启用 WAL 与 busy_timeout：读不阻塞写，写写冲突由 SQLite
 *    排队等待而非报错（无 SQLITE_BUSY 崩溃，契约 §6 验收点）。
 * 「单连接 + 全局互斥锁」仅作为本模块内部的串行化兜底（调度锁），
 * 不暴露给业务层——业务层只见 acquire/release。 */

typedef struct {
    sqlite3   *conn;
    pthread_t  owner;   /* 当前借用线程 */
    int        depth;   /* 同线程重入借用计数（一个请求内多次 acquire） */
    int        in_use;
    long       timeout_ms;   /* busy handler 的等待上限 */
    long long  deadline_ms;  /* busy handler 本轮等待的绝对截止时刻（单调时钟） */
} PoolSlot;

static PoolSlot *g_slots = NULL;
static int g_slot_count = 0;
static long g_busy_timeout_ms = 5000;
static int g_initialized = 0;

/* T2-D 统计计数 */
static unsigned long g_waits = 0;
static unsigned long g_failures = 0;
static unsigned long long g_busy_events = 0;

static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pool_cond = PTHREAD_COND_INITIALIZER;

static void slot_close(PoolSlot *slot) {
    if (slot->conn != NULL) {
        sqlite3_close(slot->conn);
        slot->conn = NULL;
    }
}

/* 绝对超时时刻：now + busy_timeout_ms（pthread_cond_timedwait 用） */
static void deadline_after(long ms, struct timespec *out) {
    clock_gettime(CLOCK_REALTIME, out);
    out->tv_sec += ms / 1000;
    out->tv_nsec += (ms % 1000) * 1000000L;
    if (out->tv_nsec >= 1000000000L) {
        out->tv_sec += 1;
        out->tv_nsec -= 1000000000L;
    }
}

/* 单调时钟毫秒，用于 busy handler 的截止时刻判断。 */
static long long monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* SQLite 写锁冲突时的等待回调：语义等价于 sqlite3_busy_timeout（超时即返回
 * SQLITE_BUSY），额外累计 busy 次数供 /health 观测（T2-D）。
 * attempts==0 表示进入了新一轮锁冲突，此时重新起算截止时刻。 */
static int busy_handler(void *context, int attempts) {
    PoolSlot *slot = (PoolSlot *)context;
    long long now = monotonic_ms();
    if (attempts == 0) slot->deadline_ms = now + slot->timeout_ms;
    __atomic_add_fetch(&g_busy_events, 1, __ATOMIC_RELAXED);
    if (now >= slot->deadline_ms) return 0;
    struct timespec nap = { 0, 1000000L }; /* 1ms 退避 */
    nanosleep(&nap, NULL);
    return 1;
}

int db_pool_init(const char *path, int pool_size, long busy_timeout_ms) {
    if (path == NULL || path[0] == '\0' || pool_size < 1 || busy_timeout_ms < 1)
        return -1;

    pthread_mutex_lock(&g_pool_lock);
    if (g_initialized) {
        pthread_mutex_unlock(&g_pool_lock);
        return 0; /* 幂等：重复初始化直接成功 */
    }

    PoolSlot *slots = calloc((size_t)pool_size, sizeof(PoolSlot));
    if (slots == NULL) {
        pthread_mutex_unlock(&g_pool_lock);
        return -1;
    }

    for (int i = 0; i < pool_size; i++) {
        sqlite3 *conn = NULL;
        /* FULLMUTEX = serialized 线程模式：单语句级线程安全（契约 §4 约定 3） */
        if (sqlite3_open_v2(path, &conn,
                            SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX |
#ifdef AQB_RELEASE
                            SQLITE_OPEN_NOFOLLOW,
#else
                            SQLITE_OPEN_CREATE,
#endif
                            NULL) != SQLITE_OK) {
            fprintf(stderr, "✘ 连接池第 %d 个连接打开失败: %s\n", i + 1,
                    conn != NULL ? sqlite3_errmsg(conn) : "unknown");
            if (conn != NULL) sqlite3_close(conn);
            for (int j = 0; j < i; j++) slot_close(&slots[j]);
            free(slots);
            pthread_mutex_unlock(&g_pool_lock);
            return -1;
        }
        char *err = NULL;
        if (sqlite3_exec(conn, "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;", NULL, NULL, &err) !=
                SQLITE_OK ||
            sqlite3_busy_timeout(conn, (int)busy_timeout_ms) != SQLITE_OK) {
            fprintf(stderr, "✘ 连接池第 %d 个连接 PRAGMA 设置失败: %s\n", i + 1,
                    err != NULL ? err : sqlite3_errmsg(conn));
            if (err != NULL) sqlite3_free(err);
            sqlite3_close(conn);
            for (int j = 0; j < i; j++) slot_close(&slots[j]);
            free(slots);
            pthread_mutex_unlock(&g_pool_lock);
            return -1;
        }
        slots[i].conn = conn;
        slots[i].depth = 0;
        slots[i].in_use = 0;
        slots[i].timeout_ms = busy_timeout_ms;
        slots[i].deadline_ms = 0;
        /* 用带计数的 busy handler 覆盖 sqlite3_busy_timeout（等待上限一致）。 */
        if (sqlite3_busy_handler(conn, busy_handler, &slots[i]) != SQLITE_OK) {
            fprintf(stderr, "✘ 连接池第 %d 个连接 busy handler 设置失败: %s\n",
                    i + 1, sqlite3_errmsg(conn));
            sqlite3_close(conn);
            for (int j = 0; j < i; j++) slot_close(&slots[j]);
            free(slots);
            pthread_mutex_unlock(&g_pool_lock);
            return -1;
        }
    }

    g_slots = slots;
    g_slot_count = pool_size;
    g_busy_timeout_ms = busy_timeout_ms;
    g_initialized = 1;
    pthread_mutex_unlock(&g_pool_lock);
    return 0;
}

sqlite3 *db_acquire(void) {
    pthread_t self = pthread_self();
    struct timespec deadline;

    pthread_mutex_lock(&g_pool_lock);
    if (!g_initialized || g_slots == NULL) {
        pthread_mutex_unlock(&g_pool_lock);
        return NULL;
    }

    /* 同线程重入：一个请求内多次 acquire 返回同一连接（契约 §3.1） */
    for (int i = 0; i < g_slot_count; i++) {
        if (g_slots[i].in_use && g_slots[i].depth > 0 &&
            pthread_equal(g_slots[i].owner, self)) {
            g_slots[i].depth++;
            sqlite3 *conn = g_slots[i].conn;
            pthread_mutex_unlock(&g_pool_lock);
            return conn;
        }
    }

    deadline_after(g_busy_timeout_ms, &deadline);
    __atomic_add_fetch(&g_waits, 1, __ATOMIC_RELAXED);
    for (;;) {
        for (int i = 0; i < g_slot_count; i++) {
            if (!g_slots[i].in_use) {
                g_slots[i].in_use = 1;
                g_slots[i].owner = self;
                g_slots[i].depth = 1;
                sqlite3 *conn = g_slots[i].conn;
                pthread_mutex_unlock(&g_pool_lock);
                return conn;
            }
        }
        int rc = pthread_cond_timedwait(&g_pool_cond, &g_pool_lock, &deadline);
        if (rc == ETIMEDOUT) break;
    }
    __atomic_add_fetch(&g_failures, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_pool_lock);
    return NULL; /* 池耗尽超时：业务层按 503 处理 */
}

void db_release(sqlite3 *db) {
    if (db == NULL) return;
    pthread_mutex_lock(&g_pool_lock);
    for (int i = 0; i < g_slot_count; i++) {
        if (g_slots[i].conn == db && g_slots[i].in_use) {
            if (g_slots[i].depth > 1) {
                g_slots[i].depth--; /* 同线程仍持有，仅减计数 */
            } else {
                g_slots[i].depth = 0;
                g_slots[i].in_use = 0;
                pthread_cond_signal(&g_pool_cond);
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_pool_lock);
}

void db_pool_close(void) {
    pthread_mutex_lock(&g_pool_lock);
    if (g_slots != NULL) {
        for (int i = 0; i < g_slot_count; i++) slot_close(&g_slots[i]);
        free(g_slots);
        g_slots = NULL;
        g_slot_count = 0;
        g_initialized = 0;
    }
    pthread_mutex_unlock(&g_pool_lock);
}

void db_pool_stats(DbPoolStats *out) {
    if (out == NULL) return;
    pthread_mutex_lock(&g_pool_lock);
    out->size = g_slot_count;
    int in_use = 0;
    for (int i = 0; i < g_slot_count; i++)
        if (g_slots[i].in_use) in_use++;
    out->in_use = in_use;
    pthread_mutex_unlock(&g_pool_lock);
    out->waits = __atomic_load_n(&g_waits, __ATOMIC_RELAXED);
    out->failures = __atomic_load_n(&g_failures, __ATOMIC_RELAXED);
    out->busy_events = __atomic_load_n(&g_busy_events, __ATOMIC_RELAXED);
}
