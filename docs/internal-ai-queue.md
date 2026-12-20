# T3-B 内部控制协议

仅可信 Pi/dispatcher/monitor 使用，浏览器不得持有内部 token。C 的 `/internal/v1/queue/*`、`/internal/v1/ops/*` 使用 `Authorization: Bearer AI_SERVICE_TOKEN`。默认只在同机网络通信；跨机需HTTPS和独立数据库部署决策。Node不能直接打开C数据库。

## Dispatcher

所有方法 POST、JSON。事务提交前不会对外暴露成功。

| 路径（省略/internal/v1/queue） | 输入 | 输出 |
|---|---|---|
| /outbox | {} | jobs：待投递job_id数组，最多100；同时扫描过期租约 |
| /published | job_id | ok:true；必须在XADD确认后调用 |
| /budget-outbox | {} | reservations数组：终态未结算的request_id、reservation_id、teacher_id、outcome、input_tokens、output_tokens |
| /budget-finalized | job_id | ok:true；B2明确finalized后调用 |

outbox至少投递一次；未领取queued记录10秒后可重发。Stream只含job_id，禁止API Key、会话令牌、用户消息或完整题目。broker状态不是业务事实来源，不能靠XACK判定学生已扣次或模型已经完成。

## Pi Worker

| 路径（省略/internal/v1/queue） | 输入 | 输出 |
|---|---|---|
| /claim | job_id | job_id、lease、request、history、rounds；或discard:true及稳定code |
| /heartbeat | job_id、lease | ok:true；失去租约或取消409 LEASE_LOST |
| /budget-reserved | job_id、lease、reservation | ok:true；仅provider_started前绑定 |
| /start | job_id、lease | 在真正调用模型前持久标记已发送边界 |
| /complete | job_id、lease、status、result、history | ok:true；保存结果/完整工具历史/审计后提交 |

claim只接受queued，运行中/终态重复消息409；收到该拒绝的重复Stream消息可以ACK。取到过期凭据时，服务会在事务内失败任务并安全退次，然后返回discard:true，worker应ACK而不调用模型。

request沿用Pi内部Submission，并扩展parameters（温度、max_tokens、provider/model/base_url、可信模板及配置版本）。execution只在claim的可信HTTP响应短暂解密，含teacher_id/version/api_key/model；不写任务JSON、不进Stream、日志、prompt或公开view。platform模式execution省略，按对应提供方key_env在Pi环境读取。

history是完整AgentMessage数组，含成对的工具调用和结果。rounds仅成功轮次递增，hint_level=min(3,rounds+1)。失败、取消不更新历史。worker执行预算适配及参数校验后先/start，再调用Agent。

成功complete输入：

```json
{"job_id":"UUID","lease":"UUID","status":"succeeded",
 "result":{"reply":"讲解","model":"model-id","usage":{"input_tokens":10,"output_tokens":20,"model_calls":1,"tool_calls":0}},
 "history":[]}
```

失败complete输入status=failed及code；只接受固定白名单错误码，不反射供应商报错。lease不匹配或运行中的租约过期409；相同lease重复提交终态幂等返回200，不修改已成功/取消的状态。取消者只使用用户接口，不能伪造lease。

未开始模型的过期租约最多重派3次；已/start但无法获知结果进入failed/AI_RESULT_UNKNOWN和ai_dead_letters。该语义优先避免重复收费，不是“模型恰好一次”。B2由request_id幂等预留/结算，unknown不能按release自动退真实消耗。

## Monitor

| 路径（省略/internal/v1/ops） | 方法 | 输入/输出 |
|---|---|---|
| /summary | GET | 共享持久任务统计，不含用户内容 |
| /samples | POST | instance、service(c/pi)、alive、queued、running、uptime_s、boot_id |
| /notifications | POST | {} → notifications数组；每条event_id/fingerprint/state/created_at/lease |
| /notified | POST | event_id、lease；接收器确认成功后记录delivered |

计数必须非负。通知领取租约10秒，超时重投同一event_id；本地接收器和生产Webhook均须幂等。不要使用响应中的lease作为外部用户身份。事件只含固定规则与实例标识。

## 事务、维护与容量约定

队列业务函数持有调用方的独占数据库连接和BEGIN IMMEDIATE时，仅调用teacher_api_*_in_transaction；不得等待独立教师API的全局互斥锁，也不得由这些嵌套函数提交/回滚外层事务。独立教师API调用保留兼容共享连接测试的“互斥锁→SQLite事务”顺序。

过期任务扫描仅在dispatcher调用queue/outbox时执行。公共GET和budget-outbox使用只读事务；heartbeat/start/complete按lease_until独立拒绝过期租约，不依赖先执行扫描。

上下文预算为1MiB的序列化JSON UTF-8字节，C提交、C完成、Pi内存会话和worker输出预检使用相同值。历史达到预算或成功轮数达到12时须新开对话。超过预算的完成不会覆盖已有历史；worker返回CONVERSATION_LIMIT终态，避免未入库结果被当作成功。
