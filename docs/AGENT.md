# AGENT.md — AI Agent 项目手册


> **当前默认 AI 路由模式为 `teacher`（教师自管 API）**：教师登录后管理自己的 `/api/v1/teacher/ai-api`；学生调用按题目归属教师的配置校验并扣减日额度（默认每学生/每教师/上海自然日 20 次），不叠加旧 `platform` CLI 授权、也不回退平台 Key。接口与配额规则见 [teacher-api.md](teacher-api.md)、[pi-chat-api.md](pi-chat-api.md)（1.3）与 [ai-access.md](ai-access.md)。


> 维护者：戴儒骋、卢恒毅
> 用途：AI Agent 在本项目中生成/修改代码时的唯一权威参考。  
> 更新频率：项目结构、构建命令或编码规范变更时同步更新。

---

## 1. 项目概述

**AI+题库智能教学平台** 是一个面向教育场景的多教师、多学生、多租户智能题库与试卷管理系统。

- 教师维护题库/试卷并配置 AI 解答
- 学生提交题目、查看 AI 解答、在分支对话树中追问
- 管理员负责用户管理、全局 API、审计与运维

功能规格详见 [`AI题库项目整体预期功能说明书.md`](AI题库项目整体预期功能说明书.md)。

---

## 2. 技术栈

| 模块 | 技术 | 说明 |
|------|------|------|
| 后端 | **C11** · libmicrohttpd · SQLite3 · libcurl · cJSON | HTTP 服务 + 存储 + AI 代理（API Key 不出后端） |
| 存储层 | db.c（SQL 关系表）+ **kv_store**（目录式 KV） | 当前 users/qdata/edata 走 KV；namespace 实际映射同名表（users/qdata/edata），旧文档的 kv_ 前缀不适用于现实现。AI 授权/审计/教师 API/额度为专用关系表 |
| AI执行 | Node.js >=22.19 · TypeScript · Pi 0.84.1 | 内部教学技能/受限数学工具/异步队列，teacher模式Key由C加密托管并按任务交给Pi；platform模式Key仅Pi环境持有 |
| 前端 | 纯 HTML / CSS / JS | 静态页面，由 C 服务端直接托管，无构建工具链 |
| 构建 | GNU Make + gcc | `-std=c11 -Wall -Wextra`，零警告编译 |
| 部署 | systemd（Linux 服务器） | 见 `environment-setup.md` |
| 版本控制 | Git + GitHub | `main` 受保护，PR + CI + Code Review |

---

## 3. 目录结构

