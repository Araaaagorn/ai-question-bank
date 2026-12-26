# 部署与维护

从仓库根目录运行命令。首次试用推荐第 1、2 节。正式对外提供服务请按第 3 节部署，再执行第 5 节验收。日常操作见[按角色使用手册](user-guide.md)，版本覆盖范围见[用况核对表](用况实现状态与缺口分析.md)。

| 场景 | 启动方式 | 数据及凭据 |
|---|---|---|
| 单机试用、课堂演示 | `scripts/run_local.py` 同时启动 C 和 Pi | 默认在 `data/local/`，只监听本机，默认模拟 AI |
| 长期运行 | systemd 分别托管 C 与 Pi，Nginx 提供 HTTPS | 独立服务目录、数据库目录和两份受保护的环境文件 |
| 多实例、可靠队列 | 在长期部署基础上接入 Redis Streams、dispatcher 与监控 | 详见[多实例](多实例部署.md)及[AI 平台](ai-platform-delivery.md) |

## 1. 安装与构建

推荐 64 位 Linux。Windows 可在 WSL2 Ubuntu 中执行以下 Bash 命令。C 服务负责网页、鉴权、SQLite 和 API，Node.js Pi 负责执行模型任务，前端无额外打包步骤。已在 Ubuntu 22.04、Node 24.19 上验证。需要 C11、SQLite ≥ 3.35、Python ≥ 3.9 和 Node ≥ 22.19。

```bash
sudo apt-get update
sudo apt-get install -y build-essential git curl ca-certificates xz-utils pkg-config \
  python3 openssl libmicrohttpd-dev libcurl4-openssl-dev libsqlite3-dev libssl-dev libargon2-dev
# 若当前用户还没有符合要求的 Node，运行仓库安装脚本
bash scripts/find_ai_node.sh || bash scripts/install_ai_node.sh
export PATH="$(dirname "$(bash scripts/find_ai_node.sh)"):$PATH"
node --version
make -C ai-service install
make lint build
```

安装脚本将 Node 放在当前用户的本地目录，校验发行包校验和。不要将这个用户的私有目录直接交给 systemd 服务账号。服务端需能访问 npm 仓库。代码包已含 KaTeX 0.19.1 的离线浏览器脚本和许可证，公式使用浏览器原生 MathML，未识别的公式保留原文。

PDF、扫描件或图片转题目时，在执行转换的机器上安装以下可选依赖。若缺少 Adobe-GB1 映射，中文 PDF 可能被提取为空。浏览器直接导入 DOCX、Markdown、纯文本和受支持的 LaTeX 不需要这些包。

```bash
sudo apt-get install -y poppler-utils poppler-data fonts-noto-cjk \
  tesseract-ocr tesseract-ocr-chi-sim tesseract-ocr-eng
tesseract --list-langs
python3 scripts/extract_questions.py 题目.pdf -o 题目草稿.md
# 也可传入 .png、.jpg 或 .docx。扫描 PDF 可以追加 --ocr
```

## 2. 单机试用与真实 DeepSeek

```bash
python3 scripts/run_local.py --init-only
# 在自己的私密终端查看单个初始口令。角色可换成 teacher 或 student
python3 -c 'import json; print(json.load(open("data/local/local.json"))["admin"])'
python3 scripts/run_local.py
```

