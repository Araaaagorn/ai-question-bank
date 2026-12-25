#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <openssl/crypto.h>
#include "chat_executor.h"
#include "conversations.h"
#include "cJSON.h"
#include "ai_transfer.h"
#include "ai_client.h"
#include "db_pool.h"
#include "teacher_api.h"
#include "quota.h"
#include "audit.h"

enum TaskState { TASK_RESERVED, TASK_QUEUED, TASK_ACTIVE, TASK_FINALIZING, TASK_DONE };

struct ChatTask {
    ChatExecutor *executor;
    ChatTask *next;
    enum TaskState state;
    unsigned int refs;
    long long deadline;
    struct MHD_Connection *connection;
    ChatProxyRequest request;
    CURL *easy;
    AiTransfer *transfer;
    int unsent;
    unsigned int status;
    char *json;
};

struct ChatExecutor {
    const AppConfig *cfg;
    pthread_mutex_t lock;
    pthread_cond_t completed;
    pthread_cond_t responses;
    pthread_t io_thread;
    pthread_t reconciler;
    int reconciler_started;
    pthread_t *workers;
    int worker_count;
    int stopping;
    int workers_stop;
    unsigned int outstanding;
    ChatTask *pending_head;
    ChatTask *pending_tail;
    ChatTask *done_head;
    ChatTask *done_tail;
    ChatTask *ready_head;
    ChatTask *ready_tail;
    /* multi and active list belong exclusively to the I/O thread. Other
     * threads may only call curl_multi_wakeup, which libcurl makes thread-safe. */
    CURLM *multi;
    ChatTask *active;
    int active_count;
};

