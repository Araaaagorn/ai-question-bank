# 用户认证模块文档

> 个人资料与用户管理见 [账号接口](accounts.md)，审计见 [管理员审计](audit.md)。
> 本文档对应工作包 A 和 T2 共享会话实现。

---

## 1. 概述

本模块实现基于 Token 的用户认证系统，包括：

- **注册**（用户名/密码校验 + 密码强度检查 + 创建用户 + 自动登录）
- **登录**（密码校验 + 创建 Session）
- **登出**（销毁 Session）
- **当前用户信息查询**（Token 校验）
- **预设 Demo 账号**（三角色：admin / teacher / student）

客户端使用 **Bearer Token**（`Authorization: Bearer <token>`）。服务端在 SQLite 的 `sessions` 表保存会话，多个 C 实例共享同一数据库。用户资料保存于 `users` 命名空间。

---

## 2. API 接口

### 2.1 注册

```
POST /api/v1/auth/register
Content-Type: application/json

{"username": "newuser", "password": "mypass123", "confirm_password": "mypass123", "role": "student"}
```

**参数说明：**

| 字段 | 必填 | 说明 |
|------|------|------|
| `username` | 是 | 新建用户名限 1–50 个字符，不允许首尾空白 |
| `password` | 是 | 密码（≥8 位，必须同时包含字母和数字） |
| `confirm_password` | 是 | 确认密码，必须与 password 一致 |
| `role` | 否 | 仅支持 `student`（默认）；`teacher`/`admin` 账号由管理员创建 |

