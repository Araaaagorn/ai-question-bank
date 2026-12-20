# AI 平台与运维交付

原始基线 main@c2ed017，已集成 main@8ff5a10（导出、批量导入、用量统计）。范围：M1–M5、O1–O2、T3-B。保留 C 业务入口与 Pi 执行服务；账号、题目、稿件和轮次复用 A/Q/R。数据库升级为新增表，不改题库的存储格式。

## 启动与生效

需要 SQLite ≥3.35、Node ≥22.19、Redis ≥6.2、Python ≥3.9，完整测试另需 nginx（本机验证1.24），以及仓库现有 C 依赖。CI 使用 Node 24 与真实临时 Redis。

```sh
make -C ai-service install
make lint build test
```

现有 `AI_TRANSPORT=http` 兼容 T3-A。生产启用本交付的可靠执行路径时，将所有 C 设为 `AI_TRANSPORT=streams`，所有 Pi 配置 `AI_REDIS_URL`，并运行 dispatcher。不得让同一业务流量随机进入两种传输模式。

| 配置 | 读取方 | 含义 |
|---|---|---|
| AI_TRANSPORT=streams | C | 使用数据库任务与 Streams |
| AI_JOB_LIMIT=1024 | C | 全库 queued+running 上限，满时 503 AI_BUSY，不扣次 |
| AI_LEASE_SECONDS=60 | C | 消费租约；Pi 心跳 1.5 秒 |
| AI_PLATFORM_CONFIG_FILE | C | 只读配置 JSON；省略使用内置教学模板和兼容模型目录 |
| AI_MASTER_KEY_ID | C/备份 | 主密钥版本标识，默认 legacy-1；不同于教师配置 version |
| AI_REDIS_URL | Pi/dispatcher | 只在后端环境保存；支持 redis/rediss、ACL 与数据库选择 |
| AI_CONTROL_URLS | Pi/运维 | 多个 C 地址逗号分隔，故障时重试其他实例 |
| AI_REDIS_STREAM / AI_REDIS_GROUP | Pi/dispatcher | 默认 aqb:jobs / pi-workers；同部署保持一致 |
| AI_SERVICE_TOKEN | C/Pi/运维 | 内部凭证，不是用户 token 或模型 Key |
| AI_BUDGET_URL / AI_BUDGET_TOKEN | Pi/dispatcher | B2 预算适配器；仅成本路由需要 |
| AI_ALERT_WEBHOOK_URL / AI_ALERT_WEBHOOK_TOKEN | monitor | 告警接收器及其独立认证 |
| AI_MONITOR_STATE_DB | monitor | 全部 C 掉线时的本地告警持久状态 |

平台配置示例为 `deploy/ai-platform.example.json`，实例清单为 `deploy/ai-instances.example.json`。示例采用远端审核，未启动审核供应商时拒绝提交，不能为了演示把审核故障解释为通过。测试使用明确的本地规则或模拟供应商。

```sh
redis-server deploy/redis-ai.conf
python3 scripts/ai_dispatcher.py
python3 scripts/ai_monitor.py --instances deploy/ai-instances.example.json
```

上述进程分别使用已注入的环境运行；C/Pi 启动沿用原来的 systemd 模板。新增 dispatcher、monitor、backup service/timer 位于 `deploy/systemd/`。服务文件中的 `/opt`、`/etc`、用户和数据目录须按部署填写。模板不会被本地测试自动安装或启用。

## M1/M2/M3 配置边界

M1 采用任务允许的**环境配置只读方案**。管理员读取配置，HTTP 不写平台供应商、默认模板或平台凭证。修改 JSON 必须递增 version，并在维护窗口重启全部 C 实例；修改凭证环境须重启对应 Pi。禁止 JSON 内联 api_key/password/token/secret，只允许 key_env/token_env 环境变量名称。不同供应商凭证保存在各自环境变量中。

教师 Key 仍由 `teacher_ai_credentials` 加密保存，每位教师一个。模型参数另外保存于 `ai_settings`，避免修改温度时必须重新提交 Key。温度 0–2，最大输出 32–8192；供应商实际支持范围仍须在配置中选定兼容模型。

