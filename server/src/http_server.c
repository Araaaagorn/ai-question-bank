/* 启用 POSIX 接口（sigaction 等），配合 -std=c11 使用 */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <microhttpd.h>

#include "http_server.h"
#include "db_pool.h"
#include "routes.h"
#include "chat_executor.h"
#include "cJSON.h"
#include "teacher_api.h"
#include "ai_platform.h"
#include <openssl/crypto.h>

typedef struct {
    const AppConfig *cfg;
    ChatExecutor *executor;
} ServerContext;

static enum MHD_Result proxy_response(struct MHD_Connection *conn,
                                      unsigned int status, const char *json) {
    if (!json) {
        status = 500;
        json = "{\"error\":\"服务器内部错误\",\"code\":\"INTERNAL_ERROR\"}";
    }
    struct MHD_Response *response = MHD_create_response_from_buffer(
        strlen(json), (void *)json, MHD_RESPMEM_MUST_COPY);
    if (!response) return MHD_NO;
    MHD_add_response_header(response, "Content-Type", "application/json; charset=utf-8");
    MHD_add_response_header(response, "Cache-Control", "no-store");
    enum MHD_Result result = MHD_queue_response(conn, status, response);
    MHD_destroy_response(response);
    return result;
}

static volatile sig_atomic_t g_stop = 0;
static time_t g_started_at = 0;

long http_server_uptime_seconds(void) {
    if (g_started_at == 0) return 0;
    time_t now = time(NULL);
    return now > g_started_at ? (long)(now - g_started_at) : 0;
}

static void handle_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

/* ── POST 请求体累积上下文 ── */

typedef struct {
    char *body;
    size_t len;
    size_t cap;
    size_t limit;
    int too_large;
    int responded;
    int delivered;
    ChatTask *task;
    sqlite3 *db; /* 每请求独占连接（T1-A）：分发前借用，完成回调统一归还 */
} RequestCtx;

static RequestCtx *ctx_create(void) {
    RequestCtx *ctx = calloc(1, sizeof(RequestCtx));
    if (ctx == NULL) return NULL;
    ctx->cap = 1024;
    ctx->limit = 65536;
    ctx->body = malloc(ctx->cap);
    if (ctx->body == NULL) {
        free(ctx);
        return NULL;
    }
    ctx->body[0] = '\0';
    ctx->len = 0;
    return ctx;
}

static void ctx_free(void *cls) {
    RequestCtx *ctx = (RequestCtx *)cls;
    if (ctx == NULL) return;
    chat_task_release(ctx->task);
    if (ctx->body) OPENSSL_cleanse(ctx->body,ctx->cap);
    free(ctx->body);
    free(ctx);
}

static int ctx_append(RequestCtx *ctx, const char *data, size_t data_len) {
    if (ctx->too_large || data_len > ctx->limit - ctx->len) {
        ctx->too_large = 1; return 0;
    }
    size_t needed = ctx->len + data_len + 1;
    if (needed > ctx->cap) {
        size_t new_cap = ctx->cap * 2;
        while (new_cap < needed) new_cap *= 2;
        char *new_body = realloc(ctx->body, new_cap);
        if (new_body == NULL) return -1;
        ctx->body = new_body;
        ctx->cap = new_cap;
    }
    memcpy(ctx->body + ctx->len, data, data_len);
    ctx->len += data_len;
    ctx->body[ctx->len] = '\0';
    return 0;
}

static void request_completed(void *cls, struct MHD_Connection *conn, void **con_cls,
                               enum MHD_RequestTerminationCode termination) {
    (void)cls; (void)conn; (void)termination;
    /* 连接中断路径同样会走到这里：借出的每请求连接在此统一归还（契约 §3.5）。 */
    RequestCtx *ctx = (RequestCtx *)*con_cls;
    if (ctx != NULL && ctx->db != NULL) {
        db_release(ctx->db);
        ctx->db = NULL;
    }
    ctx_free(*con_cls); *con_cls = NULL;
}

/* ── libmicrohttpd 请求回调 ── */

