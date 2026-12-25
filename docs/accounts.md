# 工作包 A · 账号、管理与审计

下列路径省略 /api/v1，JSON 请求，认证方式沿用 Bearer。密码至少八位且含数字和字母。用户对象含 id、username、name、role、status、created_at（Unix 秒，存量未知为 0）。status 为 active 或 disabled。显示名去除首尾空白，允许 1–50 个 Unicode 字符。

## 本人

1. 登录后打开「账号设置」。核对账号、编号和角色，修改显示名。选择书本、幼苗、火箭、星星或猫头鹰，标题旁会立即预览所选头像。
2. 可选填关注学科和个人简介，点击「保存资料」。再次进入页面核对。清空输入框并保存可移除学科或简介，选回「书本」可恢复默认头像。
3. 「修改密码」独立提交。正确输入旧密码和两次新密码后，所有设备均需重新登录。旧密码错误时不会退出当前会话。

### 资料接口

三个角色均可用本人 Bearer 凭据访问 `GET /api/v1/me/profile` 或 `PUT /api/v1/me/profile`。成功返回 200，`user` 对象除上述六个账号字段外，还包括 `avatar`、`subject` 和 `bio`。保存示例可用以下请求体。

```json
{"name":"李同学","avatar":"rocket","subject":"数学","bio":"本学期练习一元一次方程的应用题。"}
```

| 字段 | 允许值 | 缺省行为 |
| --- | --- | --- |
| name | 1–50 个 Unicode 字符，去除前后空白 | 必填，保留旧版仅提交显示名的用法 |
| avatar | 内置头像标识 `books`、`seedling`、`rocket`、`star`、`owl` | 默认 `books`，省略保留现值 |
| subject | 0–50 个字符的单行文本 | 默认空串，省略保留现值 |
| bio | 0–160 个字符的单行文本 | 默认空串，省略保留现值 |

头像只存内置标识，不接受 URL、文件或内联图片。资料只写入本人 `users` 键下的同名字段，和显示名、会话快照及审计事件在同一事务提交。管理员账号列表、用户详情、登录和 `/auth/me` 不返回这三个附加字段。附加资料不写入浏览器的登录缓存。未知字段、非法格式和长度超限返回 400，未登录或凭据失效返回 401。旧账号不需要提前补数据。

### 密码和注册

- PUT /me/password {"old_password":"...","new_password":"...","confirm_password":"..."} → 200 {"status":"ok"}，所有会话失效。旧密码错误 401（INVALID_OLD_PASSWORD），参数问题 400。
- 自助注册仅允许 student。账号禁用后不允许登录。原登录、注册、登出、/auth/me 契约兼容。

## 管理员

- GET /admin/users?role=&status=&keyword=&page=1&page_size=20 → {"users":[...],"total":n,"page":1,"page_size":20}，关键词匹配账号和显示名。
- POST /admin/users {"username":"...","name":"可选","password":"...","confirm_password":"...","role":"..."} → 201 {"user":{...}}。
- GET /admin/users/{id} → {"user":{...}}。
- PATCH /admin/users/{id} 提交 {"status":"disabled"} 或 {"role":"teacher"}，每次只修改一项 → 200 {"user":{...}}。禁止禁用或降级本人。变更立即撤销目标账号旧会话。
- PUT /admin/users/{id}/password {"new_password":"..."} → 200 {"status":"ok"}，旧会话撤销。
- GET /admin/audit-logs?actor_id=&action=&module=&from=&to=&page=1&page_size=20 → {"logs":[...],"total":n,"page":1,"page_size":20}，时间为 Unix 秒闭区间，按时间和 ID 倒序。记录包含 id、actor_id（未知可空）、action、module、target_id、result、created_at、request_id、input_tokens、output_tokens（无用量可空）。筛选为精确匹配，模块 auth、users、questions、exams、exports、ai、teacher_api、ai_access。结果 success 或 failure。
- GET /admin/usage-stats → {"total_calls":n,"teachers":n,"by_day":[{"day":"YYYY-MM-DD","calls":n}],"by_teacher":[{"teacher_id":n,"calls":n}]}：全局 AI 调用统计（详细功能说明书 §7.2），聚合 `teacher_ai_usage` 净扣减（已释放预扣不计，教师本人调用本就不扣学生额度故不计入）。by_day 按 Asia/Shanghai 自然日升序，by_teacher 按调用数降序、同数按 teacher_id 升序；teachers 为有净用量的教师数。仅 admin，非 GET 405。
- 两种列表分页从 1 开始，每页 1–100。选填参数留空时建议省略。错误统一含 error，可附 code。401 未登录，403 无权限，404 不存在，409 重名或账号操作冲突，400 参数错误，500 存储或密码处理失败。

