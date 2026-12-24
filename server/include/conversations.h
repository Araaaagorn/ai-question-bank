#ifndef AIQB_CONVERSATIONS_H
#define AIQB_CONVERSATIONS_H

#include <sqlite3.h>
#include "cJSON.h"
#include "config.h"

/* 对话节点与通知（C2/C3/C4/C5）。
 *
 * 节点表是 Pi 内存 Conversation 的持久化投影：一条消息一个节点，
 * 用户提问与助手回复成对出现，根节点是用户首问。Pi 的 messages 仍是
 * 参与模型推理的上下文，两者在任务成功后同步；失败/取消只保留 user 节点。
 * 所有入口都要求调用方传入当前请求独占的连接（T1-A 契约）。 */

int conversations_init(sqlite3 *db);

typedef struct {
    const char *conversation_id;   /* Pi 返回的会话 UUID */
    const char *job_id;            /* Pi 返回的任务 UUID */
    int user_id;                   /* 会话所有者 */
    int question_id;
    sqlite3_int64 parent_node_id;  /* 0 = 线性续接（接到最后一条 assistant） */
    const char *message;           /* user 节点内容 */
    const char *mode;              /* Pi 选定的教学模式，随首问持久化 */
} ConversationTurn;

/* POST /chat 返回 202 之后调用。按 (conversation_id, job_id, role) 幂等：
 * 网络重试或重复回执不会产生第二个 user 节点。返回 0 成功（含重复）。 */
int conversation_begin(sqlite3 *db, const ConversationTurn *turn);

/* 任务终态回执。更新 user 节点状态；status=succeeded 且 reply 非空时
 * 幂等补写 assistant 节点，其余状态不产生助手节点。返回 0 成功。 */
int conversation_settle(sqlite3 *db, const char *job_id, const char *status, const char *reply);

/* 后台对账用：Pi 已过期（404）时把长期 pending 的 user 节点标为 failed，
 * 避免节点树永远停在"等待回复"。不生成助手节点。 */
int conversation_expire(sqlite3 *db, const char *job_id);

/* GET /conversations/{id}/nodes：平铺 nodes + edges。
 * 跨用户/不存在一律 *status=404（不泄露存在性）。调用者负责 cJSON_Delete。 */
cJSON *conversation_tree(sqlite3 *db, int user_id, const char *conversation_id, int *status);

/* Fork 起点校验并返回"根到父节点"的成功消息路径（数组，可能为空）。
 * 跨用户/跨题/跨会话一律 *status=404；路径过长 *status=409。 */
cJSON *conversation_history(sqlite3 *db, int user_id, const char *conversation_id,
                            int question_id, sqlite3_int64 node_id, int *status);

/* PUT /conversation-nodes/{id}：仅本人、仅 assistant 节点可标记推荐。 */
int conversation_recommend(sqlite3 *db, int user_id, sqlite3_int64 node_id, int value, int *status);

/* 通知：按 (user_id, dedupe_key) 去重，重复投递保持未读状态不变。 */
int notifications_create(sqlite3 *db, int user_id, const char *type, const char *dedupe_key,
                         const char *title, const char *content, const char *link);

/* 列表：items + unread（未读总数，不受 unread_only 影响）。 */
cJSON *notifications_list(sqlite3 *db, int user_id, int unread_only, int limit, int *status);

/* 已读：input 为 {"ids":[...]} 或 {"all":true}，最多 100 条。 */
int notifications_mark(sqlite3 *db, int user_id, const cJSON *input, int *updated, int *status);

/* GET /me/quota：本人各教师剩余额度与重置时间（复用 teacher_ai_usage）。 */
cJSON *me_quota(sqlite3 *db, int user_id, const AppConfig *cfg, int *status);

/* GET /me/activity：本人提问历史与投稿，不返回他人数据。 */
cJSON *me_activity(sqlite3 *db, int user_id, int limit, int *status);

#endif /* AIQB_CONVERSATIONS_H */
