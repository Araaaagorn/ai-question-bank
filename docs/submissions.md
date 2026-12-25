# 学生投稿与教师审核（工作包 R）

对应 TEA-09、STU-08。业务流程见[详细功能说明书 §5.4 和 §6.3](详细功能说明书.md)，题型和字段校验沿用[题目接口](questions.md)。本页记录实现采用的权限、策略、兼容和并发规则。所有路径均带 `/api/v1` 前缀，使用登录后的 Bearer token。

## 入口与权限

- 学生在题库中投稿新题，或从题目卡片选择“建议修改”。“我的投稿”列出本人投稿、当前轮次、审核意见与入库题链接。驳回后重提时可核对当前原题。
- 教师在审核队列按状态与学生 ID 筛选，查看快照与建议、填写审核意见、直接通过或修改后通过。教师只能处理公共稿和定向给自己的稿件，不能自审。管理员可查询全部投稿，不能代审或改策略。
- 公共新题始终人工审核，通过后归审核教师。定向新题使用有效目标教师的策略，自动发布时 `reviewer_id` 为 null，归属目标教师。系统检查 `users` 中唯一的用户 ID、角色和状态，兼容旧库无状态字段的活跃账号。停用、角色变化或归属不明确均不能自动发布。
- 改题固定原教师，不能通过客户端更换。对历史管理员持有的演示题，仅允许公共人工审核并保留原归属。新题不得自动分配给管理员。[教师 API](teacher-api.md) 继续使用生效题的 `teacher_id` 解析资格。
- 教师策略仅影响向该教师提交和重提的稿件。公共稿不受某个教师个人开关影响。策略调整不会自动发布已有待审稿件。

## 查重与内容复核

1. 教师在「AI 参数与查重」选择投稿查重策略并保存。默认关闭。选「提醒后可确认」允许学生查看相似题后决定是否继续，选「禁止重复」则只能修改稿件。教师在「审核 → 我的投稿设置」单独控制接收投稿和是否需要手动审核。
2. 学生在「投稿」选择目标教师，或从题库中选择「建议修改」。提交时先检查完整稿件的内容安全，再查重。修改建议会排除原题本身。页面显示可见候选的题号、题干和相似度，可在新标签页查看原题。出现提醒时，点击「确认继续投稿」才会提交当前版本。修改内容、返回编辑或确认过期后需要重新提交并查重。被禁止的重复稿件没有继续提交入口。
3. 内容检查直接拦截时不保存本次提交。需要复核时，学生在「我的投稿」查看状态，管理员在「AI 运维与复核 → 内容安全复核」点击「查看本轮内容」，核实题号和轮次，填写意见后通过或驳回。复核通过后仍需教师在审核详情点「刷新复核状态」并人工审核，即使教师已关闭手动审核。需要修改已复核的内容时请先驳回，让学生重提并重新检查。
4. 被驳回的学生可点「修改并重提」。修改原题时，页面加载最新版本并保留上轮建议，便于对照。提交后轮次加一，重新应用教师当前策略。未标记复核且教师允许自动通过时，直接显示入库题目链接。

查重可选用[本机文本向量服务](duplicate-search.md)来识别中英文同义词和公式写法。内容安全规则和可选的远程检查服务见 [AI 平台交付说明](ai-platform-delivery.md)。本地空规则不会主动标记稿件。需要在隔离演示环境验证复核时，可在现有 `AI_PLATFORM_CONFIG_FILE` 指向的配置中，将 `safety.mode` 设为 `rules` 并向 `safety.flag_terms` 添加测试词，重启测试服务，再提交含该词的独立新题。

## HTTP 契约

