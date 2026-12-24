# 管理员审计日志

## 查询

管理员持 Bearer 令牌访问 `GET /api/v1/admin/audit-logs`。未登录返回 401，其他角色返回 403。接口不提供写入、修改或删除审计记录的入口。

| 参数 | 约束 |
| --- | --- |
| `actor_id` | 正整数，精确匹配已识别账号 |
| `module` | `auth`、`users`、`questions`、`exams`、`exports`、`ai`、`teacher_api`、`ai_access` 之一 |
| `action` | 1–64 位动作名，精确匹配，使用小写字母、数字和下划线 |
| `from`、`to` | Unix 秒，0–253402300799，包含两个端点，允许只提供一端 |
| `page`、`page_size` | 默认 1、20。页码为正整数，每页 1–100 条 |

例如 `GET /api/v1/admin/audit-logs?module=ai&action=succeeded&actor_id=3&page_size=10` 返回

```json
{
  "logs": [{
    "id": 42,
    "actor_id": 3,
    "module": "ai",
    "action": "succeeded",
    "target_id": "11111111-1111-4111-8111-111111111111",
    "result": "success",
    "created_at": 1793330000,
    "request_id": "11111111-1111-4111-8111-111111111111",
    "input_tokens": 120,
    "output_tokens": 26
  }],
  "total": 1,
  "page": 1,
  "page_size": 10
}
```

筛选条件取交集。每次请求的总数和明细使用同一 SQLite 只读快照，按 `created_at DESC, id DESC` 排序。超出末页时保留总数，返回空数组。不同请求使用各自的快照，浏览实时日志时新记录可能使后续页移位。非法参数返回 400，查询失败返回 500。

## 事件来源

| 模块 | 动作 | 对象 |
| --- | --- | --- |
| auth | login | 账号 ID，未知时为空 |
| users | register、create、profile、change_password、reset_password、role、status | 被修改的账号 ID |
| questions | create、update、delete、review | 题目 ID |
| exams | create、update、delete、status、set_questions、append_question、remove_question、export_policy | 试卷 ID |
| exports | create、retry | 批量导出作业，`target_id` 为空 |

在「审计日志」中选「批量导出」，或请求 `GET /api/v1/admin/audit-logs?module=exports&action=create`。创建、重试各记录请求是否受理，文件是否生成成功需查看作业详情。轮询和下载不写此类事件。试卷导出策略的修改仍按 `module=exams&action=export_policy` 查询。修复前写入失败的批量导出事件不会自动补录。

账号变更与成功事件在同一事务提交。题卷和 Pi 的响应由同一请求线程采集，写审计失败时服务端记录错误，不会重放或撤销已经完成的业务写入。


- 业务层将账号 ID、固定模块和动作名、数字对象 ID 或空值、HTTP 状态交给 `audit_record`。未知操作者记为 `null`。2xx 对应 `success`，其余为 `failure`。服务端为每次业务请求生成 128 位随机标识。独立请求即使操作相同也各自保留。
- Pi 任务由 `audit_chat` 采集。提交成功的动作是 `submit`，对象为任务 UUID，请求标识为 `submit:<job_id>`。拒绝提交时记录一次失败，使用随机标识。排队、运行中的轮询不写库。收到首次终态回执时以任务 UUID 作为唯一请求标识，动作取 `succeeded`、`failed`、`cancelled`，后两种结果为失败。查询错误不能证明任务失败。只有回执中有效的非负整数用量会入库，未提供时为 `null`，与 0 区分。客户端未查询终态且未取消时，C 服务只持有提交记录。详见 [Pi 接口](pi-chat-api.md)。
- [教师配置](teacher-api.md) 的 `teacher_ai_audit` 保留教师 ID、动作和时间，请求标识为 `teacher_api:<id>`。[运维授权](ai-access.md) 的 `ai_access_audit` 将用户 ID 记为对象，操作员属于操作系统账号，平台 `actor_id` 留空，请求标识为 `ai_access:<id>`。两张旧表仅含成功操作。旧表自由文本、操作员、账号名、凭证及理由不复制到统一表。

统一表不接收请求体、原始 URL、口令、哈希、会话令牌、密钥、模型回复和错误详情。查询仅返回示例中的字段。

## 启动和回退

`audit_init` 在两个旧表初始化后执行。首次启动在同一事务中建立 `audit_logs`、索引、旧表增量触发器并补录历史。后续启动检查触发器，跳过已完成的历史扫描。旧表新增记录在原事务同步，原事务回滚也会撤销同步。请求标识唯一约束保证多实例重试幂等。普通写入复用当前请求独占连接，终态先按唯一索引检查，已记录的任务无需获取写锁。

升级前备份 SQLite 数据库。初始化失败时事务回滚。旧版服务可继续使用保留的旧表，回退时保留统一表与触发器能继续收集两类旧审计。按需从完整备份恢复时，先停止所有写入实例和运维脚本，按同一时间点恢复整个数据库，避免部分表与审计记录错位。

存储层测试可运行 `bash server/tests/run_tests.sh audit`。HTTP 筛选与鉴权契约见 [账号和管理接口](accounts.md)。