```
ai-question-bank/
├── .editorconfig / .gitattributes  # 编辑器与行尾配置
├── Makefile                    # 根构建入口（模块化分派）
├── README.md / CONTRIBUTING.md / LICENSE
├── .github/
│   ├── CODEOWNERS              # 模块审查人分配
│   ├── PULL_REQUEST_TEMPLATE.md
│   └── workflows/
│       └── ci.yml              # CI：每次 push/PR 自动 build + test
│
├── server/                     # C 后端（唯一业务入口）
│   ├── Makefile                # lint / build / test / run / clean
│   ├── .env.example            # 环境变量配置示例
│   ├── include/                # 头文件
│   │   ├── ai_access.h         # platform 模式全局 AI 授权接口
│   │   ├── ai_client.h         # AI 代理接口（libcurl）
│   │   ├── auth.h              # 认证鉴权接口
│   │   ├── config.h            # 环境变量配置（含共享 sqlite3 连接）
│   │   ├── db.h                # SQLite 数据库接口
│   │   ├── debug.h             # 调试日志宏（编译时 -DDEBUG 开关，零开销）
│   │   ├── exams.h             # 试卷存储层接口（F03，namespace "edata"）
│   │   ├── export.h            # 试卷导出接口（F09）
│   │   ├── http_server.h       # HTTP 守护进程
│   │   ├── kv_store.h          # 目录式键值存储接口
│   │   ├── routes.h            # 路由分发
│   │   ├── teacher_api.h       # 教师 API 凭证/额度接口
│   │   └── teacher_api_routes.h # 教师 API 配置路由接口
│   ├── src/                    # 源码
│   │   ├── main.c              # 入口：加载配置 → db_init → kv_init → seed → 启动 HTTP
│   │   ├── config.c            # 环境变量读取（PORT/数据库/AI）
│   │   ├── db.c                # SQLite 建表、demo 账号 seed、固定题目 seed（经 kv_store 写入）
│   │   ├── http_server.c       # libmicrohttpd 守护进程
│   │   ├── routes.c            # /api/v1/* JSON API + 静态文件服务
│   │   ├── ai_access.c         # platform 模式全局 AI 授权（建表/查询）
│   │   ├── ai_client.c         # AI API 代理调用（libcurl）
│   │   ├── auth.c              # 认证鉴权实现
│   │   ├── kv_store.c          # 目录式键值存储实现（namespace → 同名表）
│   │   ├── exams.c             # 试卷存储层实现（CRUD/编排/列表过滤/题目删除联动）
│   │   ├── export.c            # 试卷导出实现（PDF/MD/LaTeX/DOCX）
│   │   ├── teacher_api.c       # 教师 API 凭证加密/额度实现
│   │   └── teacher_api_routes.c # 教师 API 配置路由实现
│   ├── third_party/            # cJSON（MIT 协议，单文件库：cJSON.c + cJSON.h）
│   └── tests/                  # 测试（run_tests.sh 自动发现测试组）
│       ├── run_tests.sh        # 测试入口：自动遍历全部测试组
│       ├── TEST.md             # 测试说明文档
│       ├── auth/               # 认证接口回归
│       ├── health/             # 健康检查回归
│       ├── kv/                 # kv_store 单元测试（case_unit.c + case_unit.sh，18 断言）
│       ├── questions/          # 题目接口回归 + 辅助（check_api.py / db_test.c）
│       ├── exams/              # 试卷存储层单元测试 + 接口回归
│       ├── export/             # 试卷导出回归
│       ├── chat/               # AI 对话链路回归
│       ├── ai_access/          # 全局 AI 授权单元/集成测试
│       └── teacher_api/        # 教师 API/额度测试
│
├── web/                        # 静态前端（SPA，hash 路由）
│   ├── index.html
│   ├── css/style.css
│   └── js/
│       ├── app.js              # 页面骨架与路由切换
│       ├── api.js              # API 客户端（在线模式 + file:// 离线演示降级）
│       ├── auth.js             # 登录/注册页
│       ├── questions.js        # 题目列表页
│       ├── question-form.js    # 题目新增/编辑表单页
│       ├── chat.js             # 对话页（题目详情 + AI 对话）
│       ├── pi-chat-client.js   # Pi 对话提交/轮询/取消封装
│       ├── exams.js            # 试卷列表/浏览页
│       ├── exam-form.js        # 试卷编辑页
│       ├── teacher-api.js      # 教师 AI API 配置页
│       └── utils.js            # 通用工具（escapeHtml 等）
│
├── docs/                       # 项目文档
│   ├── AGENT.md                # 本文件
│   ├── 详细功能说明书.md        # 开发级功能规格
│   ├── 用况实现状态与缺口分析.md  # 用况/功能实现状态（唯一维护来源）
│   ├── 功能盘点与实现状态.md     # 现状基线/架构/差异/历史审查
│   ├── 软件需求说明书.md / AI题库项目整体预期功能说明书.md
│   ├── 软件项目开发计划.md / 项目开发时间轴.md
│   ├── architecture.md / environment-setup.md
│   ├── auth.md / questions.md / exams.md / export.md
│   ├── kvstore.md              # kv_store 存储层接口文档（涉及存储时必读）
│   ├── teacher-api.md / pi-chat-api.md / ai-access.md / pi-chat-evaluation.md
│   ├── pi-chat-openapi.json / examples/
│   ├── AI协作指南.md / AI辅助开发计划.md
│   └── 2026秋季软件工程课程实践说明20260910.pdf
│
├── scripts/                    # 运维脚本
│   ├── check_env.sh / check_env.ps1    # 环境检查
│   ├── install_env.sh                  # 依赖安装
│   ├── github_setup.sh / github_setup.ps1  # GitHub 仓库配置
│   ├── branch_protection.json          # 分支保护规则
│   └── githooks/               # Git hooks（commit-msg / pre-commit）
│
└── deploy/systemd/             # 生产部署配置（ai-question-bank.service）
```

---

## 4. 构建与运行

### 4.1 有 Linux 环境（课程服务器 / WSL2）

