# AGENT.md — AI Agent 项目手册

> 先查 [用况实现状态与缺口分析](用况实现状态与缺口分析.md) 确定需求编号与实现边界。部署、升级或配置模型见[部署指南](deployment.md)，角色操作见[使用指南](user-guide.md)。
>
> 默认 `AI_ROUTING_MODE=teacher`。学生使用题目归属教师的已启用配置，默认每名学生每位教师每上海自然日 20 次。`platform` 走独立的 [CLI 授权](ai-access.md)。配置及配额分别见[教师 API](teacher-api.md)与[额度、用量和转赠](usage.md)。

> 维护者：戴儒骋、卢恒毅
> 用途：AI Agent 在本项目中生成/修改代码时的唯一权威参考。  
> 更新频率：项目结构、构建命令或编码规范变更时同步更新。

---

## 1. 项目概述

**AI+题库智能教学平台** 是一个面向教育场景的多教师、多学生、多租户智能题库与试卷管理系统。

- 教师维护题库/试卷并配置 AI 解答
- 学生提交题目、查看 AI 解答、在分支对话树中追问
- 管理员负责用户管理、全局 API、审计与运维

功能设计参见[详细功能说明书](详细功能说明书.md)。接口变更同步更新对应模块文档与测试，逐项状态只维护一份。

---

## 2. 技术栈

| 模块 | 技术 | 说明 |
|------|------|------|
| 后端 | **C11** · libmicrohttpd · SQLite3 · libcurl · cJSON · OpenSSL · Argon2 | HTTP 服务、存储与 AI 代理 |
| 存储层 | db.c（SQL 关系表）+ **kv_store**（目录式 KV） | 当前 users/qdata/edata 走 KV；namespace 实际映射同名表（users/qdata/edata），旧文档的 kv_ 前缀不适用于现实现。AI 授权/审计/教师 API/额度为专用关系表 |
| AI执行 | Node.js >=22.19 · TypeScript · Pi 0.84.1 | 内部教学技能/受限数学工具/异步队列，teacher模式Key由C加密托管并按任务交给Pi；platform模式Key仅Pi环境持有 |
| 前端 | 纯 HTML / CSS / JS | 静态页面，由 C 服务端直接托管，无构建工具链 |
| 构建 | GNU Make + gcc | `-std=c11 -Wall -Wextra`，零警告编译 |
| 部署 | systemd、nginx，Streams 模式另需 Redis 和派发器 | [部署指南](deployment.md) |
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
│   │   ├── config.h            # 启动配置，业务请求从连接池借用独占连接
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
│   │   ├── auth.c / session_store.c         # 认证与跨实例会话
│   │   ├── accounts.c / password.c / audit.c # 账号、密码与审计
│   │   ├── questions.c / question_import.c   # 题目与导入
│   │   ├── submissions.c / submission_schema.c # 投稿、审核及旧库迁移
│   │   ├── conversations.c / quota.c        # 消息树、通知、额度与转赠
│   │   ├── chat_executor.c / ai_queue.c      # HTTP 任务、Streams 任务
│   │   ├── ai_platform.c / ai_ops.c          # 路由、审核和运维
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
│       ├── accounts.js / me.js  # 资料、用户、审计、学习记录与通知
│       ├── questions.js        # 题目检索与分页
│       ├── question-import.js / question-docx.js  # 批量导入及本地解析
│       ├── question-submit.js / review.js         # 投稿与审核
│       ├── question-form.js    # 题目新增/编辑表单页
│       ├── chat.js             # 对话页（题目详情 + AI 对话）
│       ├── pi-chat-client.js   # Pi 对话提交/轮询/取消封装
│       ├── exams.js            # 试卷列表/浏览页
│       ├── exam-form.js        # 试卷编辑页
│       ├── exports.js          # 导出作业
│       ├── teacher-api.js      # 教师 AI API 配置页
│       ├── ai-platform.js / usage.js  # 参数、查重、复核、额度与用量
│       └── utils.js            # 通用工具（escapeHtml 等）
│
├── docs/                       # 项目文档
│   ├── AGENT.md                # 本文件
│   ├── deployment.md / user-guide.md  # 部署、升级与使用入口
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
│   ├── run_local.py                    # 回环地址下独立启动 C 和 Pi
│   ├── extract_questions.py            # 本地提取 Word、PDF、图片正文
│   ├── duplicate_search.py             # 可选本地查重
│   ├── ai_backup.py / ai_restore.py / ai_monitor.py  # 运维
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

