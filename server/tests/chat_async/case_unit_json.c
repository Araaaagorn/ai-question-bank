#define _XOPEN_SOURCE 700
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include "cJSON.h"

static pthread_barrier_t parsed;
static const char *inputs[] = { "{\"first\":?}", "{\"second\":!}" };

static void *parse_invalid(void *argument) {
    const char *input = argument;
    const char *end = NULL;
    assert(cJSON_ParseWithOpts(input, &end, 1) == NULL);
    pthread_barrier_wait(&parsed);
    assert(cJSON_GetErrorPtr() == end);
    return NULL;
}

int main(void) {
    pthread_t threads[2];
    assert(pthread_barrier_init(&parsed, NULL, 2) == 0);
    for (int i = 0; i < 2; i++)
        assert(pthread_create(&threads[i], NULL, parse_invalid, (void *)inputs[i]) == 0);
    for (int i = 0; i < 2; i++) assert(pthread_join(threads[i], NULL) == 0);
    pthread_barrier_destroy(&parsed);
    puts("PASS: parallel JSON parser error locations remain thread-local");
    return 0;
}