```bash
# 环境检查与依赖安装
bash scripts/check_env.sh
sudo bash scripts/install_env.sh   # gcc make libmicrohttpd-dev libcurl4-openssl-dev libsqlite3-dev

# 构建
make build          # 编译 server/ 和 ai-service/；需先make -C ai-service install
make test           # 测试（run_tests.sh 自动发现 auth/health/questions/kv 测试组）
make lint           # 静态检查

# 单独运行某一测试组
bash server/tests/run_tests.sh kv         # 仅 kv_store 单元测试
bash server/tests/run_tests.sh questions  # 仅题目接口回归

# 运行（开发模式）
make -C server run  # 启动 http://localhost:8000
curl http://localhost:8000/api/v1/health   # → {"status":"ok"}
```

### 4.2 Windows 本地开发

- **C 后端无法在 Windows 直接编译**（gcc 过旧），以 GitHub Actions CI 编译结果为准
- 前端可直接用浏览器打开 `web/index.html` 预览
- 可选方案：WSL2 + Ubuntu 获得本地编译能力

### 4.3 配置

所有配置通过**环境变量**传入（默认值见 `server/src/config.c`）：

| 变量 | 说明 | 默认值 |
|------|------|--------|
| `PORT` | 监听端口 | `8000` |
| `DATABASE_PATH` | SQLite 数据库路径 | `data/ai_question_bank.db` |
| `WEB_ROOT` | 静态文件根目录 | `../web`（相对 server/ 工作目录） |
| `AI_SERVICE_URL` | C访问内部Pi的地址 | `http://127.0.0.1:8001` |
| `AI_SERVICE_TOKEN` | C/Pi共享服务凭证 | 空（启动Pi联调前配置） |
| `AI_CONNECT_TIMEOUT_MS` | 内部HTTP连接超时，整数1–60000毫秒 | `500` |
| `AI_REQUEST_TIMEOUT_MS` | 内部HTTP总超时（含连接），整数1–60000毫秒 | `2000` |

C内部HTTP超时仅接受1–60000毫秒整数，非法值回退默认并脱敏记录；修改需重启C，总请求预算包含连接，不能代替Pi模型任务AI_TIMEOUT_MS。诊断日志分类和单线程等待边界见architecture.md的“C → Pi 内部请求超时与诊断”。

模型变量AI_API_BASE_URL/AI_MODEL/AI_API_KEY仅由ai-service读取，完整配置见其.env.example。默认teacher路由模式下教师自管API（教师Key加密入库、学生按题目归属调用）；仅显式platform兼容模式使用scripts/ai_access.py做全局授权（不可根据用户role=admin开放HTTP授权写入）。接口和边界见pi-chat-api.md（1.3）、teacher-api.md、ai-access.md。

生产部署：复制 `server/.env.example` → `server/.env`，systemd 通过 `EnvironmentFile` 加载。

---

## 5. 编码规范（C11）

### 5.1 编译约束（必须满足）

```
gcc -std=c11 -Wall -Wextra  → 零警告
```

- 所有源文件必须在 `server/Makefile` 的 `SRCS` 变量中登记
- 新增头文件放 `server/include/`，源文件放 `server/src/`
- 链接库：libmicrohttpd / libcurl / libsqlite3 / libpthread / libm / libcrypto（会话使用RAND_bytes，随机源失败拒绝登录）

### 5.2 命名约定

| 类型 | 风格 | 示例 |
|------|------|------|
| 函数 | `snake_case` | `handle_question_upload()` |
| 结构体 | `snake_case` | `struct app_config` |
| 宏 / 常量 | `UPPER_SNAKE_CASE` | `MAX_PATH_LEN` |
| 文件名 | `snake_case` | `ai_client.c`, `http_server.h` |

### 5.3 内存管理（红线）

- **每次 `malloc` / `calloc` 必须有对应的 `free`**，禁止泄漏
- 禁止越界访问、悬垂指针（use-after-free / double-free）
- 函数返回指针时必须明确其生命周期（调用方释放 or 内部静态）
- 字符串操作优先 `snprintf` / `strncpy`，禁止裸 `sprintf` / `strcpy`
- **kv_store 所有权**：`kv_get` / `kv_get_all` 返回的 `char*` 由调用者 `free()`；`kv_list_*` 返回的 `char**` 数组必须用 `kv_free_str_array()` 释放

### 5.4 错误处理

