# 环境部署指南（课程服务器，C 技术栈）

> 当前版本首次安装、教师自管 API、完整回归与常驻服务请先阅读[部署与维护](deployment.md)。下文保留早期开发环境配置与运维细节。

以 **Ubuntu/Debian** 为例；CentOS（dnf/yum）等价命令见 `scripts/install_env.sh`。

## 1. 系统级依赖

```bash
# 检查当前环境缺什么（只读）
bash scripts/check_env.sh

# 安装系统依赖（需 sudo）：gcc / make / libmicrohttpd-dev / libcurl4-openssl-dev / libsqlite3-dev
sudo bash scripts/install_env.sh
```

要求：**gcc（支持 C11）、make、git、pkg-config**，以及三个开发库：
`libmicrohttpd`（HTTP 服务）、`libcurl`（AI API 调用）、`sqlite3`（存储）。

## 2. 克隆与构建

```bash
git clone <远程仓库地址> ai-question-bank
cd ai-question-bank

make build          # 编译 server/ai-question-bank-server
make test           # 冒烟测试（自动启动服务并验证健康检查 + 静态页）
```

## 3. 配置服务端

服务端通过环境变量读取配置，默认值见 `server/src/config.c`：

```bash
# 方式一：export（开发调试）
export PORT=8000
export AI_SERVICE_URL=http://127.0.0.1:8001
export AI_SERVICE_TOKEN=<与 Pi 一致的内部凭证>
make -C server run

# 方式二：.env 文件（生产，配合 systemd EnvironmentFile）
cp server/.env.example server/.env
# 编辑 server/.env：PORT / DATABASE_PATH / WEB_ROOT / AI_SERVICE_URL / AI_SERVICE_TOKEN / AI_KEY_ENCRYPTION_KEY
```

C 后端只访问内部 Pi 服务；模型变量 `AI_API_BASE_URL` / `AI_MODEL` / `AI_API_KEY` **仅配置在 Pi 服务环境**（`ai-service/.env`），C 不读取这些变量。默认 `AI_ROUTING_MODE=teacher` 模式下 Pi 无需全局 `AI_API_KEY`，教师 API Key 由 C 加密托管；仅显式 `platform` 兼容模式才在 Pi 环境配置平台 Key。

生产环境务必：

- 配置 C 与 Pi 一致的 `AI_SERVICE_TOKEN`（内部服务凭证，与用户 token、模型 Key 相互独立）；
- 教师模式加密主密钥 `AI_KEY_ENCRYPTION_KEY` 单独备份（丢失后旧密文不可恢复）；
- 数据库文件（`server/data/`）已被 `.gitignore` 排除，注意定期备份。

## 4. 运行与验证

```bash
make -C server run    # 前台运行（Ctrl+C 停止）
curl http://<服务器IP>:8000/api/v1/health   # 应返回 {"status":"ok"}
curl http://<服务器IP>:8000/                # 应返回前端首页 HTML
```

## 5. 生产部署（systemd）

示例服务文件 `deploy/systemd/ai-question-bank.service`，按实际路径调整后：

```bash
sudo cp deploy/systemd/ai-question-bank.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now ai-question-bank
systemctl status ai-question-bank          # 查看运行状态
journalctl -u ai-question-bank -f          # 查看日志
```

## 6. nginx 前置：静态资源卸载与接口限流（T1-H / T3-C）

生产环境建议在 C 服务前置 nginx：静态文件由 nginx 直出（不再占用 MHD 唯一
请求线程），`/api/v1/*` 反代到 C 服务，并按 IP 对登录/对话接口限速。
配置与拓扑见 `deploy/nginx/ai-question-bank.conf`（含注释）。

```bash
# 1) 安装
sudo apt-get install -y nginx

# 2) 复制两份配置（conf 里的 root 路径按实际部署修改！）
sudo cp deploy/nginx/ai-question-bank.conf /etc/nginx/conf.d/ai-question-bank.conf
sudo cp deploy/nginx/proxy_params_common.conf /etc/nginx/proxy_params_common.conf
sudo vim /etc/nginx/conf.d/ai-question-bank.conf   # root /opt/ai-question-bank/web → 实际路径

# 3) 语法检查并生效
sudo nginx -t && sudo systemctl reload nginx

# 4) 验证：静态 200、API 经代理 200、限流生效（快速请求出现 429）
curl -I http://<服务器IP>/                         # 200，Cache-Control: no-cache
curl -I http://<服务器IP>/js/api.js                # 200，max-age=300 协商缓存
curl http://<服务器IP>/api/v1/health               # {"status":"ok"}
python3 scripts/bench_static.py --url http://<服务器IP> --scenario rate --concurrency 8
```

要点：

- **C 服务只保留内网可达**：8000 端口用防火墙限制仅本机/内网访问，外部入口统一走 nginx 80。
- **压测对比**（对接 `docs/压测基线报告.md` 的 T0-1 基线）：
  ```bash
  python3 scripts/bench_static.py --url http://127.0.0.1:8000 --scenario static --concurrency 16 --duration 10   # 直连基线
  python3 scripts/bench_static.py --url http://127.0.0.1:80   --scenario static --concurrency 16 --duration 10   # nginx 直出
  python3 scripts/bench_static.py --url http://127.0.0.1:80   --scenario health --concurrency 16 --duration 10   # API 经代理回退检查
  ```
- **限流阈值**（登录 2r/s、对话 5r/s、其余 API 20r/s、单 IP 64 连接）在 conf
  顶部集中定义，按压测结果调整；命中返回 429，前端 `chat.js` 已有友好文案。
- **熔断（T3-C 后半）**：模型服务 429/5xx 的 circuit breaker 属后端实现，
  依赖 T1-F 线程池落地，本配置不含。

## 7. 常见问题

| 现象 | 处理 |
| --- | --- |
| `gcc`/`make` 不存在 | `sudo apt install build-essential` |
| `microhttpd.h` 找不到 | `sudo apt install libmicrohttpd-dev` |
| `curl/curl.h` 找不到 | `sudo apt install libcurl4-openssl-dev` |
| `sqlite3.h` 找不到 | `sudo apt install libsqlite3-dev` |
| 编译报错含 `undeclared` | 检查 `server/Makefile` 的 `SRCS` 是否登记了新源文件 |
| 服务器无法访问 8000 端口 | 检查防火墙/安全组放行 |
| 前端页面 404 | 确认 `WEB_ROOT` 指向 `web/`（默认 `../web`，需在 `server/` 目录下运行） |
| CI 检查名与分支保护 contexts 不一致 | `gh pr checks <PR号>` 查看后用实际名更新 `scripts/branch_protection.json` |

## M/O/T3-B 运维

新增Redis≥6.2与Python运维进程，完整测试还需nginx（CI已安装），配置及systemd模板见 [ai-platform-delivery.md](ai-platform-delivery.md)。nginx站点明确拒绝/internal/；公网只开放代理入口，控制端口限制在本机/受信内网。定时备份、主密钥分渠道保管和隔离恢复验收见 [ai-recovery-drill.md](ai-recovery-drill.md)。
