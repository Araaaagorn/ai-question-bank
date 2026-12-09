#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <curl/curl.h>
#include "cJSON.h"
#include "ai_client.h"

typedef struct {
    CURL *handle;
    int busy;
} CurlSlot;

static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static CurlSlot *pool;
static unsigned int pool_size;

/* 运行期统计（T2-D）：只在借还句柄处更新，不加额外锁。 */
static unsigned int  g_in_flight = 0;
static unsigned long g_served = 0;
static unsigned long g_lease_misses = 0;

int ai_client_init(unsigned int capacity) {
    if (capacity == 0 || capacity > 65535) return -1;
    pthread_mutex_lock(&pool_lock);
    if (pool != NULL) {
        pthread_mutex_unlock(&pool_lock);
        return -1;
    }
    pool = calloc(capacity, sizeof(*pool));
    if (pool != NULL) pool_size = capacity;
    pthread_mutex_unlock(&pool_lock);
    return pool != NULL ? 0 : -1;
}

/* The mutex covers leasing only, never a network transfer. A CURL handle
 * may move between threads, but exactly one request owns it at a time. */
static CURL *lease_handle(int *pooled) {
    *pooled = 0;
    pthread_mutex_lock(&pool_lock);
    if (pool == NULL) {
        pthread_mutex_unlock(&pool_lock);
        return curl_easy_init();
    }
    for (unsigned int i = 0; i < pool_size; i++) {
        if (pool[i].busy) continue;
        if (pool[i].handle == NULL) pool[i].handle = curl_easy_init();
        if (pool[i].handle == NULL) break;
        pool[i].busy = 1;
        *pooled = 1;
        CURL *handle = pool[i].handle;
        pthread_mutex_unlock(&pool_lock);
        return handle;
    }
    pthread_mutex_unlock(&pool_lock);
    return NULL;
}

static void release_handle(CURL *handle, int pooled) {
    if (!pooled) {
        curl_easy_cleanup(handle);
        return;
    }
    __atomic_sub_fetch(&g_in_flight, 1, __ATOMIC_RELAXED);
    /* Remove user headers, body and callback pointers before their buffers
     * expire. easy_reset preserves the connection and DNS caches. */
    curl_easy_reset(handle);
    pthread_mutex_lock(&pool_lock);
    for (unsigned int i = 0; i < pool_size; i++) {
        if (pool[i].handle == handle) {
            pool[i].busy = 0;
            break;
        }
    }
    pthread_mutex_unlock(&pool_lock);
}

void ai_client_close(void) {
    /* Caller has joined all workers. */
    pthread_mutex_lock(&pool_lock);
    for (unsigned int i = 0; i < pool_size; i++)
        if (pool[i].handle != NULL) curl_easy_cleanup(pool[i].handle);
    free(pool);
    pool = NULL;
    pool_size = 0;
    pthread_mutex_unlock(&pool_lock);
}

#define MAX_AI_RESPONSE 65536U
typedef struct { char *data; size_t len; int too_large; int allocation_failed; } ResponseBuffer;

static size_t receive_data(char *data, size_t size, size_t count, void *context) {
    ResponseBuffer *buffer = context;
    if (size != 0 && count > SIZE_MAX / size) return 0;
    size_t bytes = size * count;
    if (bytes > MAX_AI_RESPONSE - buffer->len) { buffer->too_large = 1; return 0; }
    char *next = realloc(buffer->data, buffer->len + bytes + 1);
    if (next == NULL) { buffer->allocation_failed = 1; return 0; }
    buffer->data = next;
    memcpy(buffer->data + buffer->len, data, bytes);
    buffer->len += bytes;
    buffer->data[buffer->len] = '\0';
    return bytes;
}

static int failure(char **out, int code, const char *json) {
    *out = strdup(json);
    return *out != NULL ? code : 500;
}