static long long now_ms(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (long long)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void clear_payload(ChatTask *task) {
    char *payload = task->request.payload;
    if (payload) {
        OPENSSL_cleanse(payload, strlen(payload));
        cJSON_free(payload);
        task->request.payload = NULL;
    }
}

static void free_task(ChatTask *task) {
    clear_payload(task);
    /* message 必须活到 finalizer 落库之后：finish_task 先于持久化执行，
     * 在 clear_payload 里释放会让节点内容变成空指针。 */
    free(task->request.message);
    free(task->json);
    free(task);
}

void chat_task_release(ChatTask *task) {
    if (!task) return;
    ChatExecutor *executor = task->executor;
    pthread_mutex_lock(&executor->lock);
    task->connection = NULL;
    if (task->state == TASK_RESERVED) {
        --executor->outstanding;
        curl_multi_wakeup(executor->multi);
    }
    int dispose = --task->refs == 0;
    pthread_mutex_unlock(&executor->lock);
    if (dispose) free_task(task);
}

ChatTask *chat_task_reserve(ChatExecutor *executor) {
    ChatTask *task = calloc(1, sizeof(*task));
    if (!task) return NULL;
    pthread_mutex_lock(&executor->lock);
    unsigned int limit = (unsigned int)(executor->cfg->ai_proxy_concurrency +
                                        executor->cfg->ai_proxy_queue_limit);
    if (executor->stopping || executor->outstanding >= limit) {
        pthread_mutex_unlock(&executor->lock);
        free(task);
        ai_client_rejected();
        return NULL;
    }
    ++executor->outstanding;
    task->executor = executor;
    task->refs = 1;
    task->deadline = now_ms() + executor->cfg->ai_request_timeout_ms;
    pthread_mutex_unlock(&executor->lock);
    return task;
}

void chat_task_submit(ChatTask *task, ChatProxyRequest *request,
                      struct MHD_Connection *connection) {
    ChatExecutor *executor = task->executor;
    pthread_mutex_lock(&executor->lock);
    task->request = *request;
    request->payload = NULL;
    task->connection = connection;
    task->state = TASK_QUEUED;
    ++task->refs; /* Executor owns this reference through finalization. */
    if (executor->pending_tail) executor->pending_tail->next = task;
    else executor->pending_head = task;
    executor->pending_tail = task;
    curl_multi_wakeup(executor->multi);
    pthread_mutex_unlock(&executor->lock);
}

int chat_task_response(ChatTask *task, unsigned int *status, const char **json) {
    ChatExecutor *executor = task->executor;
    pthread_mutex_lock(&executor->lock);
    int done = task->state == TASK_DONE;
    if (done) {
        *status = task->status;
        *json = task->json;
    }
    pthread_mutex_unlock(&executor->lock);
    return done;
}

void chat_task_wait(ChatTask *task, unsigned int *status, const char **json) {
    ChatExecutor *executor = task->executor;
    pthread_mutex_lock(&executor->lock);
    while (task->state != TASK_DONE)
        pthread_cond_wait(&executor->responses, &executor->lock);
    *status = task->status;
    *json = task->json;
    pthread_mutex_unlock(&executor->lock);
}

static void finish_task(ChatTask *task) {
    ChatExecutor *executor = task->executor;
    clear_payload(task);
    pthread_mutex_lock(&executor->lock);
    task->state = TASK_FINALIZING;
    task->next = NULL;
    if (executor->done_tail) executor->done_tail->next = task;
    else executor->done_head = task;
    executor->done_tail = task;
    pthread_cond_signal(&executor->completed);
    pthread_mutex_unlock(&executor->lock);
}

static void fail_task(ChatTask *task, unsigned int status, const char *json, int unsent) {
    task->status = status;
    task->json = strdup(json);
    task->unsent = unsent;
    finish_task(task);
}

/* C2：任务终态落 conversation_nodes。
 * POST 202 落 user 节点；GET/DELETE 回执落终态并在成功时补写 assistant。
 * 写失败只记日志，不影响回包——之后任意一次 GET 会按同一 job_id 幂等补写。 */
static void persist_chat(sqlite3 *db, const ChatTask *task) {
    if (db == NULL || task == NULL || task->json == NULL) return;
    cJSON *json = cJSON_Parse(task->json);
    if (json == NULL) return;
    cJSON *job = cJSON_GetObjectItemCaseSensitive(json, "job_id");
    cJSON *conversation = cJSON_GetObjectItemCaseSensitive(json, "conversation_id");
    cJSON *mode = cJSON_GetObjectItemCaseSensitive(json, "mode");
    cJSON *state = cJSON_GetObjectItemCaseSensitive(json, "status");
    cJSON *reply = cJSON_GetObjectItemCaseSensitive(json, "reply");
    if (task->status >= 200 && task->status < 300 && cJSON_IsString(job) &&
        quota_receipt(db, task->request.charge_id, task->request.user_id, job->valuestring,
                      cJSON_GetObjectItemCaseSensitive(json, "usage")))
        fprintf(stderr, "[chat-executor] quota_receipt_failed\n");
    int rc = 0;
    if (strcmp(task->request.method, "POST") == 0) {
        if (cJSON_IsString(job) && cJSON_IsString(conversation) && task->request.message != NULL) {
            ConversationTurn turn = {
                .conversation_id = conversation->valuestring,
                .job_id = job->valuestring,
                .user_id = task->request.user_id,
                .question_id = task->request.question_id,
                .parent_node_id = task->request.parent_node_id,
                .message = task->request.message,
                .mode = cJSON_IsString(mode) ? mode->valuestring : NULL,
            };
            rc = conversation_begin(db, &turn);
        }
        /* Pi 也可能同步返回终态（200），同样回写一次。 */
        if (rc == 0 && cJSON_IsString(job) && cJSON_IsString(state) &&
            strcmp(state->valuestring, "succeeded") == 0)
            rc = conversation_settle(db, job->valuestring, state->valuestring,
                                     cJSON_IsString(reply) ? reply->valuestring : NULL);
    } else {
        const char *prefix = "/internal/v1/jobs/";
        size_t length = strlen(prefix);
        const char *job_id = task->request.path + length;
        if (strncmp(task->request.path, prefix, length) == 0 && cJSON_IsString(state))
            rc = conversation_settle(db, job_id, state->valuestring,
                                     cJSON_IsString(reply) ? reply->valuestring : NULL);
    }
    if (rc != 0) fprintf(stderr, "[chat-executor] persist_failed\n");
    cJSON_Delete(json);
}

static void *finalize_requests(void *argument) {
    ChatExecutor *executor = argument;
    for (;;) {
        pthread_mutex_lock(&executor->lock);
        while (!executor->done_head && !executor->workers_stop)
            pthread_cond_wait(&executor->completed, &executor->lock);
        ChatTask *task = executor->done_head;
        if (!task) {
            pthread_mutex_unlock(&executor->lock);
            return NULL;
        }
        executor->done_head = task->next;
        if (!executor->done_head) executor->done_tail = NULL;
        pthread_mutex_unlock(&executor->lock);

        /* Database work never blocks the curl event loop, and holds a separate
         * lease only for this short refund transaction. Unknown results retain
         * the charge: no retry or duplicate submission is attempted. */
        if (task->request.charge_id &&
            (task->unsent || route_chat_rejected((int)task->status, task->json))) {
            sqlite3 *db = db_acquire();
            if (!db || teacher_api_refund(db, task->request.charge_id))
                fprintf(stderr, "[chat-executor] refund_failed\n");
            db_release(db);
        }
        if (!task->json) {
            task->status = 500;
            task->json = strdup("{\"error\":\"服务器内部错误\",\"code\":\"INTERNAL_ERROR\"}");
        }
        /* 统一审计：异步回执等价于同步 handle_chat 经 reply_json 的
         * record_response 采集，按任务落库 ai/submit 与终态事件。 */
        {
            sqlite3 *audit_db = db_acquire();
            if (audit_db) {
                audit_chat(audit_db, task->request.user_id,
                           task->request.method, (int)task->status, task->json);
                persist_chat(audit_db, task);
                db_release(audit_db);
            }
        }
        pthread_mutex_lock(&executor->lock);
        task->state = TASK_DONE;
        pthread_cond_broadcast(&executor->responses);
        task->next = NULL;
        if (executor->ready_tail) executor->ready_tail->next = task;
        else executor->ready_head = task;
        executor->ready_tail = task;
        curl_multi_wakeup(executor->multi);
        pthread_mutex_unlock(&executor->lock);
    }
}

/* One notifier owns resume calls. Finalizers only publish results. Never
 * enter MHD under our mutex: MHD completion callbacks also release tasks. */
static void resume_ready(ChatExecutor *executor) {
    for (;;) {
        pthread_mutex_lock(&executor->lock);
        ChatTask *task = executor->ready_head;
        if (!task) {
            pthread_mutex_unlock(&executor->lock);
            return;
        }
        executor->ready_head = task->next;
        if (!executor->ready_head) executor->ready_tail = NULL;
        struct MHD_Connection *connection = task->connection;
        pthread_mutex_unlock(&executor->lock);
        /* Suspended connections cannot complete before resume; stop waits for
         * this step. The executor reference protects immediate callbacks. */
        if (connection) MHD_resume_connection(connection);
        pthread_mutex_lock(&executor->lock);
        task->connection = NULL;
        --executor->outstanding;
        int dispose = --task->refs == 0;
        pthread_mutex_unlock(&executor->lock);
        if (dispose) free_task(task);
    }
}

static ChatTask *take_pending(ChatExecutor *executor, int *stopping, long *wait_ms) {
    pthread_mutex_lock(&executor->lock);
    *stopping = executor->stopping;
    ChatTask *previous = NULL;
    ChatTask *task = executor->pending_head;
    long long time = now_ms();
    while (task) {
        long remaining = (long)(task->deadline - time);
        if (*stopping || remaining <= 0 ||
            executor->active_count < executor->cfg->ai_proxy_concurrency) {
            if (previous) previous->next = task->next;
            else executor->pending_head = task->next;
            if (executor->pending_tail == task) executor->pending_tail = previous;
            task->next = NULL;
            break;
        }
        if (remaining < *wait_ms) *wait_ms = remaining;
        previous = task;
        task = task->next;
    }
    pthread_mutex_unlock(&executor->lock);
    return task;
}

static void remove_active(ChatExecutor *executor, ChatTask *task) {
    ChatTask **position = &executor->active;
    while (*position != task) position = &(*position)->next;
    *position = task->next;
    --executor->active_count;
    ai_client_transfer_finished();
    curl_multi_remove_handle(executor->multi, task->easy);
}

static void destroy_transfer(ChatTask *task) {
    ai_transfer_destroy(task->transfer);
    curl_easy_cleanup(task->easy);
    task->transfer = NULL;
    task->easy = NULL;
}

static void launch_request(ChatTask *task) {
    ChatExecutor *executor = task->executor;
    long remaining = (long)(task->deadline - now_ms());
    if (remaining <= 0) {
        fail_task(task, 504, "{\"error\":\"AI 请求排队超时\",\"code\":\"AI_SERVICE_TIMEOUT\"}", 1);
        return;
    }
    task->easy = curl_easy_init();
    if (!task->easy) {
        fail_task(task, 500, "{\"error\":\"服务器内部错误\",\"code\":\"INTERNAL_ERROR\"}", 1);
        return;
    }
    task->status = (unsigned int)ai_transfer_create(task->easy, executor->cfg,
        task->request.method, task->request.path, task->request.user_id,
        task->request.payload, remaining, &task->transfer, &task->json);
    if (task->status) {
        destroy_transfer(task);
        task->unsent = 1;
        finish_task(task);
        return;
    }
    if (curl_easy_setopt(task->easy, CURLOPT_PRIVATE, task) != CURLE_OK ||
        curl_multi_add_handle(executor->multi, task->easy) != CURLM_OK) {
        destroy_transfer(task);
        fail_task(task, 503, "{\"error\":\"AI 服务暂时不可用\",\"code\":\"AI_SERVICE_UNAVAILABLE\"}", 1);
        return;
    }
    pthread_mutex_lock(&executor->lock);
    task->state = TASK_ACTIVE;
    pthread_mutex_unlock(&executor->lock);
    task->next = executor->active;
    executor->active = task;
    ++executor->active_count;
    ai_client_transfer_started();
}

static void *run_io(void *argument) {
    ChatExecutor *executor = argument;
    int stopping = 0;
    for (;;) {
        resume_ready(executor);
        long wait_ms = 1000;
        ChatTask *task;
        while ((task = take_pending(executor, &stopping, &wait_ms))) {
            if (stopping)
                fail_task(task, 503, "{\"error\":\"AI 服务正在停止\",\"code\":\"AI_SERVICE_UNAVAILABLE\"}", 1);
            else launch_request(task);
        }
        task = executor->active;
        while (task) {
            ChatTask *next = task->next;
            long remaining = (long)(task->deadline - now_ms());
            if (stopping || remaining <= 0) {
                remove_active(executor, task);
                if (stopping) {
                    destroy_transfer(task);
                    fail_task(task, 503, "{\"error\":\"AI 服务正在停止\",\"code\":\"AI_SERVICE_UNAVAILABLE\"}", 0);
                } else {
                    task->status = (unsigned int)ai_transfer_finish(task->transfer,
                        CURLE_OPERATION_TIMEDOUT, &task->json);
                    destroy_transfer(task);
                    finish_task(task);
                }
            } else if (remaining < wait_ms) wait_ms = remaining;
            task = next;
        }
        int running;
        CURLMcode code = curl_multi_perform(executor->multi, &running);
        CURLMsg *message;
        int left;
        while ((message = curl_multi_info_read(executor->multi, &left))) {
            if (message->msg != CURLMSG_DONE) continue;
            task = NULL;
            curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &task);
            CURLcode result = message->data.result;
            remove_active(executor, task);
            task->status = (unsigned int)ai_transfer_finish(task->transfer,
                                                          result, &task->json);
            destroy_transfer(task);
            finish_task(task);
        }
        if (code != CURLM_OK) {
            fprintf(stderr, "[chat-executor] multi_failed\n");
            pthread_mutex_lock(&executor->lock);
            executor->stopping = 1;
            pthread_mutex_unlock(&executor->lock);
        }
        resume_ready(executor);
        pthread_mutex_lock(&executor->lock);
        int done = executor->stopping && executor->outstanding == 0;
        pthread_mutex_unlock(&executor->lock);
        if (done) return NULL;
        if (curl_multi_poll(executor->multi, NULL, 0, (int)wait_ms, NULL) != CURLM_OK) {
            pthread_mutex_lock(&executor->lock);
            executor->stopping = 1;
            pthread_mutex_unlock(&executor->lock);
        }
    }
}

