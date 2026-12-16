#ifndef AIQB_AUDIT_H
#define AIQB_AUDIT_H

#include <stddef.h>
#include <microhttpd.h>
#include <sqlite3.h>

/* 先初始化 ai_access 和 teacher_api。所有函数复用当前独占连接。
 * 写入返回 0 表示成功（含重复回执），-1 表示失败。 */
int audit_init(sqlite3 *db);
/* module、action 由服务端指定。仅接收十进制对象 ID 或 NULL。 */
int audit_record(sqlite3 *db, int actor_id, const char *module, const char *action,
                 const char *target_id, int http_status);
/* 仅从 Pi 公共回执提取任务 UUID、状态和用量。提交被拒时可传 NULL。 */
int audit_chat(sqlite3 *db, int actor_id, const char *method, int http_status,
               const char *response_json);
/* 路由已核实管理员身份，查询仅使用当前请求的只读快照。 */
enum MHD_Result audit_handle_list(struct MHD_Connection *conn, sqlite3 *db);

#endif
