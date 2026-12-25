#include <assert.h>
#include <curl/curl.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>

#include "chat_executor.h"

/* Fail one creation at a time, including the reconciler after the I/O thread. */
static int fail_at, creations, joins;

int __real_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
int __real_pthread_join(pthread_t, void **);

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*fn)(void *), void *arg) {
    if (++creations == fail_at) return EAGAIN;
    return __real_pthread_create(thread, attr, fn, arg);
}

int __wrap_pthread_join(pthread_t thread, void **result) {
    int rc = __real_pthread_join(thread, result);
    if (rc == 0) ++joins;
    return rc;
}

int route_chat_rejected(int status, const char *response) {
    (void)status;
    (void)response;
    assert(0 && "startup must not dispatch any requests");
    return 0;
}

int main(void) {
    AppConfig cfg = { .ai_proxy_workers = 2, .ai_proxy_concurrency = 2 };
    assert(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    for (fail_at = 1; fail_at <= cfg.ai_proxy_workers + 2; ++fail_at) {
        creations = joins = 0;
        assert(chat_executor_start(&cfg) == NULL);
        assert(creations == fail_at && joins == fail_at - 1);
    }
    curl_global_cleanup();
    puts("PASS executor startup rollback joins all created threads");
    return 0;
}