static int is_stopping(ChatExecutor *executor) {
    pthread_mutex_lock(&executor->lock);
    int stop = executor->stopping;
    pthread_mutex_unlock(&executor->lock);
    return stop;
}

/* C2：关闭页面后的兜底对账。
 * 任务终态只依赖 Pi 的 job_id：定期扫"超过 5 秒仍未回写"的 user 节点，
 * 用 GET /internal/v1/jobs/{id} 取回真实终态补写，绝不重新提交模型。
 * 404 表示 Pi 侧已过期，标记 failed，避免节点树永久停在等待态。 */
static void reconcile_once(ChatExecutor *executor) {
    sqlite3 *db = db_acquire();
    if (db == NULL) return;
    char jobs[20][40];
    int owners[20];
    int count = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT job_id,owner_user_id FROM conversation_nodes"
            " WHERE role='user' AND status='pending' AND job_id IS NOT NULL"
            " AND created_at < CAST(strftime('%s','now') AS INTEGER) - 5"
            " ORDER BY id LIMIT 20", -1, &st, NULL) == SQLITE_OK) {
        while (count < 20 && sqlite3_step(st) == SQLITE_ROW) {
            const char *job = (const char *)sqlite3_column_text(st, 0);
            if (job == NULL || strlen(job) != 36) continue;
            memcpy(jobs[count], job, 37);
            owners[count] = sqlite3_column_int(st, 1);
            count++;
        }
        sqlite3_finalize(st);
    }
    /* 网络请求期间归还数据库连接，停服后不再启动下一项。 */
    db_release(db);
    for (int i = 0; i < count && !is_stopping(executor); i++) {
        char path[128];
        snprintf(path, sizeof(path), "/internal/v1/jobs/%.36s", jobs[i]);
        char *json = NULL;
        int status = ai_service_request(executor->cfg, "GET", path, owners[i], NULL, &json);
        cJSON *body = json != NULL ? cJSON_Parse(json) : NULL;
        cJSON *state = cJSON_GetObjectItemCaseSensitive(body, "status");
        cJSON *reply = cJSON_GetObjectItemCaseSensitive(body, "reply");
        const char *job = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "job_id"));
        if (status == 200 && job && !strcmp(job, jobs[i]) && cJSON_IsString(state)) {
            /* 与前台 GET 一致，以已绑定的任务号和提交人更新原扣次。
             * 写入异常时保留 pending，下轮继续读取，不重发模型请求。 */
            db = db_acquire();
            if (db) {
                if (quota_receipt(db, 0, owners[i], jobs[i],
                                  cJSON_GetObjectItemCaseSensitive(body, "usage")))
                    fprintf(stderr, "[chat-executor] quota_receipt_failed\n");
                else
                    conversation_settle(db, jobs[i], state->valuestring,
                                        cJSON_IsString(reply) ? reply->valuestring : NULL);
                db_release(db);
            }
        } else if (status == 404) {
            db = db_acquire();
            if (db) {
                conversation_expire(db, jobs[i]);
                db_release(db);
            }
        }
        cJSON_Delete(body);
        free(json);
    }
}

