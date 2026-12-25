#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "config.h"
#include "concurrency.h"

#ifndef AQB_RELEASE
/* 从 server/ 工作目录自动加载 .env 文件（若存在），
 * 不覆盖已有环境变量（setenv overwrite=0）。
 * 使 make run / 直接运行二进制都能自动读取配置。 */
static void load_env_file(void) {
    FILE *f = fopen(".env", "r");
    if (f == NULL) return;

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        /* 跳过注释和空行 */
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;

        char *eq = strchr(line, '=');
        if (eq == NULL) continue;

        *eq = '\0';
        char *key = line;
        char *val = eq + 1;

        /* 去掉 value 尾部换行符 */
        size_t vlen = strlen(val);
        while (vlen > 0 && (val[vlen - 1] == '\n' || val[vlen - 1] == '\r')) {
            val[--vlen] = '\0';
        }

        /* 去掉 key 尾部空白 */
        size_t klen = strlen(key);
        while (klen > 0 && (key[klen - 1] == ' ' || key[klen - 1] == '\t')) {
            key[--klen] = '\0';
        }

        if (key[0] == '\0') continue;

        setenv(key, val, 0); /* 不覆盖已存在的环境变量 */
    }
    fclose(f);
}

#endif

static const char *env_or(const char *key, const char *fallback) {
    const char *v = getenv(key);
    return (v != NULL && v[0] != '\0') ? v : fallback;
}

/* 禁止0（libcurl表示不限时）、负数、溢出和尾随垃圾；日志不输出原始值。 */
static long timeout_ms(const char *key, long fallback) {
    const char *value = getenv(key);
    if (value == NULL || value[0] == '\0') return fallback;
    for (const char *p = value; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') goto invalid;
    }
    errno = 0;
    char *end;
    long parsed = strtol(value, &end, 10);
    if (errno == 0 && *end == '\0' && parsed >= 1 && parsed <= AI_SERVICE_TIMEOUT_MS_MAX) return parsed;
invalid:
    fprintf(stderr, "[config] invalid %s; using default %ld ms (allowed 1-%ld)\n",
            key, fallback, AI_SERVICE_TIMEOUT_MS_MAX);
    return fallback;
}

/* 整数环境变量：只接受纯数字，越界/非法回退默认并只记日志（契约 §2.5 D5）。 */
static int env_int_range(const char *key, int fallback, int min, int max) {
    const char *value = getenv(key);
    if (value == NULL || value[0] == '\0') return fallback;
    for (const char *p = value; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') goto invalid;
    }
    errno = 0;
    char *end = NULL;
    long parsed = strtol(value, &end, 10);
    if (errno == 0 && end != NULL && *end == '\0' &&
        parsed >= (long)min && parsed <= (long)max) {
        return (int)parsed;
    }
invalid:
    fprintf(stderr, "[config] invalid %s; using default %d (allowed %d-%d)\n",
            key, fallback, min, max);
    return fallback;
}

/* 解析 AI_SERVICE_URLS（逗号分隔的 http(s) 基地址）。
 * 只接受 http:// 或 https:// 前缀，非法项忽略并只记一条日志（不打印原始值）。
 * 返回有效项个数；调用方保证至少退回单实例 AI_SERVICE_URL。 */
static int split_instance_urls(const char *raw, const char **out, int max) {
    int count = 0;
    const char *p = raw;
    while (p != NULL && *p != '\0' && count < max) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (*p == '\0') break;
        const char *start = p;
        while (*p != '\0' && *p != ',') p++;
        size_t len = (size_t)(p - start);
        while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) len--;
        if (len == 0 || len > 255) {
            fprintf(stderr, "[config] AI_SERVICE_URLS 含空项或超长项，已忽略\n");
            continue;
        }
        char *item = malloc(len + 1);
        if (item == NULL) break;
        memcpy(item, start, len);
        item[len] = '\0';
        if (strncmp(item, "http://", 7) == 0 || strncmp(item, "https://", 8) == 0) {
            out[count++] = item;
        } else {
            fprintf(stderr, "[config] AI_SERVICE_URLS 含非 http(s) 项，已忽略\n");
            free(item);
        }
    }
    return count;
}