> **角色策略**：自助注册仅允许 `student`（默认）；`teacher`/`admin` 账号统一由管理员通过 [`POST /api/v1/admin/users`](#25-管理员创建账号) 创建，防止未登录用户自选高权限角色造成垂直越权。

**成功响应（201 Created）：**

```json
{
  "token": "a1b2c3d4e5f6...64位十六进制",
  "user": {
    "id": 4,
    "username": "newuser",
    "name": "newuser",
    "role": "student"
  }
}
```

注册成功后自动创建 Session 并返回 token，客户端可直接进入已登录状态。

**失败响应：**

| 状态码 | 说明 |
| --- | --- |
| 400 | 请求体为空 / JSON 解析失败 / 缺少必填字段 / 用户名不能为空 |
| 400 | 两次密码不一致 |
| 400 | 密码不符合强度要求（≥8 位 + 字母 + 数字） |
| 400 | 角色无效（自助注册仅支持学生角色） |
| 409 | 用户名已存在 |
| 500 | 服务器内部错误（创建用户失败 / 创建会话失败） |

### 2.2 登录

```
POST /api/v1/auth/login
Content-Type: application/json

{"username": "admin", "password": "admin123"}
```

**成功响应（200）：**

```json
{
  "token": "a1b2c3d4e5f6...64位十六进制",
  "user": {
    "id": 1,
    "username": "admin",
    "name": "系统管理员",
    "role": "admin"
  }
}
```

**失败响应：**

| 状态码 | 说明 |
| --- | --- |
| 400 | 请求体为空 / JSON 解析失败 / 缺少 username 或 password |
| 401 | 用户名或密码错误（不区分是用户不存在还是密码错误，防枚举） |
| 500 | 查询用户信息失败 / 创建会话失败（OOM 等） |

### 2.3 登出

```
POST /api/v1/auth/logout
Authorization: Bearer <token>
```

**成功响应（200）：** `{"status":"ok"}`

说明：无论 token 是否有效，均返回 200。只删除当前令牌对应的 SQLite 会话。

### 2.4 当前用户信息

```
GET /api/v1/auth/me
Authorization: Bearer <token>
```

**成功响应（200）：**

```json
{
  "user": {
    "id": 1,
    "name": "系统管理员",
    "role": "admin"
  }
}
```

**失败响应：**

| 状态码 | 说明 |
| --- | --- |
| 401 | 未登录或 token 已过期 |

### 2.5 管理员创建账号

```
POST /api/v1/admin/users
Authorization: Bearer <admin-token>
Content-Type: application/json

{"username": "newteacher", "password": "mypass123", "confirm_password": "mypass123", "role": "teacher"}
```

`name` 可选，默认与用户名相同。仅 `admin` 可调用，用于创建 `teacher` / `admin` / `student` 账号。管理员代他人创建，不自动登录、不返回 token。

**成功响应（201 Created）：**

```json
{
  "user": {
    "id": 5,
    "username": "newteacher",
    "name": "newteacher",
    "role": "teacher"
  }
}
```

**失败响应：**

| 状态码 | 说明 |
| --- | --- |
| 400 | 请求体为空 / JSON 非法 / 缺少字段 / 用户名空 / 两次密码不一致 / 密码强度不足 / role 无效 |
| 401 | 未登录或 token 已过期 |
| 403 | 非 admin 调用 |
| 409 | 用户名已存在 |
| 500 | 服务器内部错误 |

---

## 3. Session 管理

### 3.1 凭证与失效

- 使用 OpenSSL `RAND_bytes` 生成 32 个随机字节，编码为 64 位十六进制字符串。随机源失败时不签发会话。
- 有效期默认 24 小时，可通过 `SESSION_TTL_HOURS` 配置。过期命中时标记失效，启动及每创建 16 次会话清理一次。
- 登出删除当前令牌。禁用、角色变动、改密和管理员重置密码与删除目标账号全部会话在同一写事务提交。恢复账号须重新登录。修改姓名在同一事务更新会话快照。
- 校验使用令牌主键与用户 ID 部分索引，要求未过期、账号有效、ID 唯一且当前角色匹配。所有实例在提交后的下一次校验看到相同结果。已通过鉴权的在途请求不做强制中断。

---

## 4. Demo 账号

以下预设仅用于开发演示。`db_seed_users()` 只补齐缺失的账号，不覆盖已有密码、状态、姓名或角色。生产环境须在首次初始化前配置独立强密码或禁用这些账号。

| 用户名 | 角色 | 默认密码 | 姓名 |
| --- | --- | --- | --- |
| `admin` | admin | admin123 | 系统管理员 |
| `teacher` | teacher | teacher123 | 张老师 |
| `student` | student | student123 | 李同学 |

以下环境变量仅在首次初始化时生效。已有账号请通过改密或管理员重置来更新。

```
DEMO_ADMIN_PW=admin123
DEMO_TEACHER_PW=teacher123
DEMO_STUDENT_PW=student123
```

### 4.1 密码哈希

新增和更换密码使用 Argon2id，每个密码生成 16 字节随机盐，参数 m=19456 KiB、t=2、p=1，输出 32 字节摘要，保存完整 PHC 字符串。依赖 OpenSSL 和 libargon2.so.1，Ubuntu 可通过 `scripts/install_env.sh` 安装。

只在验证旧账号时兼容原有固定盐 SHA-256。错误密码返回 401。旧密码正确时先生成新编码，计算失败返回 500。写库前重新核对原值和有效身份，避免重置后签发旧凭证。单条升级写入失败时，回滚保存点并确认旧值未变才允许本次登录，下次重试。事务、审计或会话创建失败时整体回滚。

---

## 5. 数据存储

### 5.1 存储方案

用户数据不再使用独立 `users` 表，而是通过 **kv_store** 目录式存储层持久化：

| 层级 | 值 | 说明 |
|------|-----|------|
| namespace | `users` | 所有用户数据所在的命名空间 |
| key | `<username>` | 以用户名作为主键 |
| value_name / value | `id` / `"1"` | 用户 ID（自增） |
| | `username` / `"admin"` | 用户名 |
| | `name` / `"系统管理员"` | 显示名称 |
| | `role` / `"admin"` | 角色 |
| | `password_hash` | Argon2id 编码，旧摘要在登录时升级 |
| | `status` | active / disabled，旧数据缺省为 active |
| | `created_at` | Unix 秒，旧数据未知为 0 |

底层映射为同名 SQLite 表 `users`（由 kv_store 自动创建），无需手动管理 schema。详见 `docs/kvstore.md`。

### 5.2 用户查询与操作函数

| 函数 | 签名 | 说明 |
| --- | --- | --- |
| `db_query_user_by_username` | `char *(sqlite3 *db, const char *username)` | 通过 kv_store 查询用户完整信息（id/username/name/role），返回 JSON 字符串 |
| `db_query_password_hash` | `char *(sqlite3 *db, const char *username)` | 通过 kv_store 查询密码哈希，用于登录校验 |
| `db_create_user` | `int(sqlite3 *db, const char *username, const char *password_hash, const char *role)` | 创建新用户；role 为 NULL 时默认 `student`；返回 0 成功 / 1 用户名已存在 / -1 错误 |
| `db_seed_users` | `int(sqlite3 *db)` | 写入 demo 三账号（仅在 `db_init` + `kv_init` 之后调用） |

每个请求从连接池借用独占连接，业务操作在同一连接上完成。建号通过 `BEGIN IMMEDIATE` 串行判重、调用 `id_next` 取号并插入所有字段。空库演示账号按顺序分配 ID 1、2、3。实际取号以数据库计数器为准。

---

## 6. 测试

### 6.1 测试用例

| 文件 | 用例说明 |
| --- | --- |
| `server/tests/auth/case_1.sh` | 三个预设账号登录成功（admin/teacher/student） |
| `server/tests/auth/case_2.sh` | 登录失败场景（错误密码 / 不存在用户 / 缺少字段） |
| `server/tests/auth/case_3.sh` | 当前用户信息（有效 token / 无 token / 无效 token） |
| `server/tests/auth/case_4.sh` | 登出（登出返回 200 / 登出后 token 失效） |
| `server/tests/auth/case_5.sh` | 注册：student 成功、teacher/admin 被拒（400） |
| `server/tests/auth/case_6.sh` | 注册校验失败（密码过短/纯字母/纯数字/不一致/缺字段/用户名重复/无效 role/空用户名，共 10 条） |
| `server/tests/auth/case_7.sh` | 注册后自动登录（`/me` 验证 → 登出 → token 失效） |
| `server/tests/auth/case_8.sh` | 注册后二次登录验证（错误密码 / 不存在用户 / `/me` 访问） |
| `server/tests/auth/case_9.sh` | 管理员创建账号（admin 建 teacher/student、非 admin 403、未登录 401、非法 role 400、重复 409） |

### 6.2 运行测试

```bash
# 全部测试
make -C server test

# 仅认证测试
bash server/tests/run_tests.sh auth
```

测试框架（`server/tests/run_tests.sh`）自动管理服务生命周期（启动 → 运行测试 → 关闭）。

---

## 7. 代码结构

- `server/src/account_routes.c` 解析注册、登录、个人中心和用户管理请求。自助注册只接受学生角色，附加的 AI 权限字段不生效。
- `server/src/accounts.c` 处理账号事务、权限复核与白名单字段查询，`password.c` 处理密码验证和升级。
- `server/src/auth.c`、`session_store.c` 管理会话。`account_identity.h` 提供会话与教师资格共用的有效身份条件。
- `server/src/audit.c` 记录、迁移和分页查询事件。现有题目、试卷和 Pi 调用接入点在 `routes.c`。
- [账号专项测试与并发验证](accounts.md#验证) 使用两个临时实例，不访问部署数据库和外部模型。
