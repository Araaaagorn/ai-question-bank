#ifndef AIQB_CONFIG_H
#define AIQB_CONFIG_H

#include <sqlite3.h>

#define AI_CONNECT_TIMEOUT_MS_DEFAULT 500L
#define AI_REQUEST_TIMEOUT_MS_DEFAULT 2000L
#define AI_SERVICE_TIMEOUT_MS_MAX 60000L

/* T2-B：AI 服务（Node）多实例地址上限。C 侧按 user_id 取模粘性路由，
 * 同一用户的提交/轮询/取消都落在同一实例，进程内 jobs 状态因此始终可见。 */
#define AIQB_MAX_AI_INSTANCES 8

/* 应用配置：从环境变量加载（未设置时使用默认值）。
 * systemd 部署时由 EnvironmentFile 加载 server/.env 注入。
 *
 * 并发配置（T0-3 契约 §2.5 D5）：默认值由 concurrency.h 的
 * AIQB_CONCURRENCY 派生，可用环境变量覆盖；非法值回退默认并只记日志。
 *
 * T1-A：不再持有全局共享连接——业务函数一律通过参数接收每请求
 * 独占连接（db_acquire/db_release 借还，见 db_pool.h）。 */
typedef struct {
    int ai_streams; /* AI_TRANSPORT=http|streams; durable queue when streams */
    int ai_job_limit;
    int ai_lease_seconds;
    const char *ai_master_key_id;
    int ai_proxy_concurrency; /* AI_PROXY_CONCURRENCY: 1..256, default 32 */
    int ai_proxy_queue_limit; /* AI_PROXY_QUEUE_LIMIT: 0..4096, default 64 */
    int ai_proxy_workers; /* AI_PROXY_WORKERS: 1..32, default 2, finalization */
    int port;                /* HTTP 监听端口（PORT） */
    const char *db_path;     /* SQLite 数据库路径（DATABASE_PATH）；
                              * 保留供启动期与 handle_chat 的 access() 检查使用 */
    const char *web_root;    /* 静态前端根目录，相对 server/ 工作目录（WEB_ROOT） */
    const char *ai_service_url;   /* AI_SERVICE_URL：内部 Pi 服务地址 */
    const char *ai_service_token; /* AI_SERVICE_TOKEN：内部服务凭证 */
    const char *ai_routing_mode; /* teacher默认；platform仅兼容旧演示 */
    const char *ai_key_encryption_key; /* 64位hex，不写DB或日志 */
    int ai_student_daily_limit; /* 学生/教师/上海自然日 */
    long ai_connect_timeout_ms;  /* AI_CONNECT_TIMEOUT_MS：1–60000，默认500 */
    long ai_request_timeout_ms;  /* AI_REQUEST_TIMEOUT_MS：1–60000，默认2000；包含连接 */

    /* 并发配置（D5，T1-A/T1-F 共同遵守） */
    const char *mhd_mode;               /* MHD_MODE：thread_pool | thread_per_connection（T1-F 消费） */
    int          mhd_threads;           /* MHD_THREADS：1..256，默认 AIQB_MHD_THREADS */
    unsigned int mhd_connection_limit;  /* MHD_CONNECTION_LIMIT：1..65535，默认 AIQB_MHD_CONNECTION_LIMIT */
    int          db_pool_size;          /* DB_POOL_SIZE：1..256，须 ≥ MHD_THREADS */
    long         sqlite_busy_timeout_ms; /* SQLITE_BUSY_TIMEOUT_MS：1..60000，默认5000 */

    /* 多实例部署（T2） */
    const char  *instance_id;           /* INSTANCE_ID：实例标识，默认 "port-<PORT>"，用于 /health */
    long         session_ttl_seconds;   /* SESSION_TTL_HOURS：1..720 小时，默认 24 → 86400 秒 */
    const char  *ai_service_instances[AIQB_MAX_AI_INSTANCES]; /* AI_SERVICE_URLS 解析结果 */
    int          ai_service_instance_count;                   /* 至少 1（退回 AI_SERVICE_URL） */
} AppConfig;

AppConfig config_load(void);

#endif /* AIQB_CONFIG_H */
