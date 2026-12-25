# AI+题库部署指引

适用单机 Linux x86-64 发行包。先看同目录的 [安装与停机重启实录](01-install.mp4)。应用未预置题目、试卷、账号、模型密钥或登录口令。安装时创建唯一的初始管理员。

视频演示安装、启动和重启后的数据核对。本页示例使用默认端口 8000、8001 和 8002。如已自定义端口，请在命令和网址中一并替换。

## 1. 环境要求

| 环境 | 要求 |
|---|---|
| 系统 | 在 Ubuntu 22.04 LTS x86-64 验证。需要 glibc 2.35 或兼容环境。Windows 原生、macOS、ARM64 和 Alpine 不能直接运行这个包 |
| 运行库 | Python 3.9 以上及其 sqlite3 模块、SQLite ≥ 3.35、Node.js ≥ 22.19（推荐 24.x）、libmicrohttpd.so.12、libcurl.so.4、libcrypto.so.3、libargon2.so.1、CA 根证书、UTF-8 终端 |
| 主机 | 小规模起步建议 2 核、2 GB 内存、至少 1 GB 可用空间，另按题库、日志和备份规模留足空间。使用支持 SQLite WAL 和文件锁的本地持久磁盘 |
| 访问 | 默认仅监听 127.0.0.1。题库、AI、查重分别为 8000、8001、8002。需要三个不同的空闲端口。教师调用模型时服务器需能以 HTTPS 访问供应商 |
| 局域网模式 | 需 Nginx 1.18 或以上、服务器网卡上的私有 IPv4 地址，建议安装 iproute2 自动识别地址和网段。仅在所选地址上额外监听题库端口 |
| 客户端 | 更新版 Chrome、Edge、Firefox 或 Safari。转赠要求 HTTPS 或本地安全上下文、Web Locks 与浏览器存储。DOCX 自动读取依赖浏览器解压支持 |
| 可选 | 对外服务使用 HTTPS 反向代理。PDF 提取和中文 OCR 依赖 Poppler、Tesseract 与中文数据。开机自动运行示例使用 systemd |

使用专门的普通 Linux 用户操作。安装程序不需要 root，不会安装系统软件、修改防火墙或自动启动常驻服务。服务器只需运行库，不用 Git、编译器、npm、Redis 或互联网安装 JS 依赖。