优先级：全局默认 → 题型规则 → 教师规则 → 教师参数 → 题目参数。模型不存在、供应商停用或模板不存在时明确拒绝。教师或题目任一关闭都会阻止新任务；下级启用不能绕过教师关闭。题目写权限在写事务中按真实 teacher_id 复核；管理员可管理题目覆盖，不能管理教师 Key。

教师凭证只可发给该教师明确配置的 provider（缺省 deepseek）；题型/平台规则不能把教师 Key 转发到另一提供方。平台模式可按规则选择 provider，并通过其 key_env 读取独立凭证；该变量缺失时失败，不使用别的 Key。当前提供方需兼容 OpenAI chat-completions；不承诺原生 Anthropic 等不同协议。

可信模板以 template_id 引用平台目录；模板文本由 C 解析后传给 Pi，学生不能提交系统模板。Pi 每次实际请求使用 parameters 中的模型、温度、输出上限、端点和模板，禁止 SDK 默默使用另一套参数。任务保存配置版本快照，正在执行的任务不受后续参数修改影响。凭据停用、轮换或教师状态变化会在领取前再次验证；已开始的调用不能撤回。

成本路由配置示例：

```json
{"routing":{"cost_models":[
  {"provider":"deepseek","model":"deepseek-flash","maximum_amount":100}
]}}
```

只有没有教师/题目显式模型时才启用成本选模，候选限制在选定提供方及其模型白名单内。`maximum_amount` 是 B2 约定的整数预算单位上界，不能拿次数或浮点金额代替。成本路由要求 streams；兼容 HTTP 模式返回 AI_COST_ROUTING_REQUIRES_STREAMS。

Pi 在调用模型前读取 B2 可用预算，然后按 maximum_amount 排序选择并原子预留。并发预留不足时尝试其他合格候选；无预算或 B2 不可用时任务失败且退回学生次数，不调用模型。C 已保存任务用于追溯，安全审核失败和关闭 AI 则完全不创建任务。

### B2 对接契约

由 B 包提供以下受认证的服务，本文实现客户端、持久化补偿和模拟供应商验收，不接管 B 的金额账本和用量报表。

| POST 路径 | 输入 | 成功响应 |
|---|---|---|
| /available | teacher_id、user_id | available：非负安全整数 |
| /reserve | request_id、teacher_id、user_id、provider、model、maximum_amount、config_version | reservation_id |
| /finalize | request_id、reservation_id、teacher_id、outcome、input_tokens、output_tokens | finalized:true |

reserve 必须原子执行、以 request_id 幂等，余额不足返回 409；相同 request_id 不得产生第二笔预留，重复调用应返回相同模型的预留。finalize 同样幂等，允许按 request_id 查找空 reservation_id，处理“预留成功但响应丢失”。outcome 是 succeeded/release/unknown；unknown 保留待对账状态，不能假装零消耗。计价、实际金额、预留过期策略和人工对账归 B2。dispatcher 持续重试终态结算，结算成功才标记 finalized。

## M5 安全审核与 R 对接

本地规则模式：`safety.mode=rules`，block_terms/flag_terms 按配置匹配；空规则仅适用于显式信任的开发环境，不提供语义安全保证。生产可用 remote 模式连接独立安全服务。它不是解题 Agent 的自评，也不改变教师的内容质量审核职责。

远端审核 POST 配置的 safety.url，请求 `{text,scope}`，scope 为 chat/submission，响应 `{decision:"pass"|"flag"|"block"}`；token_env 是 C 读取的独立环境凭据。超时、非 200、无效结果一律不可用，返回 503。只允许 HTTPS 或本机 HTTP，禁用跳转和环境代理。

聊天：检查 message 和 student_answer，通过后才能建解答任务和扣学生次数。flag/block 返回 422 CONTENT_FLAGGED/CONTENT_BLOCKED；不建任务、不扣次。独立安全供应商本身的成本不属于学生解答次数。

投稿：检查完整的合并稿件。block 返回 422，不保存新稿；flag 在同一 R 事务内保存本轮 moderation_reviews 和内容摘要/策略版本，并阻止自动或人工发布。管理员通过后仍由教师审核；管理员驳回会将对应当前轮稿件设为 rejected。重提增加 attempt，旧轮结果不影响新轮。审核意见和模型原文不进入脱敏事件；复核结果写入 ai_security_events，可由 C5 按递增 id 消费，最终投递和通知归 C5。

## M4 查重