static int token_valid(const char *token) {
    if (token == NULL) return 0;
    size_t length = strlen(token);
    if (length < 32 || length > 128) return 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)token[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return 0;
    }
    return 1;
}

/* T2-B 粘性路由：同一 user_id 恒定映射到同一 AI 服务实例。
 * 这样该用户的 job/conversation 始终落在同一个 Node 进程内存里，
 * 无需引入 Redis 即可让 N 个 Node 实例横向扩展；
 * 代价是单实例故障会使其分片内的任务不可用（见 T2-0 决策文档 D7）。 */
static const char *pick_base(const AppConfig *cfg, int user_id) {
    int n = cfg->ai_service_instance_count;
    if (n <= 1 || cfg->ai_service_instances[0] == NULL) return cfg->ai_service_url;
    int idx = user_id % n;
    if (idx < 0) idx += n;
    if (idx >= n) idx = 0;
    return cfg->ai_service_instances[idx];
}

int ai_service_request(const AppConfig *cfg, const char *method, const char *path,
                       int user_id, const char *body, char **out_json) {
    if (out_json == NULL) return 500;
    *out_json = NULL;
    const char *base = pick_base(cfg, user_id);
    if (!token_valid(cfg->ai_service_token) || base == NULL) {
        return failure(out_json, 503,
            "{\"error\":\"AI 服务尚未配置\",\"code\":\"AI_SERVICE_UNAVAILABLE\"}");
    }
    char url[2048];
    size_t base_len = strlen(base);
    while (base_len > 0 && base[base_len - 1] == '/') base_len--;
    if (base_len + strlen(path) >= sizeof(url)) {
        return failure(out_json, 503,
            "{\"error\":\"AI 服务配置不正确\",\"code\":\"AI_SERVICE_UNAVAILABLE\"}");
    }
    memcpy(url, base, base_len);
    strcpy(url + base_len, path);
    char authorization[160];
    char owner[64];
    snprintf(authorization, sizeof(authorization), "Authorization: Bearer %s", cfg->ai_service_token);
    snprintf(owner, sizeof(owner), "X-User-Id: %d", user_id);

    int pooled;
    CURL *curl = lease_handle(&pooled);
    if (curl == NULL) {
        __atomic_add_fetch(&g_lease_misses, 1, __ATOMIC_RELAXED);
        return failure(out_json, 503,
            "{\"error\":\"AI 服务繁忙\",\"code\":\"AI_BUSY\"}");
    }
    if (pooled) __atomic_add_fetch(&g_in_flight, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_served, 1, __ATOMIC_RELAXED);
    struct curl_slist *headers = NULL;
    const char *values[] = { authorization, owner, "Content-Type: application/json", "Accept: application/json" };
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        struct curl_slist *next = curl_slist_append(headers, values[i]);
        if (next == NULL) {
            curl_slist_free_all(headers); release_handle(curl, pooled);
            return failure(out_json, 500, "{\"error\":\"服务器内部错误\",\"code\":\"INTERNAL_ERROR\"}");
        }
        headers = next;
    }
    ResponseBuffer response = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, cfg->ai_connect_timeout_ms);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, cfg->ai_request_timeout_ms);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_PROXY, ""); /* 内部请求绕过系统代理，避免服务凭证外泄。 */
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_data);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    if (body != NULL) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    }
    CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    release_handle(curl, pooled);
    curl_slist_free_all(headers);
    if (result != CURLE_OK) {
        free(response.data);
        if (response.allocation_failed) return failure(out_json, 500,
            "{\"error\":\"服务器内部错误\",\"code\":\"INTERNAL_ERROR\"}");
        if (response.too_large) return failure(out_json, 502,
            "{\"error\":\"AI 服务返回内容过长\",\"code\":\"AI_INVALID_RESPONSE\"}");
        const char *reason = result == CURLE_OPERATION_TIMEDOUT ? "request_timeout" :
            (result == CURLE_COULDNT_CONNECT || result == CURLE_COULDNT_RESOLVE_HOST) ? "connect_failed" : "transport_failed";
        /* 只记固定分类和数字，不记录URL、请求头、凭证或供应商响应。 */
        fprintf(stderr, "[ai-client] %s (curl_code=%d)\n", reason, (int)result);
        if (result == CURLE_OPERATION_TIMEDOUT) return failure(out_json, 504,
            "{\"error\":\"AI 服务连接超时\",\"code\":\"AI_SERVICE_TIMEOUT\"}");
        return failure(out_json, 503,
            "{\"error\":\"AI 服务暂时不可用\",\"code\":\"AI_SERVICE_UNAVAILABLE\"}");
    }
    if (status == 401) {
        fprintf(stderr, "[ai-client] internal_auth_failed: Pi returned HTTP 401; check AI_SERVICE_TOKEN on both services\n");
        free(response.data);
        return failure(out_json, 503,
            "{\"error\":\"AI 服务凭证配置不正确\",\"code\":\"AI_SERVICE_UNAVAILABLE\"}");
    }
    cJSON *json = response.data != NULL ? cJSON_ParseWithOpts(response.data, NULL, 1) : NULL;
    int valid = cJSON_IsObject(json) && ((status >= 400 && status <= 599) || status == 200 || status == 202);
    if (valid && status >= 400) {
        valid = cJSON_IsString(cJSON_GetObjectItemCaseSensitive(json, "error")) &&
                cJSON_IsString(cJSON_GetObjectItemCaseSensitive(json, "code"));
    } else if (valid) {
        cJSON *job = cJSON_GetObjectItemCaseSensitive(json, "job_id");
        cJSON *conversation = cJSON_GetObjectItemCaseSensitive(json, "conversation_id");
        cJSON *state = cJSON_GetObjectItemCaseSensitive(json, "status");
        cJSON *question = cJSON_GetObjectItemCaseSensitive(json, "question_id");
        valid = cJSON_IsString(job) && strlen(job->valuestring) == 36 &&
                cJSON_IsString(conversation) && strlen(conversation->valuestring) == 36 &&
                cJSON_IsString(state) && cJSON_IsNumber(question) && question->valuedouble > 0;
        if (valid && strcmp(state->valuestring, "succeeded") == 0) {
            valid = cJSON_IsString(cJSON_GetObjectItemCaseSensitive(json, "reply")) &&
                    cJSON_IsString(cJSON_GetObjectItemCaseSensitive(json, "model")) &&
                    cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(json, "usage"));
        } else if (valid && strcmp(state->valuestring, "failed") == 0) {
            valid = cJSON_IsString(cJSON_GetObjectItemCaseSensitive(json, "error")) &&
                    cJSON_IsString(cJSON_GetObjectItemCaseSensitive(json, "code")) &&
                    cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(json, "http_status"));
        } else if (valid) {
            valid = strcmp(state->valuestring, "queued") == 0 || strcmp(state->valuestring, "running") == 0 ||
                    strcmp(state->valuestring, "cancelled") == 0;
        }
    }
    if (!valid) {
        cJSON_Delete(json); free(response.data);
        return failure(out_json, 502,
            "{\"error\":\"AI 服务返回格式不正确\",\"code\":\"AI_INVALID_RESPONSE\"}");
    }
    cJSON_Delete(json);
    *out_json = response.data;
    return (int)status;
}

void ai_client_stats(AiClientStats *out) {
    if (out == NULL) return;
    out->capacity = __atomic_load_n(&pool_size, __ATOMIC_RELAXED);
    out->in_flight = __atomic_load_n(&g_in_flight, __ATOMIC_RELAXED);
    out->served = __atomic_load_n(&g_served, __ATOMIC_RELAXED);
    out->lease_misses = __atomic_load_n(&g_lease_misses, __ATOMIC_RELAXED);
}
