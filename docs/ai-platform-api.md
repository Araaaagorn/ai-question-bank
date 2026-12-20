# AI 平台接口档案（前端）

基线与边界见 [ai-platform-delivery.md](ai-platform-delivery.md)。接口统一 `/api/v1`，JSON、用户 Bearer token；响应 `Cache-Control: no-store`。前端不接触模型 Key、内部服务 token、Redis 或 B2。所有 AI 归属从后端题目的 teacher_id 解析。

## 教师默认参数

`GET /teacher/ai-config` 返回教师本人保存的覆盖字段及 version，未保存为 `{}`。

`PUT /teacher/ai-config` 完整替换参数覆盖，省略字段表示继承，`{}` 清除全部覆盖。只有 teacher 可以读写本人默认值，不能带 teacher_id、owner_id、api_key 或任意 URL。

```json
{"model":"deepseek-flash","provider":"deepseek","temperature":0.3,"max_tokens":2048,"template_id":"teaching","enabled":true}
```

| 字段 | 约束 |
|---|---|
| model/provider/template_id | 1–128 字符的受限标识；provider/template 必须在平台目录存在 |
| temperature | 0–2 的有限数值 |
| max_tokens | 32–8192 整数 |
| enabled | 布尔值，false 阻止该教师新解答 |

这里与 `/teacher/ai-api` 分开：后者仍管理单个加密 Key、凭据绑定模型及启停。保存温度、输出限制不需要重新输入 Key。题目不能绕过停用凭据或教师关闭。未知模型保存后在调用时返回 AI_MODEL_UNAVAILABLE，不回退其他 Key。

## 题目覆盖

`GET/PUT /questions/{id}/ai-config`，字段和完整替换语义同上，仅归属教师及管理员。跨教师 403，不存在的生效题 404；学生不能修改。enabled=false 为本题关闭 AI。

覆盖优先级为题目 > 教师 > 全局/路由默认。version 是对应设置的版本，不是题目编辑 version，也不是教师 Key version 或主密钥 ID。

页面入口已接入 `#ai-settings`，输入题号读取/修改本题，留空读取/修改教师默认值。空白字段继承，0 温度须保留为数值0。

## 查重策略及确认

`GET /teacher/duplicate-policy` → `{"mode":"off"}`。

`PUT /teacher/duplicate-policy` → `{"mode":"off"|"warn"|"forbid"}`，仅本人教师。投稿和重提沿用 R 接口，错误响应扩展结构如下。

```json
{
  "code":"DUPLICATE_WARNING",
  "error":"发现相似题目，请确认后继续",
  "safety":{
    "decision":"pass",
    "candidates":[{"question_id":12,"content":"有权查看的题目内容","score":0.95}],
    "confirmation":"UUID"
  }
}
```

状态409。展示候选后，用户明确同意时用**完全相同的稿件**重新提交，增加 duplicate_confirmation。重提仍携带原 attempt。令牌5分钟、一次性、绑定用户和内容；修改题目、答案、知识点、教师、目标题目或轮次后须重新获取。候选不是解题结果，不能因此扣学生 AI 次数。

forbid 返回409 DUPLICATE_BLOCKED，没有可确认继续的路径；过期、错内容或重复令牌返回409 DUPLICATE_CONFIRMATION_INVALID。查重服务不可用503。候选不包含 pending/rejected 私有稿件。投稿页已接入确认弹窗；API 错误的结构位于 error.details。

## 内容安全与管理员复核

聊天 flag/block 返回422 CONTENT_FLAGGED/CONTENT_BLOCKED，无 job_id、不扣次数。审核服务故障503 MODERATION_UNAVAILABLE，前端应保留输入并允许稍后重试，不能降级为通过。

投稿 flag：正常保存，201/200 响应中的 submission.moderation_status=pending；显示等待内容安全复核。block：422，不创建本轮。完整投稿字段和轮次仍按 [submissions.md](submissions.md)。

仅 admin 可访问以下接口，教师和学生均403：

| 方法/路径 | 响应或请求 |
|---|---|
| GET /admin/moderation-reviews | reviews，按 id 倒序，最多100条，包含历史轮次 |
| GET /admin/moderation-reviews/{id} | reviews数组含该条，另外含 content 完整稿件快照；不存在404 |
| POST /admin/moderation-reviews/{id}/resolve | `{action:"approve"|"reject",attempt:2,comment:"复核意见"}` |

列表字段 id、submission_id、attempt、status、auto_result、created_at、reviewer_id、comment。status=pending/approved/rejected。时间Unix秒。

必须发送展示时的 attempt，轮次/状态过期409 MODERATION_CONFLICT。approve只解除安全门槛，稿件仍pending等待教师；reject将当前稿件变为rejected。不能把“安全复核通过”显示成“题目已经入库”。新增页面为 `#ai-admin`。

