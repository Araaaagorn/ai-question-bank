#ifndef AIQB_AI_CLIENT_H
#define AIQB_AI_CLIENT_H

#include "config.h"

/* 运行期统计（T2-D 可观测性）：句柄池容量、在途请求、累计请求与池耗尽次数。 */
typedef struct {
    unsigned int  capacity;       /* 同步句柄池 + 异步传输的容量 */
    unsigned int  in_flight;      /* 当前同步及异步传输数 */
    unsigned long served;         /* 累计转发到 AI 服务的请求数 */
    unsigned long lease_misses;   /* 池或异步队列容量不足次数 */
} AiClientStats;

/* Initialize after curl_global_init and before starting request workers.
 * Each request exclusively leases a handle. Close after MHD_stop_daemon joins
 * workers, before curl_global_cleanup. Uninitialized callers use a one-shot
 * handle for compatibility with standalone clients and tests. */
int ai_client_init(unsigned int capacity);
void ai_client_close(void);

/* 调用独立 Pi 服务。path 仅由后端构造，user_id 来自已验证会话。
 * 返回公共 HTTP 状态码，out_json 由 malloc 分配，调用者 free()。
 * C 只提交/查询任务，不等待模型完成。
 *
 * T2-B：配置了多个 AI 服务实例（AI_SERVICE_URLS）时，按 user_id 取模
 * 粘性路由到固定实例——同一用户的提交/轮询/取消永远命中同一进程，
 * 该进程内的 jobs/conversations 内存态因此始终可见。 */
int ai_service_request(const AppConfig *cfg, const char *method, const char *path,
                       int user_id, const char *body, char **out_json);

/* Shared lifecycle accounting for synchronous and asynchronous transports.
 * Capacity is the sum of sync handles and async transfer slots. Served counts
 * launched transfers; lease_misses includes bounded queue admission failures. */
void ai_client_async_capacity(unsigned int capacity);
void ai_client_transfer_started(void);
void ai_client_transfer_finished(void);
void ai_client_rejected(void);

/* 读取运行期统计；out 为空则忽略。 */
void ai_client_stats(AiClientStats *out);

#endif