先按[部署指南](deployment.md)安装 C 依赖（含 OpenSSL、Argon2）、Python 3.9+ 和 Node.js（推荐 24）。完整回归另需本地 Redis、nginx 等测试依赖。

```bash
bash scripts/check_env.sh
make -C ai-service install
make lint build
make test           # Pi、C 后端和 Web 三个模块

# 单独运行某一测试组
bash server/tests/run_tests.sh kv         # 仅 kv_store 单元测试
bash server/tests/run_tests.sh questions  # 仅题目接口回归

# 在开发机启动隔离环境，默认使用模拟解答
python3 scripts/run_local.py
```

服务端清理目标会移除 `server/data/*.db`。保留真实数据的工作区不要运行 `make clean`。

### 4.2 Windows 本地开发

- 建议用 WSL2 + Ubuntu 完成编译和全链路回归。
- 直接打开 `web/index.html` 只适合预览静态演示，在线功能须通过 C 服务访问。

### 4.3 配置

所有配置通过**环境变量**传入（默认值见 `server/src/config.c`）：

| 变量 | 说明 | 默认值 |
|------|------|--------|
| `PORT` | 监听端口 | `8000` |
| `DATABASE_PATH` | SQLite 数据库路径 | `data/ai_question_bank.db` |
| `WEB_ROOT` | 静态文件根目录 | `../web`（相对 server/ 工作目录） |
| `AI_SERVICE_URL` | C访问内部Pi的地址 | `http://127.0.0.1:8001` |
| `AI_SERVICE_TOKEN` | C 与 Pi 的内部凭证 | 联调前配置 |
| `AI_ROUTING_MODE` | 凭证来源 | `teacher` |
| `AI_TRANSPORT` | 任务传输 | `http`，可选 `streams` |
| `AI_PLATFORM_CONFIG_FILE` | 版本化 AI 平台配置 | 省略时采用内置默认值 |
| `AI_DONATIONS_ENABLED` | 是否允许新转赠 | 默认关闭 |
| `AI_BUDGET_MICRO_CNY_PER_TOKEN` | 内部参考单价 | 省略时无法配置金额预算 |
| `AI_CONNECT_TIMEOUT_MS` | 内部HTTP连接超时，整数1–60000毫秒 | `500` |
| `AI_REQUEST_TIMEOUT_MS` | 内部HTTP总超时（含连接），整数1–60000毫秒 | `2000` |

C内部HTTP超时仅接受1–60000毫秒整数，非法值回退默认并脱敏记录；修改需重启C，总请求预算包含连接，不能代替Pi模型任务AI_TIMEOUT_MS。诊断日志分类和单线程等待边界见architecture.md的“C → Pi 内部请求超时与诊断”。

平台模型凭证只交给受信任的执行服务。教师模式由教师在个人配置页提交密钥，服务端加密保管。禁止提交真实环境文件或在日志、测试夹具、演示视频中记录密钥。生产环境与多实例切换按[部署指南](deployment.md)操作，Streams 的组件及恢复边界见 [AI 平台交付说明](ai-platform-delivery.md)。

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
- **存储选型**。`users/qdata/edata` 使用 [kv_store](kvstore.md)，会话、投稿、消息节点、审计和配额使用关系表。
- **数据库连接**。请求从 `db_pool` 独占借用连接，通过参数传递给各层。事务内所有操作使用同一连接。
- **namespace 命名**：仅允许 `a-zA-Z0-9_` 且首字符非数字，否则 kv_* 返回 -1

### 6.2 安全红线

1. 教师输入的 Key 仅提交给服务端保存，查询只返回掩码。浏览器不得持有内部服务令牌、平台密钥或主密钥。
2. `.env` 不入库，`.env.example` 仅使用占位符。
3. **路径穿越防护**：静态文件服务拒绝含 `..` 的路径
4. **多租户隔离**。生效题可共享阅读，写入需复核教师归属或管理员权限。5 道带内部种子标记的演示题兼容教师写入。学生通过投稿提出修改，教师负责业务审核，管理员负责内容安全复核。
5. **无硬编码密钥/密码**：敏感信息一律走环境变量
6. **SQL 注入防护**：使用参数化查询，禁止拼接 SQL 字符串