另开终端运行 `curl -fsS http://127.0.0.1:8000/api/v1/health`，确认 `status` 为 `ok`。本机打开 [题库](http://127.0.0.1:8000/)。远程服务器可从本机 PowerShell 连接，保持隧道终端打开。

```powershell
ssh -N -L 127.0.0.1:8000:127.0.0.1:8000 system
```

- 默认为 `admin`、`teacher`、`student` 分别生成随机口令。首次写库时生效。之后改密应在界面完成，配置里的初始值不会覆盖已有账号。
- `local.json` 还含内部令牌和加密主密钥。目录权限 700、文件 600。不要分享、提交或截图。替换主密钥会导致已存教师凭证无法解密。
- Ctrl+C 同时停止两个子进程。重启复用同一目录。可用 `--state data/another --port 8100 --pi-port 8101` 新建独立实例，换端口时同步修改转发及访问网址。
- 单机脚本显式跳过 `.env`，状态目录里的旧配置和父进程传入的 `AI_SERVICE_URLS`、`AI_TRANSPORT` 均不会改变路由。仅通过白名单传入转赠、参考单价、学生限额和审核、查重令牌。它固定使用本次启动的 Pi 和 teacher / HTTP，默认 Pi 模拟回复。模拟环境也要保存一条教师配置，可使用 16–512 位可打印、无空格的随机测试字符串。在使用真实模型前先替换占位密钥。
- 在服务端私有终端运行以下命令启用真实模型。开启转赠或金额参考展示均为可选项。只启用实时模型时可直接运行 `python3 scripts/run_local.py --live`。

```bash
AI_DONATIONS_ENABLED=1 AI_BUDGET_MICRO_CNY_PER_TOKEN=2 \
  python3 scripts/run_local.py --live
```

**第一次验证模型** 用教师账号进入「AI 配置」，粘贴自己的 DeepSeek Key，模型填 `deepseek-flash`，点击「保存并启用」。默认供应商为 `https://api.deepseek.com`。仅在本机、SSH 隧道或受信 HTTPS 下提交。页面只应显示掩码和版本。用该教师账号新建一道简答题，再切换为学生请求讲解。核对回答、模型、Token 和剩余额度。真实调用会产生供应商用量。仅保存凭证无法证明模型可用。请以[供应商模型说明](https://api-docs.deepseek.com/zh-cn/quick_start/pricing/)为准。

演示种子题可能归管理员，不会自动使用某位教师的密钥。自助注册只创建学生。登录、题库和试卷功能无须模型 Key。学生转赠仅转移当日剩余次数，00:00 上海时间失效。参考金额例值为每百万 Token 2 元，用于内部限额演示，不能当作真实账单。规则与未核对任务见[用量说明](usage.md)。

## 3. 新站点的常驻服务

以下以 Ubuntu、应用目录 `/opt/ai-question-bank`、服务用户 `www-data` 为例。先将干净的源码部署至该目录并按第 1 节构建。不要发布整个工作树或复制开发机的测试库、私有配置、导出缓存。生产主机需要 `/usr/bin/node` 或服务用户可执行的系统级 Node。

### 3.1 初始化

```bash
cd /opt/ai-question-bank
sudo install -d -m 0750 -o www-data -g www-data /var/lib/ai-question-bank
sudo python3 scripts/init_service_env.py --live
sudo install -m 0644 deploy/systemd/ai-question-bank.service \
  deploy/systemd/pi-ai-service@.service /etc/systemd/system/
sudo -u www-data /usr/bin/node --version
```

`init_service_env.py` 仅供新装。检测到原数据库或配置时会退出。它写入两份 root 专用的 600 环境文件，由系统服务管理器读取。省略 `--live` 将使用模拟模式。升级时沿用原有数据库、密钥和服务令牌。若 Node 安装路径不同，先用 `sudo systemctl edit pi-ai-service@8001` 写入以下覆盖项，替换为实际绝对路径。

```ini
[Service]
ExecStart=
ExecStart=/opt/node/bin/node dist/src/server.js
```

| 文件 | 核对项 |
|---|---|
| `server/.env` | `BIND_ADDRESS=127.0.0.1`、`PORT=8000`、数据库和网页绝对路径、`AI_SERVICE_URL=http://127.0.0.1:8001`、64 位十六进制 `AI_KEY_ENCRYPTION_KEY`、三个随机初始口令 |
| `ai-service/.env` | `AI_MOCK=0` 使用真实模型。实例模板按 8001 端口监听回环。teacher 模式不在此文件写教师密钥 |
| 两份文件 | `AI_ROUTING_MODE=teacher`，同一个随机 `AI_SERVICE_TOKEN`。该令牌仅用于内部服务认证 |

不要在对外站点裸跑使用默认口令的 C 二进制。私下将初始密码交给对应负责人后立即改密，停用不需要的演示账号。先向密钥保管方备份主密钥及其版本，再给教师开通服务。

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now pi-ai-service@8001 ai-question-bank
sudo systemctl status pi-ai-service@8001 ai-question-bank --no-pager
curl -fsS http://127.0.0.1:8000/api/v1/health
sudo journalctl -u ai-question-bank -u pi-ai-service@8001 -n 40 --no-pager
```

### 3.2 反向代理与开放范围

安装 Nginx 后，将 `deploy/nginx/proxy_params_common.conf` 放在 `/etc/nginx/`，将 `deploy/nginx/ai-question-bank.conf` 作为 `http` 下的站点配置。先核对站点域名、根目录及端口，避免与已有默认站点冲突。模板监听 80，正式接入前在可信入口配置域名与 TLS 证书并将 HTTP 跳转到 HTTPS。外部只开放网页入口，保持 `/internal` 及其子路径返回 404，禁止直连 C、Pi、Redis 和查重端口。

```bash
sudo nginx -t && sudo systemctl reload nginx
# 将示例主机名替换为实际域名
curl -fsS https://bank.example.org/api/v1/health
curl -s -o /dev/null -w '%{http_code}\n' https://bank.example.org/internal/probe.js
```

## 4. 选配服务与变更

- [查重服务](duplicate-search.md)可在本机启动，按文档设置共享 `AI_DUPLICATE_TOKEN` 和 `duplicate_search`。默认仅本地规则。向量方式依据字符、同义词和数学写法，仍需教师判断。单机用 `--platform-config /绝对路径/platform.json`。
- [平台配置](ai-platform-delivery.md)由运维维护版本化 JSON。管理员只读。内置规则的拦截词和复核词默认均为空，应在对外开放投稿前按实际需求配置。示例文件启用了外部审核服务，服务未接入时会拒绝投稿。配置切换必须更新版本并同步重启所有 C 实例。凭据应以环境变量引用。
- [多实例](多实例部署.md)和 [Streams](internal-ai-queue.md)需一致的实例清单、Redis ≥ 6.2 和派发器。HTTP 模式保留完整分支功能，重启 Pi 后新的追问可能需从头开始，已有消息仍存 SQLite。当前 Streams 为线性会话。兼容的 platform CLI 授权见[授权说明](ai-access.md)。
- 改了 `.env` 要重启对应服务。升级前先[备份与恢复演练](ai-recovery-drill.md)，使用独立目录恢复副本，核实清单、主密钥版本和完整性。导出缓存可重新生成。回滚须同时使用旧代码、兼容数据副本及匹配的密钥，不直接覆盖现库。

## 5. 验收与排障

完整测试需要临时真实 Redis ≥ 6.2，Nginx 需要支持 `-e`、rewrite、gzip 和限流功能。已验证 Redis 7.4.2 与 Nginx 1.26.3。Ubuntu 22.04 默认软件源中的 6.0 和 1.18 可能无法运行这两类测试。可在独立测试目录准备兼容二进制并加入 PATH，无需更换系统服务。

```bash
make lint build test
# 单独重跑恢复演练
python3 -B scripts/verify_recovery.py
```

根目录测试包含用量核对、提取脚本、查重、单机启动隔离测试和恢复演练。最后一项使用新建临时库和随机测试凭证，执行授权、撤销、备份、恢复与重新登录，成功时可见 `old token = 401`、`data = OK`。它不会操作线上数据，也不会调用真实模型。正式发布后再用三个角色跑一轮[使用手册](user-guide.md)中的投稿、审核、对话和导出。

| 现象 | 检查与处理 |
|---|---|
| 页面能打开但不能登录 | 检查访问地址为 HTTP(S)、健康检查和反代路径，避免直接双击 HTML。核实初始口令是否已修改 |
| 题目显示 API 不可用 | 确认归属为有效教师，凭证已启用，教师及题目级开关均开启，模型名在目录内 |
| 服务返回 503 或模型超时 | 检查两端内部令牌、Pi 地址、模型连通性和队列。先查终态再决定是否重试，避免重复扣次 |
| PDF 中文为空或扫描结果异常 | 补装 CMap 与中文字体，检查 `tesseract --list-langs`，核对识别草稿中的公式、单位和答案 |
| 恢复后无法登录旧会话 | 恢复会注销旧会话，重新登录。若凭证解密失败，核对原主密钥和版本，避免直接重新初始化 |