- HTTP 错误统一返回 JSON：`{"error": "描述信息"}`
- HTTP 状态码语义必须正确：

| 场景 | 状态码 |
|------|--------|
| 未认证 | `401` |
| 无权限 | `403` |
| 资源不存在 | `404` |
| 参数错误 | `400` |
| 服务器内部错误 | `500` |
| 成功 | `200` / `201` |

- 每个返回值必须检查，stderr 打印有用诊断信息

---

## 6. 架构约束

### 6.1 分层原则

```
路由层（routes.c）    →  只做分发与参数处理
业务层（services_*.c）→  业务规则
数据层（db.c）        →  关系型数据 SQL 读写（用户数据经 kv_store `users` namespace 存取）
存储层（kv_store.c）  →  目录式键值数据（namespace / key / value_name / value）
AI 层（ai_client.c）  →  大模型代理调用
```

- 路由层不直接拼接 SQL，通过 db.h/c 或 kv_store.h 接口
- 业务规则放独立模块，不散落在路由处理函数中
- **存储选型**：强关系数据（用户等）走 db.c 关系表；目录式/弱 schema 数据（题目等）走 kv_store，接口见 `docs/kvstore.md`
- **共享数据库连接**：`AppConfig.db` 在 main.c 打开一次，kv_store 与路由层复用同一 `sqlite3*`，禁止各自另开连接
- **namespace 命名**：仅允许 `a-zA-Z0-9_` 且首字符非数字，否则 kv_* 返回 -1

### 6.2 安全红线

1. **API Key 永远不出后端**：所有 AI 调用由 server 代理，前端永远拿不到 Key
2. **`.env` 不入库**：已加入 `.gitignore`，敏感信息只能进 `.env.example`（占位符）
3. **路径穿越防护**：静态文件服务拒绝含 `..` 的路径
4. **多租户隔离**：所有业务查询必须带当前用户/所属教师上下文
5. **无硬编码密钥/密码**：敏感信息一律走环境变量
6. **SQL 注入防护**：使用参数化查询，禁止拼接 SQL 字符串

### 6.3 并发运行

聊天提交、轮询和取消使用有界异步 multi 执行器，运行边界见 [T3-A 说明](t3a-async-chat.md)。

- 默认使用 MHD 固定线程池；配置见 [T1-F/G 运行说明](t1-fg-http.md)。
- AppConfig 和 kv 文件根目录在启动后只读；Session 通过加锁及值拷贝读取。
- 每个请求借用独占 SQLite 连接，业务函数经参数接收 db，事务始终绑定同一连接。
- C→Pi 的 libcurl handle 独占借用并复用连接。所有请求线程结束后才释放传输池及数据库池。
- 修改共享状态时同步运行并发正确性和 HTTP 调度测试。

---

## 7. API 设计规范

### 7.1 URL 约定

```
/api/v1/health              → 健康检查（GET，无需认证）【已实现】
/api/v1/auth/*              → 认证相关（register/login/logout/me）【已实现】
/api/v1/questions[/{id}]    → 题目列表/详情/新增/修改/删除（读全角色，写 teacher/admin）【已实现】
/api/v1/questions/import    → 题目批量导入（markdown/纯文本，仅 teacher/admin）【已实现】
/api/v1/exams/*             → 试卷组织与浏览、状态切换、导出与导出策略（F03/F09）【已实现】
/api/v1/teacher/ai-api      → 教师 API 配置（GET/PUT/PATCH，仅 teacher）【已实现】
/api/v1/teacher/ai-usage    → 教师本人 AI 用量统计（GET，仅 teacher）【已实现】
/api/v1/admin/usage-stats   → 全局 AI 用量统计（GET，仅 admin）【已实现】
/api/v1/ai/access           → AI 权限/配额预检查【已实现】
/api/v1/chat[/{job_id}]     → AI 解答异步任务（提交/查询/取消）【已实现】
/api/v1/conversations/*     → 分支对话树【规划中，当前仅线性同题追问】
/api/v1/admin/*            → 管理功能【规划中】
```

### 7.2 请求/响应格式

- Content-Type: `application/json`
- 鉴权方式：Bearer Token（Authorization header）
- 所有 POST/PUT 请求体为 JSON
- 响应统一 JSON，错误格式 `{"error": "..."}`

### 7.3 API 文档

