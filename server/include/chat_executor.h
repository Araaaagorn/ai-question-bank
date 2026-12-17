#ifndef AIQB_CHAT_EXECUTOR_H
#define AIQB_CHAT_EXECUTOR_H
#include "routes.h"

typedef struct ChatExecutor ChatExecutor;
typedef struct ChatTask ChatTask;

ChatExecutor *chat_executor_start(const AppConfig *cfg);
/* Reserve before authorization/quota work. NULL means bounded backpressure.
 * The caller owns one reference through request_completed. */
ChatTask *chat_task_reserve(ChatExecutor *executor);
/* Transfers ownership of request.payload. Publish after suspending connection. */
void chat_task_submit(ChatTask *task, ChatProxyRequest *request,
                      struct MHD_Connection *connection);
/* A completed response stays valid until chat_task_release. */
int chat_task_response(ChatTask *task, unsigned int *status, const char **json);
/* Only thread-per-connection debug mode waits here; polling workers suspend. */
void chat_task_wait(ChatTask *task, unsigned int *status, const char **json);
void chat_task_release(ChatTask *task);
/* Stop intake, cancel network work, finalize quotas, resume every suspended
 * connection and join threads BEFORE MHD_stop_daemon. Free AFTER it. */
void chat_executor_stop(ChatExecutor *executor);
void chat_executor_free(ChatExecutor *executor);
#endif
