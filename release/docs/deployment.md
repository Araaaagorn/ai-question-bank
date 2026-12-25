# AI+题库部署指引

适用单机 Linux x86-64 发行包。先看同目录的 [安装与停机重启实录](01-install.mp4)。应用未预置题目、试卷、账号、模型密钥或登录口令。安装时创建唯一的初始管理员。

视频前 45 秒为校验步骤示例及实际终端记录回放，随后在网页重新登录，核对原账号、题目和试卷。视频选用了自定义端口，本页命令默认用 8000、8001 和 8002。

## 1. 环境要求

| 环境 | 要求 |
|---|---|
| 系统 | 在 Ubuntu 22.04 LTS x86-64 验证。需要 glibc 2.35 或兼容环境。Windows 原生、macOS、ARM64 和 Alpine 不能直接运行这个包 |
| 运行库 | Python 3.9 以上及其 sqlite3 模块、SQLite ≥ 3.35、Node.js ≥ 22.19（推荐 24.x）、libmicrohttpd.so.12、libcurl.so.4、libcrypto.so.3、libargon2.so.1、CA 根证书、UTF-8 终端 |
| 主机 | 小规模起步建议 2 核、2 GB 内存、至少 1 GB 可用空间，另按题库、日志和备份规模留足空间。使用支持 SQLite WAL 和文件锁的本地持久磁盘 |
| 访问 | 默认仅监听 127.0.0.1。题库、AI、查重分别为 8000、8001、8002。端口可改，需三个不同的空闲端口。教师调用模型时服务器需能以 HTTPS 访问供应商 |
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

## 2. 全新安装

将压缩包与同名 `.sha256` 从可信渠道复制到同一目录。校验文件只能检查内容是否与发布的摘要一致。以安装用户从该目录执行，示例选用 `$HOME/aqb`，必须是尚不存在的目录。SSH 安装请使用交互终端（`ssh -t`）。

```bash
pkg=ai-question-bank-1.0.0-rc.1-linux-x86_64
sha256sum -c "$pkg.tar.gz.sha256" &&
tar -xzf "$pkg.tar.gz" &&
cd "$pkg" &&
./install.sh --check &&
./install.sh --prefix "$HOME/aqb"
```

如有冲突，在预检和安装两条命令中都追加 `--port 8100 --ai-port 8101 --search-port 8102`。若 Node 未加入 PATH，同时传 `--node /opt/node/bin/node`。不传 `--prefix` 时默认安装到 `~/.local/share/ai-question-bank-app`。

依次输入管理员账号、密码和确认密码。账号 1–50 个可见字符，首尾不留空白。密码至少 12 个字符，含英文字母和数字，不能与账号相同，最多 512 字节。密码不回显，不写入启动参数或配置文件，数据库保存 Argon2id 摘要。妥善保管口令。安装中断或输入不符不会发布半成品站点。新装不需要模型密钥。

```bash
cd "$HOME/aqb"
./bankctl start
./bankctl status
curl -fsS http://127.0.0.1:8000/api/v1/health
```

本机访问 <http://127.0.0.1:8000/>。若在远程服务器安装，可在本人电脑另开终端执行 `ssh -N -L 127.0.0.1:8000:127.0.0.1:8000 用户名@服务器`。保持连接再打开上述地址。管理员首次登录检查「用户管理」只有本人，题库为空。接下来按[使用指引](user-guide.md)开通教师账号。公开站点上线前应确认允许学生自由注册。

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
| `etc/settings.json` | Node 路径、端口、学生每日次数、转赠开关和参考单价 |
| `etc/platform.json` | 供应商、规则、查重地址和教学模板。提交变更时同时更新 version 字段。不得写入真实 API Key |
| `logs/`、`run/`、`backups/` | 后台运行日志、控制套接字与锁、手动或升级前备份 |
| `scripts/`、`docs/` | 日常运维工具、部署和教学资料 |

停止服务再编辑配置，修改后重启。每日次数和参考单价只接受整数，范围分别为 1–10000 和 0–100000。保持安装目录及私有子目录 700、配置文件和数据库 600。变更查重端口需同步修改 `settings.json` 的 `search_port` 和 `platform.json` 的 `duplicate_search.url`。默认教师模式、HTTP 传输，本地查重随服务运行。学生每天每教师默认 20 次，`donations` 默认 false，`micro_cny_per_token` 为 0 时禁用金额预算。开启前按站点策略设置整数微元单价。参考预算不等同于供应商账单。

站点默认使用 DeepSeek 兼容接口。教师自行绑定密钥。审核的禁用词和复核词初始为空，公开使用前按需求填写 `safety.block_terms` 和 `safety.flag_terms` 并实际验证。没有自动配置域名、证书或外部审核。

向学生开放时，只代理题库端口。把以下内容放入已配置证书与域名的 Nginx HTTPS server 块中。学校可在代理层限制来源、请求频率与上传大小。禁止对外开放 AI、查重及内部管理路径。

```nginx
location = /internal { return 404; }
location ^~ /internal/ { return 404; }
location / {
    proxy_pass http://127.0.0.1:8000;
    proxy_set_header Host $host;
    proxy_set_header X-Forwarded-Proto https;
    proxy_read_timeout 120s;
    client_max_body_size 10m;
}
```

发布前运行 `sudo nginx -t`，确认配置正确再重载。检查公开地址下的 /api/v1/health 可用、/internal/probe 返回 404，实际走一遍注册、出题、下载。请勿关闭证书校验。

## 5. 备份、升级与恢复

建议首次启动服务确认健康后制作快照。每次指定新目录，备份不包含主密钥。将版本包、快照和私有配置分别保管到受保护的异地介质。避免将明文密钥与快照混放。

```bash
cd "$HOME/aqb"
./bankctl backup "$HOME/aqb-snapshot-01"
./bankctl verify
```

升级时校验并解压新版，先在原站确认没有进行中的任务，再从新版解压目录执行。已有版本会在切换前保留快照和旧程序。同一版本重复升级只做校验。升级前务必先独立备份并确认磁盘空间。

```bash
./install.sh --prefix "$HOME/aqb" --upgrade --check &&
"$HOME/aqb/bankctl" stop &&
./install.sh --prefix "$HOME/aqb" --upgrade &&
"$HOME/aqb/bankctl" start &&
"$HOME/aqb/bankctl" verify
```

恢复必须使用未占用的新目录。以下命令在解压目录运行，另选三个端口并保留原站。请将配置路径改为可信备份的实际路径。原主密钥用于恢复教师凭据，内部服务令牌会重新生成。原站上仍在进行的操作不会同步到副本。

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
- AI 无法调用时确认题目属于教师、已配置并启用凭据、额度足够且节点能访问供应商。健康检查只验证本机服务，不能代替真实模型验证。
- 迁移或退役前先完成恢复演练。停服后如需删除旧程序，保留完整数据、快照和密钥，确保其他站点不依赖旧路径。