| 方法和路径 | 说明 |
| --- | --- |
| GET `/submission-teachers` | 学生读取 `teachers` 数组，每项含 id、username、display_name、allow_submission、require_review。已关闭的教师可见但不可选。 |
| GET / PUT `/teacher/submission-policy` | 仅教师。两个布尔字段 `allow_submission`、`require_review`，默认均为 true，PUT 须同时提供。 |
| GET / PUT `/teacher/duplicate-policy` | 仅教师。请求字段 `mode` 可为 `off`、`warn` 或 `forbid`。 |
| POST `/submissions` | 学生提交完整题目。新题可带 target_teacher_id，省略或 null 进公共队列。改题带 target_question_id，可携带 base_question_version。201 返回 submission。 |
| GET `/submissions` | 返回 submissions、total、page、page_size，按 id 降序。页码从 1 开始，默认 20 条，最多 100 条。可筛选 status、student_id，学生始终限定本人。 |
| GET `/submissions/{id}` | 返回 submission。改题详情含 base_question 原题快照。跨学生、非目标教师和已撤回稿件返回 404。 |
| PUT `/submissions/{id}` | 本人仅可修改 rejected，至少一个题目字段。合并后重新校验完整题目、核对策略和版本，轮次 +1，清空旧审核人和意见。禁止改目标和审核字段。 |
| DELETE `/submissions/{id}?attempt=1&status=pending` | 本人撤回 pending 或 rejected，200 后详情 404。页面带上轮次和预期状态，避免旧页面删除刚收到的驳回意见。已通过不能撤回。 |
| POST `/submissions/{id}/review` | 教师传 action、attempt、comment。approve 可带 question 对象，在同一事务中修改并通过。reject 必填驳回原因。意见最多 1000 字。 |

审核、重提和撤回可传当前 `attempt`，过期返回 409。学生提交时不能指定审核结果、归属、复核状态或发布题号。列表与详情均包含题目字段、student_id、target_teacher_id、target_question_id、base_question_version、attempt、status、moderation_status、reviewer_id、review_comment、owner_teacher_id、approved_question_id、created_at、updated_at 和兼容用的 legacy_question_id。时间为 Unix 秒。审核通过后删除生效题不会删除历史结论。

### 请求示例

学生先向已开放的教师 2 投稿。使用真实教师列表中的 ID。

```http
POST /api/v1/submissions
Content-Type: application/json

{"target_teacher_id":2,"content":"1 + 1 等于多少？","type":"short_answer","options":[],"answer":"2","analysis":"相加","knowledge_points":["加法"]}
```

若需要人工审核，返回 201，响应关键字段如下。

```json
{"submission":{"id":101,"status":"pending","attempt":1,"target_teacher_id":2,"approved_question_id":null}}
```

教师可以修改解析后通过。成功返回 200，`submission.status` 为 approved，并含生效题号 `approved_question_id`。自动发布时学生提交的 201 响应直接带上述结果。

```http
POST /api/v1/submissions/101/review
Content-Type: application/json

{"action":"approve","attempt":1,"comment":"补充了解析","question":{"analysis":"在 1 的基础上再加 1，得到 2。"}}
```

若教师选择 `{"action":"reject","attempt":1,"comment":"请补充推导"}`，学生可用 `PUT /api/v1/submissions/101` 提交 `{"analysis":"补充推导内容","attempt":1}`，返回第 2 轮的处理结果。

改题前读取 `GET /api/v1/questions/6?include_version=1`。假设当前版本为 3，向投稿接口提交完整题目并附 `"target_question_id":6,"base_question_version":3`。每份建议保存独立快照。审核时若题目已被删除返回 404，若已更新返回 409，旧建议不会写回。

### 错误与处理

错误体含 `error` 和 `code`。旧题目协议保留原来的 `error` 字段。

| HTTP | code | 下一步 |
| --- | --- | --- |
| 400 | INVALID_REQUEST | 检查类型、必填项、审核动作和意见 |
| 403 | SUBMISSION_CLOSED / FORBIDDEN | 目标关闭或当前角色无权操作 |
| 404 | QUESTION_NOT_FOUND / SUBMISSION_NOT_FOUND | 原题删除或稿件不可见 |
| 409 | INVALID_TARGET_TEACHER | 重新查询可用教师 |
| 409 | SUBMISSION_NOT_EDITABLE / SUBMISSION_ALREADY_REVIEWED | 刷新状态和轮次，禁止盲目重试 |
| 409 | SUBMISSION_VERSION_CONFLICT | 核对原题，驳回后基于最新版本重提 |
| 409 | MODERATION_PENDING | 等待本轮复核。已复核的内容如需修改，须驳回重提 |
| 409 | DUPLICATE_WARNING | 核对 `safety.candidates`，同意后在原请求补充 `duplicate_confirmation`，值为 `safety.confirmation`。凭据仅限本次内容，5 分钟有效，成功保存时消耗一次 |
| 409 | DUPLICATE_BLOCKED / DUPLICATE_CONFIRMATION_INVALID | 前者需修改稿件，后者需重新提交并查重 |
| 422 | CONTENT_BLOCKED | 内容未通过检查，修改后再试 |
| 503 | MODERATION_UNAVAILABLE / DUPLICATE_UNAVAILABLE | 安全检查或查重服务不可用，不保存本次提交 |
| 500 / 503 | SUBMISSION_STORE_FAILED / STORE_BUSY | 事务失败或写锁等待超时，刷新后重试 |