教师策略 off/warn/forbid，缺省 off。先使用规范化内容的 3-gram 相似度，再组合知识点和答案特征；阈值 0.8，最多返回 20 个候选。改题排除原题本身。

可选 `duplicate_search:{url,token_env}` 接语义服务：POST `{query,candidates:[{question_id,content}]}`，返回 `{matches:[{question_id,score}]}`。发送前通过 Q1 当前生效题读取器过滤；返回后再次限定同一候选集合，供应商不能增加不可见题号。当前 Q1 生效题对所有登录角色可见，pending/rejected 稿件不作为候选。未来 Q1 若收紧读权限，必须将候选源替换为它提供的权限读取器。配置了语义服务而不可用时返回 503，不静默略过。

forbid 返回 409 DUPLICATE_BLOCKED；warn 返回 409 DUPLICATE_WARNING，包含 candidates 和一次性 confirmation。确认绑定完整题目字段、操作者、教师、目标题目及轮次，有效 5 分钟；修改任一绑定内容需重新检查。确认令牌在成功保存稿件的同一事务消费，重复使用被拒绝。这里只写确认令牌时不会创建稿件或扣 AI 次数。前端投稿页已接入“查看候选后确认继续”。

## T3-B 可靠性与已知边界

SQLite 是业务任务和上下文的唯一事实来源，Redis 是可重建的投递通道。任务、学生预扣、会话锁、待发送记录和提交审计同一事务提交，任何失败整体回滚。数据库绝不保存解密后的 API Key，Stream 仅包含 job_id。

POST 返回 C 生成的稳定 job_id；同一用户使用相同 Idempotency-Key 和相同请求可重取原任务，不重复扣次。同一键的不同请求返回 409。前端轮询/取消路径不变，任意 C 可查询；任意 Pi 可从 C 获取持久化完整工具上下文。

dispatcher 在 XADD 成功后标记已投递，queued 长时间未领取会重新发布，因此 Redis 数据丢失仍能从数据库重建。重复消息由数据库状态和随机租约围栏拒绝。Pi 完成后先提交回复、完整上下文、额度处理与审计，再 XACK；commit 响应丢失可幂等重试。

未开始调用模型的租约过期任务可重派，最多 3 次；超过上限失败并退次。调用模型前先记录 provider_started；之后崩溃或失联会进入 AI_RESULT_UNKNOWN 和失败队列，不自动重跑，不保证外部供应商“恰好一次”。取消开始前的任务退次，开始后的取消保留次数，心跳失败会中止本地 Agent。已知明确的 B2 拒绝发生在 provider_started 之前，会退次。

完整上下文仅在成功结果事务中更新；失败/取消不写入推理历史。会话维持每条线性对话最多 12 次成功追问、C 与 Pi 统一以序列化 JSON 的 UTF-8 字节计量，历史预算1MiB；达到预算后拒绝继续。此交付未把个人分支的讨论树合并进团队主线；这里持久化的是主线线性 Agent 上下文。

当前 C 实例共享同机 SQLite；不把 SQLite 放 NFS，不宣称跨机数据库高可用。Redis 单机 AOF 每秒刷盘可能丢失最近投递，但 queued 可补发；已发出模型调用的结果仍存在上述不确定边界。Streams 不是全系统分布式事务。

## O2 监控与告警

`GET /api/v1/admin/health-stats` 仅 admin，未登录 401、其他角色 403。汇总实例存活、各实例队列/运行数、全局任务数、近 24 小时调用量、成功/失败量、平均延迟、错误率与失败队列。前端 `#ai-admin` 自动每 5 秒刷新。

24 小时按任务 created_at 取窗口，调用量为已接受的持久化 job 数；取消包含在调用量中，错误率分母为 succeeded+failed，不把轮询/健康检查当模型调用。延迟为接收到终态的端到端秒级采样毫秒值，包含排队；不冒充模型供应商精确延迟。终态由 worker 主动持久化，不依赖浏览器轮询。多 C 查询同一组任务，禁止求和重复计算。

HTTP 兼容模式页面明确标注“仅统计持久化队列任务”，不将旧进程内任务伪装成完整统计。完整监控验收以 streams 模式为准。C/Pi 原有健康检查保留，不等于管理员监控接口。