static void *run_reconciler(void *argument) {
    ChatExecutor *executor = argument;
    for (;;) {
        for (int slice = 0; slice < 4; slice++) {
            struct timespec pause = {0, 500 * 1000 * 1000};
            nanosleep(&pause, NULL);
            if (is_stopping(executor)) return NULL;
        }
        reconcile_once(executor);
    }
}

ChatExecutor *chat_executor_start(const AppConfig *cfg) {
    ChatExecutor *executor = calloc(1, sizeof(*executor));
    if (!executor) return NULL;
    executor->cfg = cfg;
    if (pthread_mutex_init(&executor->lock, NULL)) {
        free(executor);
        return NULL;
    }
    if (pthread_cond_init(&executor->completed, NULL)) {
        pthread_mutex_destroy(&executor->lock);
        free(executor);
        return NULL;
    }
    if (pthread_cond_init(&executor->responses, NULL)) {
        pthread_cond_destroy(&executor->completed);
        pthread_mutex_destroy(&executor->lock);
        free(executor);
        return NULL;
    }
    executor->multi = curl_multi_init();
    executor->workers = calloc((size_t)cfg->ai_proxy_workers, sizeof(pthread_t));
    if (!executor->multi || !executor->workers) goto failure;
    if (curl_multi_setopt(executor->multi, CURLMOPT_MAX_TOTAL_CONNECTIONS,
                          (long)cfg->ai_proxy_concurrency) != CURLM_OK ||
        curl_multi_setopt(executor->multi, CURLMOPT_MAX_HOST_CONNECTIONS,
                          (long)cfg->ai_proxy_concurrency) != CURLM_OK ||
        curl_multi_setopt(executor->multi, CURLMOPT_MAXCONNECTS,
                          (long)cfg->ai_proxy_concurrency) != CURLM_OK) goto failure;
    for (int i = 0; i < cfg->ai_proxy_workers; i++) {
        if (pthread_create(&executor->workers[i], NULL, finalize_requests, executor)) goto failure;
        ++executor->worker_count;
    }
    if (pthread_create(&executor->io_thread, NULL, run_io, executor)) goto failure;
    if (pthread_create(&executor->reconciler, NULL, run_reconciler, executor)) {
        /* I/O 线程已在使用 multi 和互斥锁，先沿正常停机路径唤醒并回收。 */
        chat_executor_stop(executor);
        chat_executor_free(executor);
        return NULL;
    }
    executor->reconciler_started = 1;
    ai_client_async_capacity((unsigned int)cfg->ai_proxy_concurrency);
    return executor;
failure:
    pthread_mutex_lock(&executor->lock);
    executor->workers_stop = 1;
    pthread_cond_broadcast(&executor->completed);
    pthread_mutex_unlock(&executor->lock);
    for (int i = 0; i < executor->worker_count; i++) pthread_join(executor->workers[i], NULL);
    chat_executor_free(executor);
    return NULL;
}

void chat_executor_stop(ChatExecutor *executor) {
    pthread_mutex_lock(&executor->lock);
    executor->stopping = 1;
    curl_multi_wakeup(executor->multi);
    pthread_mutex_unlock(&executor->lock);
    pthread_join(executor->io_thread, NULL);
    if (executor->reconciler_started) pthread_join(executor->reconciler, NULL);
    ai_client_async_capacity(0);
    pthread_mutex_lock(&executor->lock);
    executor->workers_stop = 1;
    pthread_cond_broadcast(&executor->completed);
    pthread_mutex_unlock(&executor->lock);
    for (int i = 0; i < executor->worker_count; i++) pthread_join(executor->workers[i], NULL);
}

void chat_executor_free(ChatExecutor *executor) {
    if (!executor) return;
    if (executor->multi) curl_multi_cleanup(executor->multi);
    free(executor->workers);
    pthread_cond_destroy(&executor->responses);
    pthread_cond_destroy(&executor->completed);
    pthread_mutex_destroy(&executor->lock);
    free(executor);
}