## 事务和对接边界

每个请求沿用连接池独占连接。列表及统计共用读快照。写请求使用 `BEGIN IMMEDIATE`，拿到写锁后复查会话、权限和状态。校验本轮复核、分配题号、更新 qdata、条件更新稿件、插入结果事件和提交都在同一连接完成。失败回滚，自动通过不暴露临时 pending 状态。普通编辑和审核共用写题函数。旧题缺 version 按 1 读取，普通编辑和建议通过均递增。教师普通编辑页带 version，旧客户端不传时保留原有部分更新语义。

- **Q1** 使用真实 qdata 和 counters，提交时保存原题快照，发布前在写锁内比对版本。后续扩展须沿用当前连接，避免嵌套开启事务。
- **A2** 直接读取现有 users 表的 role 和 status。未合入的禁用流程由测试库注入 disabled 模拟。
- **M4/M5** 由 `ai_submission_check` 检查完整稿件。查重提醒只保存一次性确认凭据，未创建投稿。首次提交和重提均由 `ai_submission_mark` 在同一事务为被标记的稿件写入 `moderation_reviews(target_type='submission',target_id,attempt,status)`。接口不信任客户端复核结论。pending 禁止人工及自动发布。复核驳回会在同一事务将稿件置为 rejected 并记录原因。
- **A3/C5** 业务审核结果写入 `submission_events`，每份稿件每轮至多一条。下游提交后按递增 id 消费，按 submission_id、attempt 幂等处理。当前提供可持久读取的事件，审计归档及通知投递由对应模块接入。

## 兼容、升级与回退

旧学生 `POST /questions` 预留题号，旧 `/questions/{id}/review` 和新审核使用同一状态机。旧题目列表的 pending/rejected 仅投影有旧题号的稿件。旧教师 PUT 待审稿递增轮次，不能改已经关联复核的内容。旧题目 DELETE 保留教师和管理员的清理能力。学生撤回必须使用投稿接口。

1. 升级前停止旧版本写入，使用 SQLite 在线备份接口或 `.backup` 保存完整库，并验证 `PRAGMA integrity_check`。不要让旧版和新版实例混写。
2. 首个实例启动时建表和索引，对齐 qdata 计数器。按 submitted_by 迁移旧待审、驳回及有 reviewed_by 的通过记录。旧通过题不重写，不补发历史事件。未通过的兼容稿迁移后由 submissions 保存，旧题号仍可访问。核对数量、归属、抽样详情后启动其余实例。
3. 回退前停止全部实例，另存当前库，核对备份后的新增写入。旧版本不能直接读取新增投稿表。需要回退时在维护窗口恢复升级前的完整备份并使用匹配版本启动，单独核对和补录备份后的写入。不要仅删除新表或只复制运行中的主库文件。

## 验证

在仓库根目录执行，双实例回归和压测使用随机端口、随机测试凭据和临时 WAL 数据库。

```sh
make build
make lint
make test
node web/tests/test-question-review.cjs
python3 -EB server/tests/questions/check_submissions.py
python3 -EB scripts/bench_submissions.py --concurrency 64 --requests 5000
```

回归涵盖旧库重启、权限、审核意见、撤回及重提竞争、版本冲突、复核轮次、自动发布、写题与事件故障回滚。压测先跨进程竞争同一稿件，再循环执行投稿、查队列、审核、本人详情和生效题详情。应仅一次竞审成功，其余为 409。混合请求应全部成功，两实例核账一致且连接池无获取失败。