默认规则：实例离线、队列≥32、至少20个已完成任务且错误率≥20%或平均延迟≥30000ms。可通过对应 AI_ALERT_* 环境变量调整。采集超过30秒标记失联，可设 AI_MONITOR_STALE_SECONDS。

告警以 fingerprint 保存状态，只在异常和恢复转换时产生通知；重启不会清空去重状态。接收器须按 event_id/Idempotency-Key 幂等，成功返回 200 JSON。通知失败会重试；网络响应丢失时不能保证物理 HTTP 请求只发一次，但不会产生两个业务事件。全部 C 离线时，monitor 使用本地 SQLite 持久队列通知 control:unavailable；恢复时发 resolved。

服务 Key、用户 token、题目正文、模型回复不出现在指标和告警中。monitor 本地状态和告警接收端的可用性也需运维保障。

## O1 备份与恢复

流程及演练见 [ai-recovery-drill.md](ai-recovery-drill.md)。在线备份使用 SQLite backup API 固定 WAL 读快照，记录快照数据库 schema cookie、源 schema cookie、代码修订、配置版本、主密钥 ID、非敏感运行配置、文件 SHA-256 和 HMAC 清单。SQLite 的备份目标 schema cookie 可能和源不同，因此分别记录。

数据库包包含敏感业务数据，权限目录0700/文件0600。主密钥、内部服务 token、Redis/B2/审核凭据及告警凭据都不进包；运维分渠道托管并在恢复时重新注入。禁止覆盖主密钥冒充轮换。本任务增加版本标识与校验，不实现在线主密钥重加密轮换。

只恢复到不存在或已存在的空目录。先校验版本、主密钥证明、清单 HMAC、文件校验值、数据库完整性、外键和全部教师凭证解密；成功后才发布目录。失败不覆盖目标业务库。恢复副本使旧登录会话失效，需重新登录；queued 任务重新投递，已调用模型的 running 任务标为 AI_RECOVERY_REQUIRED，等待对账，不重跑模型。恢复不会自动启动生产服务。

定时备份 wrapper 和 timer 已提供；异地复制/备份介质保留期限由运维策略设置。monitor 本地降级告警库可停 monitor 后单独备份，或丢弃后依靠稳定 event_id 接收端去重；不把跨库恢复称为同一时刻的分布式快照。

## 验收入口

```sh
make lint build test
python3 -EB server/tests/ai_platform/check_platform.py
```

新增验收使用临时 WAL 库、随机凭据、真实临时 Redis、双 C/Pi、本地 B2/语义/审核/告警接收器。包括跨实例上下文、C/Redis 重启、租约接管、已发送不重跑、幂等扣次、参数实际发给模拟模型、审核503、复核旧轮、查重一次性确认、预算不足不调用模型、最终结算、告警去重恢复和在线备份恢复。

前端接口档案为 [ai-platform-api.md](ai-platform-api.md)，机器契约为 [ai-platform-openapi.json](ai-platform-openapi.json)。不提交或运行真实 API Key，不调用收费模型完成自动测试。

## PR #56 审查修订

- 教师API事务入口显式拆分：独立调用先取g_teacher_txn_lock再BEGIN；队列已持有独占连接和写事务时只调用teacher_api_resolve_in_transaction/teacher_api_refund_in_transaction，两者不取全局互斥锁、不提交或回滚调用者事务。不能在持有SQLite写锁时调用独立入口。
- 公共GET任务查询使用只读快照，不再扫描/处理全库过期任务；dispatcher的queue/outbox负责过期租约维护，budget-outbox也是只读快照。租约过期后heartbeat/start/complete不能重新激活，即使维护扫描尚未运行。
- C/Pi历史预算统一1MiB UTF-8字节，保留12轮上限。完整工具消息不截断；提交和完成使用同一预算。生成后超出预算返回明确CONVERSATION_LIMIT并保留原成功历史，不把持久化400误当完成，也不盲重跑模型。公开请求64KiB和可信完成接口2MiB限制不变。
- nginx站点显式拒绝/internal及/internal/前缀，包括带静态扩展、URI编码或重复斜杠的路径。只将nginx端口暴露到公网；C/Pi控制端口应限制在本机/受信内网。后端内部token校验继续保留。
- CI的checkout/setup-node使用v6（Action运行时Node24），业务测试的Node版本沿用原设置。CI额外安装nginx，真实代理回归检查公开API仍可用且内部请求没有抵达上游。