### 冻结、禁用与恢复（SYS-09）

以管理员身份进入「用户管理」，查询目标账号并打开「详情」。选择下列操作并确认，列表和详情会同步显示新状态。冻结和禁用都会立即注销该用户的所有会话。恢复后用户须重新登录，旧令牌不会重新生效。

| 操作 | `PATCH /api/v1/admin/users/{id}` 请求体 | 结果 |
| --- | --- | --- |
| 冻结 24 小时 | `{"freeze_hours":24}` | 仅对已启用的其他账号生效。服务器生成截止时间，浏览器按本地时区显示 |
| 立即解冻或启用账号 | `{"status":"active"}` | 立即恢复，清除到期时间 |
| 禁用账号或改为永久禁用 | `{"status":"disabled"}` | 持续禁用直至管理员手动恢复，原冻结截止时间随即清除 |

冻结期间可用 `status=disabled` 筛选。列表和详情中的 `user` 额外包含 `frozen_until`（Unix 秒）。永久禁用没有此字段。冻结期限固定为 24 小时，其他时长、字符串、指定截止时间或同时提交多个操作均返回 400。冻结自己、重复冻结或将永久禁用直接改为临时冻结返回 409。

服务器将期限保存在账号的 `freeze_until` 键中。登录、管理员查看详情或编辑时检查目标账号，管理员查询列表时检查全部到期账号。到期后自动恢复，缺失或损坏的期限不会触发恢复。部署时保持各实例系统时间同步，无需定时服务。已过期的冻结在下一次上述访问时写回数据库。其他依赖账号状态的服务在此之前仍按禁用处理。

在「审计日志」中筛选模块 `users`，操作 `freeze_24h` 表示管理员冻结，`auto_unfreeze` 表示系统到期恢复（操作者为空），`status` 表示管理员手动更改状态。状态、期限与审计在同一事务中提交。

## 并发和升级

- 前端入口为 `#profile`、`#admin-users`、`#audit-logs`。后两项仅管理员可用。页面只接受在线响应，权限由服务端复核。
- 账号键新建时限 1–50 个字符，无首尾空白。列表按数字 ID 倒序，关键词按字面子串匹配。姓名和账号字段不接收控制字符。账号状态只有 active 与 disabled。
- 密码使用随机盐 Argon2id。每个 C 进程允许 4 次哈希并行计算，单次工作区 19 MiB。计算和排队期间不持有 SQLite 写锁。原有 MHD 线程池和 DB 连接池仍限制在途请求数，持续登录高峰可能造成排队。
- 登录签发前在写事务中重新核对账号及密码版本。跨实例同时迁移旧密码时，后完成者重新验证一次新摘要。登录成功与会话、迁移及审计一起提交。详见 [认证](auth.md)。
- 修改账号时再次校验操作者令牌，状态或角色发生变化、密码更换时按 user_id 删除所有会话。禁用教师或撤销教师角色后，原题仍保留，教师模式禁止使用该账号发起新 AI 任务，详见 [教师 API](teacher-api.md)。
- 旧库首次启动自动建索引和[审计表](audit.md)。部署前备份数据库。升级需协调切换全部实例，旧程序无法验证 Argon2id 且可能在启动时重写预设账号。

## 验证

在仓库根目录执行以下命令。压测只使用本机随机端口、随机生成的演示密码和独立的临时数据库。两个进程共享同一 WAL 数据库。

```bash
make -C server build
bash server/tests/run_tests.sh accounts
node web/tests/test-accounts.cjs
bash server/tests/run_tests.sh audit
python3 -EB scripts/bench_accounts.py --concurrency 64 --requests 5000
python3 -EB scripts/bench_accounts.py --mode login --concurrency 32 --requests 256
```

混合负载等比例请求本人资料、用户列表、用户详情、审计分页和改名，校验写入回显、计数、跨实例会话同步及连接池失败数。登录负载逐次验证密码，校验令牌唯一性、会话与审计总数，以及另一实例对令牌的识别。吞吐与延迟包含客户端连接和 JSON 校验，结果仅代表当前服务器的受控负载。
