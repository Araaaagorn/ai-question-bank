#ifndef AIQB_HTTP_SERVER_H
#define AIQB_HTTP_SERVER_H

#include "config.h"

/* 启动 HTTP 服务（libmicrohttpd）。阻塞运行，收到 SIGINT/SIGTERM 后优雅退出。
 * 返回 0 正常退出；-1 启动失败。 */
int http_server_start(const AppConfig *cfg);

/* 服务已运行秒数（/health 的 uptime_s）；未启动返回 0。 */
long http_server_uptime_seconds(void);

#endif /* AIQB_HTTP_SERVER_H */
