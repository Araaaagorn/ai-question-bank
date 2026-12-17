#ifndef AIQB_AI_TRANSFER_H
#define AIQB_AI_TRANSFER_H
#include <curl/curl.h>
#include "config.h"

typedef struct AiTransfer AiTransfer;
/* Caller exclusively owns easy and body until destroy. Returns 0 on success,
 * otherwise an HTTP error with malloc-owned JSON. Destroy after removing easy
 * from its multi handle, before freeing body or reusing the handle. */
int ai_transfer_create(CURL *easy, const AppConfig *cfg, const char *method,
                       const char *path, int user_id, const char *body,
                       long remaining_ms, AiTransfer **out, char **out_json);
int ai_transfer_finish(AiTransfer *transfer, CURLcode result, char **out_json);
void ai_transfer_destroy(AiTransfer *transfer);
#endif