当前接口契约以模块文档为准：`docs/auth.md`（认证）、`docs/questions.md`（题目）、`docs/submissions.md`（投稿与审核）、`docs/exams.md`（试卷）、`docs/export.md`（导出）、`docs/teacher-api.md`（教师 API）、`docs/pi-chat-api.md`（前端 AI 对话）、`docs/ai-access.md`（AI 授权）、`docs/kvstore.md`（存储层）。后端开发必须严格按对应模块文档的接口签名实现，新接口先落模块文档再写代码。

---

## 8. 添加新功能的流程

### 8.1 C 后端新增源文件

1. 头文件放 `server/include/`
2. 源文件放 `server/src/`
3. 在 `server/Makefile` 的 `SRCS` 中追加新 `.c` 文件
4. 根 `Makefile` 无需修改（自动分派）

### 8.2 新增路由

1. 在 `server/src/routes.c` 的 URL 派遣函数中添加新路径匹配
2. 如需新业务模块，创建 `server/src/services_xxx.c`
3. 在 `server/tests/<组名>/` 下新增 `case_N.sh`（run_tests.sh 自动发现）；需要编译的 C 测试在 `run_tests.sh` 中登记
4. 更新对应模块文档（questions.md / auth.md 等）的接口定义，统一 api.md 整合后迁移

### 8.3 新增模块/语言（monorepo 扩展）

1. 创建新目录（如 `worker/`）
2. 提供自有 `Makefile`（实现 `install lint test build run clean` 目标）
3. 根 `Makefile` 的 `MODULES := server` 追加新目录名
4. `.github/workflows/ci.yml` 中按需增加 job
5. 更新 `docs/architecture.md` 和本文件

---

## 9. 测试

### 9.1 测试体系（run_tests.sh）

- 运行器：`server/tests/run_tests.sh`，自动发现测试组并管理服务生命周期（启动 → 跑用例 → 关闭），默认使用独立临时数据库
- 测试组：
  - `auth/`：登录成功/失败、注册校验、token 校验、登出
  - `health/`：健康检查（case_1.sh）
  - `questions/`：题目 CRUD、旧库迁移、投稿状态与双实例并发（check_api.py / db_test.c / check_submissions.py）
  - `kv/`：kv_store 单元测试（case_unit.c，18 断言，不依赖 server 进程）
  - `exams/`：试卷存储层单元测试 + 试卷接口回归（+ check_exams.py）
  - `export/`：试卷导出回归（PDF/MD/LaTeX/DOCX + 策略）
  - `chat/`：AI 对话链路回归（需临时 Pi Mock）
  - `ai_access/`：全局 AI 授权单元/集成测试
  - `teacher_api/`：教师 API 配置与额度测试
- 单独运行：`bash server/tests/run_tests.sh kv`（或 questions / auth / health / exams / export / chat / ai_access / teacher_api）
- CI 必须全绿，否则分支保护不允许合并

### 9.2 测试风格

```bash
#!/usr/bin/env bash
set -euo pipefail
BASE_URL="http://localhost:${PORT:-8000}"

# 1. 健康检查
HEALTH=$(curl -s "$BASE_URL/api/v1/health")
echo "$HEALTH" | grep -q '"status":"ok"' || { echo "FAIL: health"; exit 1; }
echo "PASS: health"

# ... 更多用例 ...
```

---

## 10. 常见坑与解决方案

| 问题 | 原因 | 解决 |
|------|------|------|
| 编译报 `undeclared` | 新源文件未登记 | 在 `server/Makefile` 的 `SRCS` 中追加 |
| `microhttpd.h` 找不到 | 缺少开发库 | `sudo apt install libmicrohttpd-dev` |
| 前端页面 404 | WEB_ROOT 路径不对 | 必须在 `server/` 目录下运行，WEB_ROOT 默认 `../web` |
| 服务器端口无法访问 | 防火墙/安全组 | 检查放行规则 |
| CI 检查名与分支保护不一致 | 配置不同步 | `gh pr checks <PR号>` 查看后更新 `scripts/branch_protection.json` |
| Windows 无法编译 | gcc 版本过旧 | 以 CI 编译结果为准；或装 WSL2 |
| `make test` 失败但服务正常 | 端口冲突/服务未完全启动 | 冒烟脚本中增加 `sleep 1` |
| kv_* 返回 -1（无效参数） | namespace 命名不合法 | namespace 仅允许 `a-zA-Z0-9_`，首字符非数字 |
| kv_* 返回的内存泄漏 | 忘记释放 | `char*` 直接 `free()`；`char**` 数组用 `kv_free_str_array()` |
| 题目数据不在 questions 表 | 题目已改存 kv_store | 查 `qdata` namespace（`kv_get` / `kv_list_keys`），见 `docs/kvstore.md` |