AppConfig config_load(void) {
#ifndef AQB_RELEASE
    const char *skip_env = getenv("AQB_SKIP_ENV_FILE");
    if (skip_env == NULL || strcmp(skip_env, "1") != 0) load_env_file();
#endif
    AppConfig cfg = {0};
    cfg.port = atoi(env_or("PORT", "8000"));
    if (cfg.port <= 0 || cfg.port > 65535) cfg.port = 8000;
    cfg.db_path = env_or("DATABASE_PATH", "data/ai_question_bank.db");
    cfg.web_root = env_or("WEB_ROOT", "../web");
    cfg.ai_service_url = env_or("AI_SERVICE_URL", "http://127.0.0.1:8001");
    cfg.ai_service_token = env_or("AI_SERVICE_TOKEN", "");
    cfg.ai_connect_timeout_ms = timeout_ms("AI_CONNECT_TIMEOUT_MS", AI_CONNECT_TIMEOUT_MS_DEFAULT);
    cfg.ai_request_timeout_ms = timeout_ms("AI_REQUEST_TIMEOUT_MS", AI_REQUEST_TIMEOUT_MS_DEFAULT);
    const char *routing=env_or("AI_ROUTING_MODE","teacher");
    cfg.ai_routing_mode=!strcmp(routing,"platform") ? "platform" : "teacher";
    if (strcmp(routing,"teacher") && strcmp(routing,"platform")) fprintf(stderr,"[config] invalid AI_ROUTING_MODE; using teacher\n");
    cfg.ai_key_encryption_key=env_or("AI_KEY_ENCRYPTION_KEY","");
    const char *limit=env_or("AI_STUDENT_DAILY_LIMIT","20");
    int valid=1;
    for (const char *p=limit;*p;p++) if (*p<'0' || *p>'9') valid=0;
    errno=0; char *limit_end=NULL; long daily=strtol(limit,&limit_end,10);
    cfg.ai_student_daily_limit=valid && !errno && limit_end && !*limit_end && daily>=1 && daily<=10000 ? (int)daily : 20;
    if (cfg.ai_student_daily_limit==20 && strcmp(limit,"20")) fprintf(stderr,"[config] AI_STUDENT_DAILY_LIMIT normalized or defaulted\n");

    /* 并发配置（T0-3 D5）：默认值由 AIQB_CONCURRENCY 派生，环境变量可覆盖 */
    {
        const char *mode = env_or("MHD_MODE", "thread_pool");
        if (strcmp(mode, "thread_pool") != 0 &&
            strcmp(mode, "thread_per_connection") != 0) {
            fprintf(stderr, "[config] invalid MHD_MODE; using thread_pool\n");
            mode = "thread_pool";
        }
        cfg.mhd_mode = mode;
    }
    cfg.mhd_threads = env_int_range("MHD_THREADS", AIQB_MHD_THREADS, 1, 256);
    cfg.mhd_connection_limit = (unsigned int)env_int_range(
        "MHD_CONNECTION_LIMIT", AIQB_MHD_CONNECTION_LIMIT, 1, 65535);
    cfg.db_pool_size = env_int_range("DB_POOL_SIZE", AIQB_DB_POOL_SIZE, 1, 256);
    if (cfg.db_pool_size < cfg.mhd_threads) {
        /* 契约 §2.5：连接池须 ≥ MHD_THREADS（每 worker 至少一个独占连接） */
        fprintf(stderr,
                "[config] DB_POOL_SIZE(%d) < MHD_THREADS(%d); raised to %d\n",
                cfg.db_pool_size, cfg.mhd_threads, cfg.mhd_threads);
        cfg.db_pool_size = cfg.mhd_threads;
    }
    cfg.sqlite_busy_timeout_ms = timeout_ms("SQLITE_BUSY_TIMEOUT_MS", 5000L);

    /* 多实例部署（T2-0 D8） */
    cfg.session_ttl_seconds = (long)env_int_range("SESSION_TTL_HOURS", 24, 1, 720) * 3600L;

    {
        static char instance_buf[48];
        const char *instance = getenv("INSTANCE_ID");
        if (instance != NULL && instance[0] != '\0' && strlen(instance) <= 32) {
            cfg.instance_id = instance;
        } else {
            snprintf(instance_buf, sizeof(instance_buf), "port-%d", cfg.port);
            cfg.instance_id = instance_buf;
        }
    }

    /* T2-B：AI 服务多实例。AI_SERVICE_URLS 为空时退回单实例 AI_SERVICE_URL。 */
    {
        const char *urls = getenv("AI_SERVICE_URLS");
        if (urls != NULL && urls[0] != '\0') {
            cfg.ai_service_instance_count =
                split_instance_urls(urls, cfg.ai_service_instances, AIQB_MAX_AI_INSTANCES);
            if (cfg.ai_service_instance_count == 0)
                fprintf(stderr, "[config] AI_SERVICE_URLS 无有效项；退回 AI_SERVICE_URL\n");
        }
        if (cfg.ai_service_instance_count == 0) {
            cfg.ai_service_instances[0] = cfg.ai_service_url;
            cfg.ai_service_instance_count = 1;
        }
    }

    const char *transport=env_or("AI_TRANSPORT","http");
    cfg.ai_streams=!strcmp(transport,"streams");
    if (cfg.ai_streams && (!cfg.ai_service_token || strlen(cfg.ai_service_token)<32 || strlen(cfg.ai_service_token)>128)) {
        fprintf(stderr,"AI_SERVICE_TOKEN must be configured for streams\n"); exit(1);
    }
    if (strcmp(transport,"streams") && strcmp(transport,"http")) { fprintf(stderr,"invalid AI_TRANSPORT\n"); exit(1); }
    cfg.ai_job_limit=env_int_range("AI_JOB_LIMIT",1024,1,100000);
    cfg.ai_lease_seconds=env_int_range("AI_LEASE_SECONDS",60,5,600);
    cfg.ai_master_key_id=env_or("AI_MASTER_KEY_ID","legacy-1");
    cfg.ai_proxy_concurrency = env_int_range("AI_PROXY_CONCURRENCY", 32, 1, 256);
    cfg.ai_proxy_queue_limit = env_int_range("AI_PROXY_QUEUE_LIMIT", 64, 0, 4096);
    cfg.ai_proxy_workers = env_int_range("AI_PROXY_WORKERS", 2, 1, 32);
    return cfg;
}
