#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <curl/curl.h>
#include "ai_transfer.h"
#include "ai_client.h"

typedef struct {
    CURL *handle;
    int busy;
} CurlSlot;

static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static CurlSlot *pool;
static unsigned int pool_size;
static unsigned int async_capacity;
static unsigned int in_flight;
static unsigned long served;
static unsigned long lease_misses;

void ai_client_async_capacity(unsigned int capacity) {
    __atomic_store_n(&async_capacity, capacity, __ATOMIC_RELAXED);
}

void ai_client_transfer_started(void) {
    __atomic_add_fetch(&in_flight, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&served, 1, __ATOMIC_RELAXED);
}

void ai_client_transfer_finished(void) {
    __atomic_sub_fetch(&in_flight, 1, __ATOMIC_RELAXED);
}

void ai_client_rejected(void) {
    __atomic_add_fetch(&lease_misses, 1, __ATOMIC_RELAXED);
}

void ai_client_stats(AiClientStats *out) {
    if (!out) return;
    out->capacity = __atomic_load_n(&pool_size, __ATOMIC_RELAXED) +
                    __atomic_load_n(&async_capacity, __ATOMIC_RELAXED);
    out->in_flight = __atomic_load_n(&in_flight, __ATOMIC_RELAXED);
    out->served = __atomic_load_n(&served, __ATOMIC_RELAXED);
    out->lease_misses = __atomic_load_n(&lease_misses, __ATOMIC_RELAXED);
}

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

int ai_service_request(const AppConfig *cfg, const char *method, const char *path,
                       int user_id, const char *body, char **out_json) {
    if (!out_json) return 500;
    *out_json = NULL;
    int pooled;
    CURL *easy = lease_handle(&pooled);
    if (!easy) {
        ai_client_rejected();
        *out_json = strdup("{\"error\":\"AI 服务繁忙\",\"code\":\"AI_BUSY\"}");
        return *out_json ? 503 : 500;
    }
    AiTransfer *transfer;
    int status = ai_transfer_create(easy, cfg, method, path, user_id, body,
                                    cfg->ai_request_timeout_ms, &transfer, out_json);
    if (!status) {
        ai_client_transfer_started();
        status = ai_transfer_finish(transfer, curl_easy_perform(easy), out_json);
        ai_transfer_destroy(transfer);
        ai_client_transfer_finished();
    }
    release_handle(easy, pooled);
    return status;
}