### 6.3 并发运行

聊天提交、轮询和取消使用有界异步 multi 执行器，运行边界见 [T3-A 说明](t3a-async-chat.md)。

- 默认使用 MHD 固定线程池；配置见 [T1-F/G 运行说明](t1-fg-http.md)。
- AppConfig 启动后只读。会话由 SQLite 共享，按请求校验令牌并复制所需身份数据。
- 每个请求借用独占 SQLite 连接，业务函数经参数接收 db，事务始终绑定同一连接。
- C→Pi 的 libcurl handle 独占借用并复用连接。所有请求线程结束后才释放传输池及数据库池。
- 修改共享状态时同步运行并发正确性和 HTTP 调度测试。

---

## 7. API 设计规范

### 7.1 URL 约定

```
/api/v1/health              → 健康检查（GET，无需认证）【已实现】
/api/v1/auth/*              → 认证相关（register/login/logout/me）【已实现】
/api/v1/me/*               → 本人资料、密码、额度及学习记录
/api/v1/notifications/*    → 本人通知和已读
/api/v1/questions[/{id}]   → 题目列表、详情、维护和旧投稿兼容
/api/v1/questions/import   → JSON 文本预览和入库，文件先在本地解析
/api/v1/submissions/*      → 投稿、重提、撤回与教师审核
/api/v1/exams/*            → 试卷管理、编排、导出与策略
/api/v1/exports/*          → 批量导出、重试、下载
/api/v1/teacher/*          → 教师凭证、参数、投稿与查重策略、用量
/api/v1/ai/access          → AI 资格及额度预检
/api/v1/ai/quotas          → 管理员总上限及教师、学生、题目规则
/api/v1/donations          → 当日次数转赠及流水
/api/v1/chat[/{job_id}]    → 异步任务、线性追问，HTTP 模式支持分叉
/api/v1/conversations/*    → 读取本人持久化对话树
/api/v1/conversation-nodes/{id} → 推荐或取消推荐
/api/v1/admin/*            → 用户、审计、统计、配置、内容复核及监控
```

### 7.2 请求/响应格式

- Content-Type: `application/json`
- 鉴权方式：Bearer Token（Authorization header）
- 所有 POST/PUT 请求体为 JSON
- 常规响应为 JSON，错误包含 `error`，部分接口另有 `code` 和结构化详情。导出文件按对应类型返回。

### 7.3 API 文档

契约分模块维护。新增接口同步文档、错误分支和测试。

- [认证](auth.md)、[账号](accounts.md)、[审计](audit.md)、[存储](kvstore.md)
- [题目](questions.md)、[投稿与审核](submissions.md)、[试卷](exams.md)、[导出](export.md)
- [教师 API](teacher-api.md)、[AI 对话](pi-chat-api.md)、[平台授权](ai-access.md)、[参数和治理](ai-platform-api.md)、[额度和转赠](usage.md)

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
  - `accounts/`、`audit/` 涵盖账号生命周期、审计与筛选
  - `conversations/` 涵盖消息树、历史、通知与个人中心
  - `ai_platform/` 涵盖审核、路由及队列恢复
  - `concurrency/`、`http_concurrency/`、`chat_async/` 涵盖事务竞争和异步请求
- 单组执行 `bash server/tests/run_tests.sh questions`，Web 行为测试见 `web/tests`，用 `make -C web test` 运行。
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
| 测试服务未就绪 | 端口占用、依赖缺失或启动失败 | 检查测试进程日志与健康检查，使用有截止时间的轮询 |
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

教师配置、加密及额度分别由 `teacher_api.c` 与 `quota.c` 处理。HTTP 层只做路由、输入校验和序列化。Key 不进入提示词、历史或公开任务，测试在独立临时库运行。

## M/O/T3-B 新增实现

AI配置、独立安全判定、查重及管理员接口见 [ai-platform-delivery.md](ai-platform-delivery.md)，前端契约见 [ai-platform-api.md](ai-platform-api.md)。新业务/数据层为 ai_platform.c、ai_queue.c、ai_ops.c；Redis只传job_id，SQLite保存任务与完整上下文。配置只读，B2负责金额账本。备份/恢复仅操作新目录，见 [ai-recovery-drill.md](ai-recovery-drill.md)。make test包含临时真实Redis验收，系统依赖需redis-server≥6.2。
