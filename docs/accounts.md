# 工作包 A · 账号、管理与审计

下列路径省略 /api/v1，JSON 请求，认证方式沿用 Bearer。密码至少八位且含数字和字母。用户对象含 id、username、name、role、status、created_at（Unix 秒，存量未知为 0）。status 为 active 或 disabled。显示名去除首尾空白，允许 1–50 个 Unicode 字符。

## 本人

- GET /me/profile → 200 {"user":{...}}
- PUT /me/profile {"name":"..."} → 200 {"user":{...}}，同步所有会话。
- PUT /me/password {"old_password":"...","new_password":"...","confirm_password":"..."} → 200 {"status":"ok"}，所有会话失效。旧密码错误 401（INVALID_OLD_PASSWORD），参数问题 400。
- 自助注册仅允许 student。账号禁用后不允许登录。原登录、注册、登出、/auth/me 契约兼容。

## 管理员

- GET /admin/users?role=&status=&keyword=&page=1&page_size=20 → {"users":[...],"total":n,"page":1,"page_size":20}，关键词匹配账号和显示名。
- POST /admin/users {"username":"...","name":"可选","password":"...","confirm_password":"...","role":"..."} → 201 {"user":{...}}。
- GET /admin/users/{id} → {"user":{...}}。
- PATCH /admin/users/{id} 提交 {"status":"disabled"} 或 {"role":"teacher"}，每次只修改一项 → 200 {"user":{...}}。禁止禁用或降级本人。变更立即撤销目标账号旧会话。
- PUT /admin/users/{id}/password {"new_password":"..."} → 200 {"status":"ok"}，旧会话撤销。
- GET /admin/audit-logs?actor_id=&action=&module=&from=&to=&page=1&page_size=20 → {"logs":[...],"total":n,"page":1,"page_size":20}，时间为 Unix 秒闭区间，按时间和 ID 倒序。记录包含 id、actor_id（未知可空）、action、module、target_id、result、created_at、request_id、input_tokens、output_tokens（无用量可空）。筛选为精确匹配，模块 auth、users、questions、exams、ai、teacher_api、ai_access。结果 success 或 failure。
- GET /admin/usage-stats → {"total_calls":n,"teachers":n,"by_day":[{"day":"YYYY-MM-DD","calls":n}],"by_teacher":[{"teacher_id":n,"calls":n}]}：全局 AI 调用统计（详细功能说明书 §7.2），聚合 `teacher_ai_usage` 净扣减（已释放预扣不计，教师本人调用本就不扣学生额度故不计入）。by_day 按 Asia/Shanghai 自然日升序，by_teacher 按调用数降序、同数按 teacher_id 升序；teachers 为有净用量的教师数。仅 admin，非 GET 405。
- 两种列表分页从 1 开始，每页 1–100。选填参数留空时建议省略。错误统一含 error，可附 code。401 未登录，403 无权限，404 不存在，409 重名或管理员操作自身冲突，400 参数错误，500 存储或密码处理失败。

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
bash server/tests/run_tests.sh audit
python3 -EB scripts/bench_accounts.py --concurrency 64 --requests 5000
python3 -EB scripts/bench_accounts.py --mode login --concurrency 32 --requests 256
```

混合负载等比例请求本人资料、用户列表、用户详情、审计分页和改名，校验写入回显、计数、跨实例会话同步及连接池失败数。登录负载逐次验证密码，校验令牌唯一性、会话与审计总数，以及另一实例对令牌的识别。吞吐与延迟包含客户端连接和 JSON 校验，结果仅代表当前服务器的受控负载。