static enum MHD_Result request_handler(void *cls, struct MHD_Connection *conn,
                                       const char *url, const char *method,
                                       const char *version, const char *upload_data,
                                       size_t *upload_data_size, void **con_cls) {
    (void)version;
    ServerContext *server = cls;

    /* 首次调用：分配上下文 */
    if (*con_cls == NULL) {
        RequestCtx *ctx = ctx_create();
        if (ctx == NULL) return MHD_NO;
        /* Complete tool histories may exceed the public 64KiB request limit.
         * Only the authenticated worker completion route receives the larger cap. */
        if (!strcmp(url,"/internal/v1/queue/complete") && ai_internal_authenticated(conn,server->cfg))
            ctx->limit=2097152;
        *con_cls = ctx;

        /* 某些 MHD 版本会在首次回调时就携带 upload_data，此时直接处理 */
        if (*upload_data_size > 0) {
            if (ctx_append(ctx, upload_data, *upload_data_size) != 0) {
                *upload_data_size = 0;
                return MHD_NO;
            }
            *upload_data_size = 0;
        }
        return MHD_YES;
    }

    RequestCtx *ctx = (RequestCtx *)*con_cls;

    /* 还在接收请求体数据 */
    if (*upload_data_size > 0) {
        if (ctx_append(ctx, upload_data, *upload_data_size) != 0) {
            *upload_data_size = 0;
            return MHD_NO;
        }
        *upload_data_size = 0;
        return MHD_YES;
    }

    if (ctx->task) {
        unsigned int status;
        const char *json;
        if (ctx->delivered || !chat_task_response(ctx->task, &status, &json))
            return MHD_YES;
        ctx->delivered = 1;
        return proxy_response(conn, status, json);
    }
    if (ctx->responded) return MHD_YES;
    ctx->responded = 1;
    if (ctx->too_large) {
        const char *json = "{\"error\":\"请求内容过长\",\"code\":\"REQUEST_TOO_LARGE\"}";
        struct MHD_Response *resp = MHD_create_response_from_buffer(strlen(json), (void *)json, MHD_RESPMEM_PERSISTENT);
        if (resp == NULL) return MHD_NO;
        MHD_add_response_header(resp, "Content-Type", "application/json; charset=utf-8");
        enum MHD_Result ret = MHD_queue_response(conn, 413, resp);
        MHD_destroy_response(resp); return ret;
    }
    /* 每请求独占连接（T1-A）：分发前借用，完成回调统一归还（契约 §3.5）。
     * 池耗尽超时返回 NULL → 503（背压，不排队无限等待）。 */
    ctx->db = db_acquire();
    if (ctx->db == NULL) {
        const char *json =
            "{\"error\":\"服务器繁忙，请稍后重试\",\"code\":\"SERVICE_BUSY\"}";
        struct MHD_Response *resp = MHD_create_response_from_buffer(
            strlen(json), (void *)json, MHD_RESPMEM_PERSISTENT);
        if (resp == NULL) return MHD_NO;
        MHD_add_response_header(resp, "Content-Type",
                                "application/json; charset=utf-8");
        MHD_add_response_header(resp, "Cache-Control", "no-store");
        enum MHD_Result ret = MHD_queue_response(conn, 503, resp);
        MHD_destroy_response(resp);
        return ret;
    }
    if (!strcmp(url, "/api/v1/chat") || !strncmp(url, "/api/v1/chat/", 13)) {
        ChatProxyRequest request;
        enum MHD_Result result = route_chat_prepare(conn, url, method, ctx->body,
            ctx->len, server->cfg, ctx->db, &request);
        if (!request.ready) {
            db_release(ctx->db);
            ctx->db = NULL;
            return result;
        }
        ctx->task = chat_task_reserve(server->executor);
        if (!ctx->task) {
            if (request.charge_id && teacher_api_refund(ctx->db, request.charge_id))
                fprintf(stderr, "[chat-executor] refund_failed\n");
            if (request.payload) OPENSSL_cleanse(request.payload, strlen(request.payload));
            cJSON_free(request.payload);
            free(request.message);
            db_release(ctx->db);
            ctx->db = NULL;
            return proxy_response(conn, 503,
                "{\"error\":\"AI 请求队列已满或正在停止\",\"code\":\"AI_BUSY\"}");
        }
        /* No SQLite lease is retained while queued, performing network I/O,
         * suspended or waiting for the client to consume the response. */
        db_release(ctx->db);
        ctx->db = NULL;
        if (!strcmp(server->cfg->mhd_mode, "thread_per_connection")) {
            /* MHD suspension is unsupported in this debug mode. Its dedicated
             * connection thread may wait; network I/O still uses multi. */
            unsigned int status;
            const char *json;
            chat_task_submit(ctx->task, &request, NULL);
            chat_task_wait(ctx->task, &status, &json);
            ctx->delivered = 1;
            return proxy_response(conn, status, json);
        }
        MHD_suspend_connection(conn);
        chat_task_submit(ctx->task, &request, conn);
        return MHD_YES;
    }
    /* 请求体接收完毕，分发一次；包括断开连接在内的所有清理由完成回调处理。 */
    enum MHD_Result ret = route_dispatch(conn, url, method,
                                         ctx->body, ctx->len,
                                         server->cfg, ctx->db);
    return ret;
}