在 Ubuntu 22.04 上由系统管理员补齐依赖。在主机上另行准备满足版本要求的官方 [Node.js Linux x64 发行版](https://nodejs.org/en/download) 或系统管理的 Node。不要依赖 Ubuntu 22.04 的默认 Node 版本。

```bash
sudo apt-get update
sudo apt-get install -y python3 curl ca-certificates libmicrohttpd12 libcurl4 libsqlite3-0 libssl3 libargon2-1
uname -m
python3 -c 'import sys,sqlite3; print(sys.version, sqlite3.sqlite_version)'
node --version
```

若选择局域网访问，在服务器上补齐以下依赖。安装系统软件包可能启动系统默认的 Nginx 服务，请先检查既有站点和端口。题库使用由 `bankctl` 管理的独立 Nginx 进程，无需修改系统 Nginx 配置或以 root 身份运行题库。

```bash
sudo apt-get install -y nginx-core iproute2
nginx -v
ip -br -4 addr
```

## 2. 全新安装

将压缩包与同名 `.sha256` 从可信渠道复制到同一目录。校验文件只能检查内容是否与发布的摘要一致。以安装用户从该目录执行，示例选用 `$HOME/aqb`，必须是尚不存在的目录。SSH 安装请使用交互终端（`ssh -t`）。

```bash
pkg=ai-question-bank-1.0.0-rc.2-linux-x86_64
sha256sum -c "$pkg.tar.gz.sha256" &&
tar -xzf "$pkg.tar.gz" &&
cd "$pkg" &&
./install.sh --check &&
./install.sh --prefix "$HOME/aqb"
```

如有冲突，在预检和安装两条命令中都追加 `--port 8100 --ai-port 8101 --search-port 8102`。若 Node 未加入 PATH，同时传 `--node /opt/node/bin/node`。不传 `--prefix` 时默认安装到 `~/.local/share/ai-question-bank-app`。

### 选择访问方式

在 `访问方式 [1]：` 提示处选择。预检 `--check` 默认按本机模式检查，不会询问或写入站点。

| 选择 | 安装时的操作 | 启动后的访问地址 |
|---|---|---|
| 1 仅本机 | 直接回车 | 服务器本机打开 `http://127.0.0.1:8000/`。其他电脑可用 SSH 隧道 |
| 2 局域网 | 输入 `2`，确认服务器网卡地址和允许访问的客户端网段 | 允许的电脑使用服务器的局域网地址，例如 `http://192.168.1.20:8000/`。本机地址仍可用 |

局域网仅用于可信网络。HTTP 明文传输密码、登录令牌和业务数据。管理账号、填写模型密钥或处理敏感资料时使用 SSH 隧道或 HTTPS。面向多班级或不受信任的网络时，建议使用本机模式并按第 4 节配置 HTTPS。

选择局域网时，先核对自动识别的地址，尤其是有多个网卡、容器网络或 VPN 时。**监听地址**必须是服务器网卡实际持有的私有 IPv4 地址，如 `192.168.1.20`。**允许列表**决定哪些来源可以连接该地址。服务器自身始终允许，交互默认值为所选网卡的本地网段。若无法检测网段，默认仅允许该服务器地址。通过 SSH 安装时，连接 SSH 的电脑不会自动加入允许列表。

| 允许列表输入 | 适用范围 |
|---|---|
| `192.168.1.0/24` | 允许一个网段。CIDR 必须填写网络地址，例如把 `192.168.1.20/24` 改为 `192.168.1.0/24` |
| `192.168.1.0/24,10.2.3.4` | 再允许指定电脑。可填任意 IPv4 地址或 CIDR，单个地址等同于 `/32` |
| `private` | 允许全部三个私有网段 `10.0.0.0/8`、`172.16.0.0/12`、`192.168.0.0/16`。校园网或 VPN 内可能包含大量陌生设备 |
| `all` | **取消来源限制**。必须单独填写，不能与其他条目混用，也不接受 `0.0.0.0/0`。任何能路由到该入口的设备都能打开登录页和注册学生账号。只在已由外层网络控制访问的环境使用 |

允许列表可以用逗号分隔，命令行也可以重复传入 `--allow`。只添加需要的来源。跨网段时需有可达的路由。经过 NAT 后，请填写服务器实际看到的出口地址。同一出口下的其他用户也可能获准访问。`all` 不改变监听地址，不会自动修改防火墙、配置公网映射或启用加密。

若希望从预检起明确指定访问方式，可以用以下两条命令代替上面的预检和安装步骤。请替换示例地址。可重复传入 `--allow`，也可在两条命令中追加 `--nginx /opt/nginx/sbin/nginx` 指定可执行文件。仅本机模式使用 `--access local`，省略局域网参数。

```bash
./install.sh --check --access lan --lan-ip 192.168.1.20 \
  --allow 192.168.1.0/24 --allow 10.2.3.4/32 &&
./install.sh --prefix "$HOME/aqb" --access lan --lan-ip 192.168.1.20 \
  --allow 192.168.1.0/24 --allow 10.2.3.4/32
```

### 创建管理员并启动

依次输入管理员账号、密码和确认密码。账号 1–50 个可见字符，首尾不留空白。密码至少 12 个字符，含英文字母和数字，不能与账号相同，最多 512 字节。密码不回显，不写入启动参数或配置文件，数据库保存 Argon2id 摘要。妥善保管口令。安装中断或输入不符不会发布半成品站点。新装不需要模型密钥。

```bash
cd "$HOME/aqb"
./bankctl start
./bankctl status
curl -fsS http://127.0.0.1:8000/api/v1/health
```

局域网模式下，在一台允许的电脑上打开 `bankctl status` 显示的局域网网址，确认登录页可加载。服务器如启用了防火墙，仅允许可信来源连接指定网卡的题库 TCP 端口。AI 和查重只在服务器回环地址提供服务，勿对外开放 8001、8002 或 `/internal` 路径。

管理员首次登录检查「用户管理」只有本人，题库为空。接下来按[使用指引](user-guide.md)开通教师账号。上线前应确认允许学生自由注册。远程管理建议使用第 4 节的 SSH 隧道或 HTTPS 入口。

## 3. 停机、重启和自动运行

在安装目录运行。后台启动后可退出安装终端。正常关机前建议先停止写入、等待正在生成的任务结束，再停服。

```bash
./bankctl stop
./bankctl start
./bankctl restart
./bankctl verify
./bankctl version
```

停止服务保留账号、密码摘要、题库、试卷、审核、额度、讨论记录与教师加密凭证。重新开机后以同一用户运行安装目录中的 `./bankctl start`。严禁通过重新安装来启动。普通重启后未到期的会话可能保留，恢复备份后须重新登录。HTTP 模式的进行中任务与即时推理上下文可能丢失，先核对任务状态和用量再重试。

若要随系统启动，先停止手动实例。以下为可选的用户级 systemd 服务，路径假设安装在 `$HOME/aqb`。如选择其他目录，请改动 ExecStart。启用 lingering 需要对应管理权限和站点允许。

```bash
cd "$HOME/aqb"
./bankctl stop
mkdir -p "$HOME/.config/systemd/user"
cat >"$HOME/.config/systemd/user/aqb.service" <<'UNIT'
[Unit]
Description=AI Question Bank
After=network.target

[Service]
Type=simple
ExecStart=%h/aqb/bankctl run
Restart=on-failure
RestartSec=5
TimeoutStopSec=45
UMask=0077
NoNewPrivileges=yes

[Install]
WantedBy=default.target
UNIT
systemctl --user daemon-reload
systemctl --user enable --now aqb.service
sudo loginctl enable-linger "$USER"
systemctl --user status aqb.service
```

此后用 `systemctl --user stop aqb.service` 和 `systemctl --user start aqb.service` 管理。同一实例只选一种启动方式。查看日志可用 `journalctl --user -u aqb.service`。

## 4. 目录、网络与配置

| 路径 | 内容 |
|---|---|
| `current`、`versions/` | 运行程序版本。网页只来自该版本的 web 子目录，禁止把整个安装目录作为网站根目录 |
| `data/bank.db` | 主库，包含持久业务数据。运行中可能同时存在 -wal、-shm 文件，不可单独复制或清除 |
| `etc/keys.json` | 本机生成的主密钥与内部令牌。文件权限 600，独立离线保管。遗失后可能无法解密教师凭据 |
| `etc/settings.json` | 访问方式、监听地址、允许网段、Nginx 和 Node 路径、端口、学生每日次数、转赠开关和参考单价 |
| `etc/platform.json` | 供应商、规则、查重地址和教学模板。提交变更时同时更新 version 字段。不得写入真实 API Key |
| `logs/`、`run/`、`backups/` | 后台运行日志、控制套接字与锁、手动或升级前备份 |
| `scripts/`、`docs/` | 日常运维工具、部署和教学资料 |

停止服务再编辑配置，修改后重启。每日次数和参考单价只接受整数，范围分别为 1–10000 和 0–100000。保持安装目录及私有子目录 700、配置文件和数据库 600。变更查重端口需同步修改 `settings.json` 的 `search_port` 和 `platform.json` 的 `duplicate_search.url`。默认教师模式、HTTP 传输，本地查重随服务运行。学生每天每教师默认 20 次，`donations` 默认 false，`micro_cny_per_token` 为 0 时禁用金额预算。开启前按站点策略设置整数微元单价。参考预算不等同于供应商账单。

站点默认使用 DeepSeek 兼容接口。教师自行绑定密钥。审核的禁用词和复核词初始为空，公开使用前按需求填写 `safety.block_terms` 和 `safety.flag_terms` 并实际验证。没有自动配置域名、证书或外部审核。

### 切换访问方式或更换地址

在安装目录停服后执行 `./bankctl access` 可交互修改。也可用下面的命令直接切换，地址和网段按实际情况填写。要关闭局域网入口，将中间一条命令换成 `./bankctl access --access local`。如使用 systemd，请用第 3 节的 systemctl 命令停服、启动。

```bash
cd "$HOME/aqb"
./bankctl stop &&
./bankctl access --access lan --lan-ip 192.168.1.20 --allow 192.168.1.0/24 &&
./bankctl start &&
./bankctl status
```

重启会沿用已保存的地址。建议为服务器固定地址或设置 DHCP 地址保留。网卡地址变化后，请重新选择地址，核对允许列表与防火墙，并把新网址告知用户。切换访问方式无需重新安装或重建数据库。

### 个人使用或管理站点 · SSH 本地转发

两种模式都保留服务器回环入口。需要有服务器 SSH 登录和 TCP 转发权限。在自己电脑执行以下命令，替换用户名和服务器名。首次连接须向服务器管理员核对主机指纹。

```bash
ssh -N -o ExitOnForwardFailure=yes -o ServerAliveInterval=30 \
  -L 127.0.0.1:18000:127.0.0.1:8000 user@bank-host
```

保持终端连接，在该电脑浏览器打开 `http://127.0.0.1:18000/`。前半段指定自己电脑的回环端口，如已占用可改为 18001。后半段指定从服务器连接的题库地址。按 Ctrl+C 关闭隧道。无需向其他设备开放 18000。浏览器通常将本机回环地址和有效 HTTPS 站点视为安全上下文，局域网 HTTP 地址可能无法使用 Web Locks 和额度转赠。

### 多人使用 · 同机 Nginx HTTPS 反向代理

让浏览器访问 `https://bank.example.org/`，由系统 Nginx 将请求转到本机 `127.0.0.1:8000`。建议先选仅本机模式，避免留下明文入口。独立 HTTPS 代理有自己的来源规则，题库的 `--allow` 只控制题库自带的局域网入口。

1. 在 DNS 中把站点域名的 A 记录指向代理机可达的 IPv4 地址。此示例仅监听 IPv4。部署 IPv6 前请先核对监听、来源规则和防火墙，再发布 AAAA 记录。建议为题库使用独立域名，网页和 API 依赖站点根路径。
2. 向可信证书机构申请覆盖该域名的证书，准备证书链和私钥，限制私钥读取权限，并安排续期和重载。内网证书需让客户端信任相应根证书。只向预期用户开放代理机的 TCP 443，保留管理所需的 SSH 入口。无需开放 8000、8001、8002。若另有域名验证或重定向需求，再按需配置 80。
3. 在 Ubuntu 上运行 `sudo apt-get install -y nginx-core` 安装系统 Nginx，确认其 `http` 块加载 `/etc/nginx/conf.d/*.conf`。检查现有站点，避免使用重复的域名或同名上游。用 `sudoedit /etc/nginx/conf.d/aqb.conf` 写入下列完整配置，替换域名、证书路径、来源范围和题库端口。

```nginx
upstream aqb_backend {
    server 127.0.0.1:8000;
}

server {
    listen 443 ssl;
    server_name bank.example.org;
    ssl_certificate     /etc/nginx/tls/bank.example.org/fullchain.pem;
    ssl_certificate_key /etc/nginx/tls/bank.example.org/privkey.pem;
    ssl_protocols TLSv1.2 TLSv1.3;

    allow 127.0.0.1;
    allow 192.168.1.0/24;
    deny all;

    client_max_body_size 10m;
    proxy_http_version 1.1;
    proxy_set_header Connection "";
    proxy_set_header Host $host;
    proxy_set_header X-Real-IP $remote_addr;
    proxy_set_header X-Forwarded-For $remote_addr;
    proxy_set_header X-Forwarded-Proto $scheme;
    proxy_read_timeout 120s;
    proxy_buffering off;

    location = /           { proxy_pass http://aqb_backend/; }
    location = /index.html { proxy_pass http://aqb_backend/index.html; }
    location ^~ /js/       { proxy_pass http://aqb_backend/js/; }
    location ^~ /css/      { proxy_pass http://aqb_backend/css/; }
    location ^~ /vendor/   { proxy_pass http://aqb_backend/vendor/; }
    location ^~ /api/v1/   { proxy_pass http://aqb_backend/api/v1/; }
    location /             { return 404; }
}
```

此示例假设浏览器直接连接 Nginx，由代理覆盖来源头。若前面还有负载均衡器，先配置可信代理地址，再按实际来源限制访问。在 `deny all` 前可增加多行 `allow`。确需公开站点时才移除全部来源规则，并另行安排注册管理、限流与监控。规则按顺序匹配，详见 [Nginx 来源控制](https://nginx.org/en/docs/http/ngx_http_access_module.html) 和 [反向代理指令](https://nginx.org/en/docs/http/ngx_http_proxy_module.html)。

检查配置后启用系统代理。以下命令适用于 Ubuntu 的系统级 Nginx，题库本身仍由原安装用户管理。

```bash
sudo nginx -t &&
sudo systemctl enable --now nginx &&
sudo systemctl reload nginx
```

在一台允许的电脑上将下列域名替换为实际域名。主页与健康接口应成功，最后两次请求应分别返回 404。用浏览器再核对证书、登录、出题和下载。不要关闭证书验证。

```bash
site=https://bank.example.org
curl -fsS -o /dev/null "$site/"
curl -fsS "$site/api/v1/health"
curl -sS -o /dev/null -w '%{http_code}\n' "$site/internal/probe"
curl -sS -o /dev/null -w '%{http_code}\n' "$site/etc/settings.json"
```

### 代理与题库分属两台机器

可以将上面的两种方案组合。由**代理机**发起 SSH 连接到**题库机**。题库机保持仅本机模式。DNS 和证书仍配置在代理机一侧。

```text
浏览器 → 代理机 HTTPS 443 → 代理机 127.0.0.1:18000 → SSH 隧道 → 题库机 127.0.0.1:8000
```

在代理机以专用普通用户执行上面的 SSH 转发命令，目标填题库机。另开终端运行 `curl -fsS http://127.0.0.1:18000/api/v1/health` 确认隧道可用。在 HTTPS 配置中仅将 `upstream aqb_backend` 内的 `server 127.0.0.1:8000;` 改为 `server 127.0.0.1:18000;`。重新检查、重载并验证。长期运行时，建议用服务管理器守护 SSH 连接并在断线后重连，将专用 SSH 密钥的转发目标限制为题库机的回环题库端口。

## 5. 备份、升级与恢复

`./bankctl verify` 检查安装文件、依赖、访问配置、数据库完整性和外键，并用正式服务的只读检查确认核心表、管理员记录和教师凭据。升级前也会执行这些检查。备份前和恢复到新目录前会核对数据库能否通过正式服务的基础检查。若检查失败，请保留原目录、密钥和快照，先查明原因，勿手动补建空表。

建议首次启动服务确认健康后制作快照。每次指定新目录，备份不包含主密钥。将版本包、快照和私有配置分别保管到受保护的异地介质。避免将明文密钥与快照混放。

```bash
cd "$HOME/aqb"
./bankctl backup "$HOME/aqb-snapshot-01"
./bankctl verify
```

升级保留原访问方式。旧版未设置时仍仅限本机，升级后可按第 4 节开启局域网。校验并解压新版，先在原站确认没有进行中的任务，再从新版解压目录执行。已有版本会在切换前保留快照和旧程序。同一版本重复升级只做校验。升级前务必先独立备份并确认磁盘空间。

```bash
./install.sh --prefix "$HOME/aqb" --upgrade --check &&
"$HOME/aqb/bankctl" stop &&
./install.sh --prefix "$HOME/aqb" --upgrade &&
"$HOME/aqb/bankctl" start &&
"$HOME/aqb/bankctl" verify
```

恢复必须使用未占用的新目录。恢复默认仅限本机，不询问访问方式。核对数据后再按第 4 节开启局域网。以下命令在解压目录运行，另选三个端口并保留原站。请将配置路径改为可信备份的实际路径。原主密钥用于恢复教师凭据，内部服务令牌会重新生成。原站上仍在进行的操作不会同步到副本。

```bash
./install.sh --prefix "$HOME/aqb-restored" --restore "$HOME/aqb-snapshot-01" \
  --keys "$HOME/aqb/etc/keys.json" --settings "$HOME/aqb/etc/settings.json" \
  --port 8100 --ai-port 8101 --search-port 8102 &&
"$HOME/aqb-restored/bankctl" start &&
"$HOME/aqb-restored/bankctl" verify
```

用备份时有效的账号密码重新登录，核对题目、试卷及教师配置后再决定是否切换反向代理。回滚时使用匹配版本的安装包、快照和密钥。同机多个站点不得共享数据目录。此流程只接收正式版快照，不支持直接导入开发数据库。

## 6. 排障

- 预检失败时逐项检查 `node --version`、`ldd bin/bank-server` 和 `ldd bin/credential-check`。安装文件校验失败时重新获取可信安装包。
- 服务无法启动时检查 `logs/service.log`、端口、目录权限、配置 JSON 和磁盘空间。缺库、缺密钥或凭据无法解密时先核实持久卷挂载和备份，切勿新建空库替代。
- 部分旧版 Nginx 会在读取站点配置之前尝试打开系统日志。若仅有 `/var/log/nginx/error.log` 权限提示，先用 `./bankctl status` 和实际网址确认是否正常。不要为此开放系统日志权限，也不要用 root 运行题库。
- 本机能打开、其他电脑连接超时时，用 `./bankctl status` 和 `ip -br -4 addr` 核对局域网地址，再检查路由、防火墙和无线网络客户端隔离。SSH 别名未必能在浏览器解析，优先使用显示的 IP 地址。收到 403 时，请核对服务器看到的客户端来源地址是否在允许列表内。
- 域名打不开时核对 DNS 解析、证书域名、证书链和客户端时间。若出现系统默认页，检查 `server_name` 及配置是否已加载。站点根路径或 API 返回 404 时，检查代理是否保留原路径。
- 代理返回 502 时，先在代理机访问上游的健康接口，同机检查 8000，异机检查 18000 和 SSH 连接。504 需检查上游响应时间与代理超时。413 需核对上传文件大小和应用、代理两侧的请求上限。查看系统代理错误可用 `sudo journalctl -u nginx` 和 `/var/log/nginx/error.log`。
- AI 无法调用时确认题目属于教师、已配置并启用凭据、额度足够且节点能访问供应商。健康检查只验证本机服务，不能代替真实模型验证。
- 迁移或退役前先完成恢复演练。停服后如需删除旧程序，保留完整数据、快照和密钥，确保其他站点不依赖旧路径。
