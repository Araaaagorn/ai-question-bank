# AI+题库智能教学平台


[部署与维护](docs/deployment.md) · [使用手册](docs/user-guide.md) · [用况与缺口](docs/用况实现状态与缺口分析.md) · [交付验收记录](docs/acceptance.md)

教师维护题库、审核投稿、配置 AI 和编排试卷。学生可投稿、提出修改建议、获取分层提示并沿对话树追问。管理员管理账号，检查内容、用量、审计和运行状态。

默认 `teacher` 模式下，教师通过「AI 配置」绑定密钥。学生按题目所属教师使用额度，默认每位学生对每位教师每天 20 次（上海自然日）。平台兼容模式使用单独的[运维授权](docs/ai-access.md)。[设计图](OOA_OOD/README.md)保留课程阶段快照，当前范围以[用况核对表](docs/用况实现状态与缺口分析.md)为准。

## 技术栈（C 语言）

| 模块 | 技术 | 说明 |
| --- | --- | --- |
| server（后端） | **C11** · libmicrohttpd · SQLite3 · libcurl · cJSON · OpenSSL · Argon2id | HTTP 服务 + 存储 + AI 代理（API Key 不出后端） |
| ai-service | Node.js >=22.19 · TypeScript · Pi 0.84.1 | 内部模型执行、教学技能与异步队列 |
| web（前端） | 纯 HTML / CSS / JS | 静态页面，由 C 服务端直接托管，无构建工具链 |
| 构建 | GNU Make + gcc | 根 `Makefile` 统一分派各模块 |
| 部署 | systemd（课程服务器 Linux） | 见[部署与维护](docs/deployment.md) |

## 目录结构

```
.
├── Makefile               # 根构建入口（模块化分派，支持新增语言/模块）
├── server/                # C 后端
│   ├── Makefile           # 编译规则（lint / build / test / run / clean）
│   ├── include/           # 头文件（config/db/http/routes/ai）
│   ├── src/               # 源码（main/http_server/routes/db/ai_client/config）
│   ├── third_party/       # cJSON（单文件库，MIT 协议）
│   ├── tests/             # C 单元与 API 集成测试
│   └── .env.example       # 环境变量配置示例
├── ai-service/            # Node.js/TypeScript Pi 模型执行服务
├── web/                   # 静态前端（index.html / css / js）
├── docs/                  # 需求文档、架构说明、环境部署指南
├── OOA_OOD/               # 面向对象分析与设计文档（UML 图 + PlantUML 源文件）
├── scripts/               # 环境检查/安装、GitHub 初始化
├── deploy/                # 部署配置（systemd 服务示例）
└── .github/               # PR 模板、CODEOWNERS、CI workflow
```

新增语言/功能时如何扩展：见 [`docs/architecture.md`](docs/architecture.md)。

## 快速开始

在 Linux 或 WSL 的仓库根目录操作，先按[部署手册](docs/deployment.md)安装开发库。要求 Node ≥ 22.19、SQLite ≥ 3.35、Python ≥ 3.9。

```bash
bash scripts/find_ai_node.sh || bash scripts/install_ai_node.sh
export PATH="$(dirname "$(bash scripts/find_ai_node.sh)"):$PATH"
make -C ai-service install
make lint build
python3 scripts/run_local.py --init-only
python3 scripts/run_local.py
```

打开 [http://127.0.0.1:8000](http://127.0.0.1:8000)。在私密终端从 `data/local/local.json` 单独取出所需角色的初始口令。此文件还含主密钥，不要转发。Ctrl+C 结束服务。

默认是本地模拟模型。使用真实模型时以 `--live` 重启，先用教师账号配置供应商 Key 并新建一道题，再用学生账号打开该题。浏览器离线打开页面不能验证整套服务。转赠、导出权限、PDF 和图片提取步骤见[使用手册](docs/user-guide.md)。完整测试需要 Redis ≥ 6.2 和支持 `-e` 的 Nginx。

## Pi Agent 后端

C 主后端通过内部 HTTP 接口调用独立的 Node.js/TypeScript Pi 服务。
支持完整讲解、分层提示、错因分析，以及异步任务、同题追问和取消，默认可用 Mock 联调。
提供受限算术、一元一次方程求解/代入校验工具和30个解题评测案例。

- 统一 API 授权与边界：[docs/ai-access.md](docs/ai-access.md)（默认 teacher 模式；仅显式 `platform` 兼容模式下所有账号默认无 AI 权限、需运维 CLI 显式授权）
- 启动与模型配置：[ai-service/README.md](ai-service/README.md)
- V4.1-Flash真实模型阶段验证：[docs/pi-chat-evaluation.md](docs/pi-chat-evaluation.md)
- 前端接口档案：[docs/pi-chat-api.md](docs/pi-chat-api.md)
- 基础接口 OpenAPI 1.3 快照：[docs/pi-chat-openapi.json](docs/pi-chat-openapi.json)
- 可用客户端示例：[docs/examples/pi-chat-client.mjs](docs/examples/pi-chat-client.mjs)

## 协作规范

- **分支模型**：`main` 为受保护分支，禁止直接推送；所有改动走 feature 分支 + Pull Request。
- **代码审查**：每个 PR 至少 1 人 Review、CI 全绿后才可合并（分支保护已配置）。
- **提交信息**：Conventional Commits，如 `feat: 支持题目批量导入`。
- 详细规则见 [`CONTRIBUTING.md`](CONTRIBUTING.md) 与 [`docs/architecture.md`](docs/architecture.md)。

## License

MIT