---

## 11. Git 工作流摘要

```
main（受保护） ← PR（Squash merge） ← feat/fix/docs/... 分支
```

- **禁止**直接 push main
- 分支命名：`feat/xxx` / `fix/xxx` / `refactor/xxx` / `docs/xxx` / `chore/xxx`
- 提交信息：Conventional Commits（`feat(server): 描述`）
- PR 至少 1 人 Approve + CI 全绿才可合并
- 作者不合并自己的 PR，统一 Squash and merge
- 详细规则见 `CONTRIBUTING.md`

---

## 12. 团队角色与模块归属

| 角色 | 成员 | 负责模块 |
|------|------|----------|
| 后端-认证+AI | 刘英哲 | `auth.c/h`（登录/注册/鉴权，已完成）、`ai_client.c/h`、AI 对话链路 |
| 后端-题库 | 李俊熠 | 题目 CRUD、试卷存储层（`exams.c`，已实现） |
| 后端-审核/通知 | 牛宇歌 | 内容审核、通知中心（P2），配合其他后端模块 |
| 后端-安全/测试/架构 | 卢恒毅 | 代码审查、测试体系、CI、安全审计 |
| AI执行 | Node.js >=22.19 · TypeScript · Pi 0.84.1 | 内部教学技能/受限数学工具/异步队列，teacher模式Key由C加密托管并按任务交给Pi；platform模式Key仅Pi环境持有 |
| 前端 | 曹渲东、王英杰 | `web/` 全部 |
| 文档/接口 | 戴儒骋 | `AGENT.md`、`api.md`、功能说明书 |

---

> kv_store 公共存储层（`kv_store.c/h` + `debug.h`，经 PR #5 合入）是后端各模块共用基础设施，接口文档见 `docs/kvstore.md`。

---

> **AI Agent 使用提醒**：生成代码前，请完整阅读本文件 + `server/Makefile` + 相关头文件（`server/include/*.h`）；涉及数据存储时必读 `docs/kvstore.md`。确保输出满足 C11 零警告、内存安全（含 kv_* 返回值释放）、API 签名一致、安全红线不触碰。

## Pi与AI授权新增文件（2026-10-20）

- ai-service/：独立Node/TS模块、固定Pi依赖，src/、skills/、eval/，提供Make lint/build/test/run。
- server/src/ai_access.c、include/ai_access.h：授权读与建表，不在routes中写SQL，不开额外C数据库连接。
- scripts/ai_access.py：可信运维授权/撤销/状态，事务审计。
- server/tests/ai_access/：C权限单元、会话随机源失败和HTTP+CLI集成；chat测试显式授权自己的临时库，禁止依赖真实.env。
- docs/pi-chat-api.md、pi-chat-openapi.json、examples/pi-chat-client.mjs、ai-access.md：前端1.2契约与边界。
- 根make lint/build/test同时覆盖C与Pi；单跑C可make -C server lint build test。

新增teacher_api.c/h：独立API配置/加密/配额数据层，复用main共享连接；teacher_api_routes.c/h仅HTTP校验/序列化；routes.c仅改AI路由与提交桥接，不改题库handler。教师管理资格只看已登录teacher（用户已明确无需额外审核）。Key不加入prompt、历史或公开任务。teacher_api测试使用独立临时题库，不依赖真实.env。

## M/O/T3-B 新增实现

AI配置、独立安全判定、查重及管理员接口见 [ai-platform-delivery.md](ai-platform-delivery.md)，前端契约见 [ai-platform-api.md](ai-platform-api.md)。新业务/数据层为 ai_platform.c、ai_queue.c、ai_ops.c；Redis只传job_id，SQLite保存任务与完整上下文。配置只读，B2负责金额账本。备份/恢复仅操作新目录，见 [ai-recovery-drill.md](ai-recovery-drill.md)。make test包含临时真实Redis验收，系统依赖需redis-server≥6.2。