## 平台只读配置

`GET /admin/platform-config`，仅admin，返回version、defaults、providers、templates、routing、storage=environment_read_only、activation=restart_all_instances。不返回完整Key，key_env只是环境变量名称。写请求405 CONFIG_READ_ONLY。

供应商及模板由运维修改配置、递增version并重启全部实例。前端不提供编辑平台密钥的假按钮；教师自己的Key仍在原教师配置页管理。

## 监控

`GET /admin/health-stats`，仅admin。未登录401，其余角色403。

```json
{
  "now":1797480000,
  "transport":"streams",
  "config_version":"platform-1",
  "statistics_scope":"durable_jobs",
  "ai":{
    "calls_24h":32,"succeeded_24h":28,"failed_24h":2,
    "queued_24h":1,"running_24h":1,"queued":1,"running":1,
    "latency_avg_ms_24h":2500,"error_rate_24h":0.0667,
    "input_tokens_24h":2000,"output_tokens_24h":1000,"dead_letters":0
  },
  "instances":[{"instance":"pi-a","service":"pi","alive":true,"queued":0,"running":1,"uptime_s":80,"seen_at":1797480000,"boot_id":"UUID"}],
  "alerts":[{"fingerprint":"c-a:queue","active":true,"generation":2,"changed_at":1797480000}]
}
```

calls_24h为已接受解答任务数，包含取消；错误率=failed/(succeeded+failed)。延迟包含排队，不包含浏览器轮询间隔。queued/running为全库当前值，**不能对各 C 再求和**。queued_24h/running_24h只覆盖过去24小时创建的任务，页面队列展示用无后缀字段。

页面每5秒刷新，离开页面停止。实例数据过期也显示离线。HTTP兼容模式 statistics_scope明确说明旧内存任务不包含在统计中，不能显示为全量运营报表。教师/学生业务用量报表归B，本接口只做运维指标。

## 聊天兼容与幂等

沿用 [pi-chat-api.md](pi-chat-api.md) 的 POST /chat、GET/DELETE /chat/{job_id} 及 queued/running/succeeded/failed/cancelled。

streams下建议每次用户点击发送生成UUID v4作为 `Idempotency-Key`，网络重试沿用该值；用户再次主动发送须换新值。相同键和请求返回原job_id，键相同内容不同409 IDEMPOTENCY_CONFLICT，非法键400。字段、题目归属、权限、审核仍由后端验证。

PiChatClient.sendPiChat支持可选idempotencyKey；浏览器提供安全随机源时会自动生成。POST网络失败的异常携带idempotencyKey，调用方可使用该值恢复同一提交；不要在自动重试时生成新值。无随机源时不伪造弱随机值，由后端生成任务标识。

结果和上下文不再依赖固定Pi，刷新后可以通过job_id取回。对话仍为主线线性 conversation_id，成功历史可跨Pi恢复；这不等同于个人分支的共享讨论树已合入。

额外错误：AI_BUSY(503)、AI_DISABLED(403)、AI_MODEL_UNAVAILABLE/AI_PROVIDER_CREDENTIAL_MISMATCH(503)、AI_RESULT_UNKNOWN/AI_RECOVERY_REQUIRED(任务failed)。任务结果未知时提示用户核实后决定是否重新提问，不自动重复发模型请求。

成本路由失败作为已接受任务的failed返回AI_BUDGET_UNAVAILABLE或AI_BUDGET_EXCEEDED，未开始模型调用会退次数；前端不自行重试预算或换平台Key。安全审核或AI关闭是在提交阶段拒绝，不会出现job_id。

## 服务边界

浏览器只能调用 /api/v1。/internal/v1/queue、/internal/v1/ops 需要独立内部服务 token，由Pi、dispatcher、monitor使用；前端不连接Redis，不接触这些凭据。Node仅通过消费组执行，C管理身份、所有权、配置、额度、任务与上下文持久化。

## 与主线导入、用量统计的集成

已验证main@8ff5a10：批量导入的生效题沿用teacher_id取得教师API，教师参数同样生效；GET /teacher/ai-usage与GET /admin/usage-stats沿用主线只读聚合，Streams预扣及退次后的净次数同步可见。管理员health-stats是运维指标，两种统计不互相替代。主线批量导出入口及页面保持可用。

## 审查修订：轮询与上下文预算

GET /chat/{job_id}为只读查询；任务接管由dispatcher维护推进。C/Pi以序列化历史JSON的UTF-8字节统一限制为1MiB，最多12次成功提问，完整工具消息不截断。超过上下文预算返回CONVERSATION_LIMIT，请新建对话；这与公开HTTP请求64KiB上限不同。大于64KiB但小于历史预算的对话仍可跨实例继续。

公网nginx拒绝/internal/路径；浏览器继续只使用/api/v1，不得绕过代理调用控制端口。