/* ── 启动服务 ── */

int http_server_start(const AppConfig *cfg) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* cfg and startup state are immutable until all workers have stopped. */
    g_stop = 0;
    signal(SIGPIPE, SIG_IGN);
    /* Optional loopback bind for an SSH tunnel or a same-host reverse proxy. */
    const char *host = getenv("BIND_ADDRESS");
#ifdef AQB_RELEASE
    if (!host || !*host) host = "127.0.0.1";
#else
    if (!host || !*host) host = "0.0.0.0";
#endif
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(cfg->port) };
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
        fprintf(stderr, "BIND_ADDRESS 须为 IPv4 地址\n");
        return -1;
    }
    ServerContext server = { cfg, chat_executor_start(cfg) };
    if (!server.executor) return -1;
    unsigned int flags = MHD_USE_INTERNAL_POLLING_THREAD | MHD_ALLOW_SUSPEND_RESUME;
    unsigned int threads = 0;
    if (strcmp(cfg->mhd_mode, "thread_per_connection") == 0)
        flags |= MHD_USE_THREAD_PER_CONNECTION;
    else {
        threads = (unsigned int)cfg->mhd_threads;
        if (MHD_is_feature_supported(MHD_FEATURE_EPOLL) == MHD_YES)
            flags |= MHD_USE_EPOLL;
    }

    struct MHD_OptionItem options[] = {
        { MHD_OPTION_CONNECTION_LIMIT, cfg->mhd_connection_limit, NULL },
        { MHD_OPTION_END, 0, NULL },
        { MHD_OPTION_END, 0, NULL }
    };
    /* MHD rejects a pool size in thread-per-connection mode. Size 1 uses
     * its single polling worker, preserving a useful baseline for benchmarks. */
    if (threads > 1) {
        options[1].option = MHD_OPTION_THREAD_POOL_SIZE;
        options[1].value = threads;
    }
    struct MHD_Daemon *daemon = MHD_start_daemon(
        flags,
        (uint16_t)cfg->port, NULL, NULL,
        &request_handler, &server,
        MHD_OPTION_NOTIFY_COMPLETED, request_completed, NULL,
        MHD_OPTION_SOCK_ADDR, (struct sockaddr *)&address,
        MHD_OPTION_ARRAY, options,
        MHD_OPTION_END);
    if (daemon == NULL) {
        chat_executor_stop(server.executor);
        chat_executor_free(server.executor);
        fprintf(stderr, "✘ HTTP 服务启动失败（端口 %d 可能被占用）\n", cfg->port);
        return -1;
    }

    fprintf(stderr, "[http] mode=%s workers=%u connection_limit=%u\n",
            cfg->mhd_mode, threads, cfg->mhd_connection_limit);
    g_started_at = time(NULL);
    fprintf(stderr, "✔ HTTP 服务运行中: http://%s:%d （Ctrl+C 停止）\n", host, cfg->port);
    while (!g_stop) sleep(1);

    chat_executor_stop(server.executor);
    MHD_stop_daemon(daemon);
    chat_executor_free(server.executor);
    fprintf(stderr, "✔ 服务已停止\n");
    return 0;
}
