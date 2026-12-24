# 离线题目查重服务

`scripts/duplicate_search.py` 是 UC3-08 的可选本机查重服务。它使用 Python 3.9 及以上版本的标准库，无需下载模型或填写云服务 API Key。此服务只监听 `127.0.0.1`，只比较 C 后端随请求发送的候选，不读取数据库或私聊，不把题干写入日志或传给外部服务。

## 快速验证

先在仓库根目录执行测试。它会在本机随机空闲端口启动和关闭临时服务，检查中英文、数学符号、候选隔离、鉴权及输入上限。

```sh
python3 -B scripts/test_duplicate_search.py
```

以下 Bash 命令用于已构建 C 后端和 Pi 的本地开发环境。临时凭据由本机生成，C 和查重服务使用同一值。请在同一个终端中依次执行。

```bash
umask 077
export AI_DUPLICATE_TOKEN="$(python3 -c 'import secrets; print(secrets.token_urlsafe(32))')"
python3 -B scripts/duplicate_search.py --port 18349 &
search_pid=$!
trap 'kill "$search_pid" 2>/dev/null || true' EXIT
```

看到监听提示后，用标准库发送一份不含真实教学数据的请求。

```bash
python3 - <<'PY'
from http.client import HTTPConnection
import json, os
conn = HTTPConnection("127.0.0.1", 18349, timeout=2)
headers = {"Authorization": "Bearer " + os.environ["AI_DUPLICATE_TOKEN"],
           "Content-Type": "application/json"}
data = {"query": "Solve the linear equation: 2*x + 3 = 11.",
        "candidates": [{"question_id": 17, "content": "求解一元一次方程：2x + 3 = 11"},
                       {"question_id": 18, "content": "求三角形面积"}]}
conn.request("POST", "/semantic", json.dumps(data), headers)
res = conn.getresponse()
print(res.status, res.read().decode())
conn.close()
PY
```

预期输出为 `200 {"matches":[{"question_id":17,"score":1.0}]}`。单独检查可用性可请求 `GET /health`，携带同一 Bearer 凭据。

## 接入本地题库

以下命令从示例生成一个单独的测试配置，不覆盖任何已有平台文件。测试使用本地规则和模拟解题模型。生产环境请保留既有安全审核配置。

```bash
demo_dir="$(mktemp -d)"
python3 - "$demo_dir/platform.json" <<'PY'
import json, pathlib, sys
cfg = json.loads(pathlib.Path("deploy/ai-platform.example.json").read_text(encoding="utf-8"))
cfg["version"] = "duplicate-local-1"
cfg["duplicate_search"] = {"url": "http://127.0.0.1:18349/semantic",
                           "token_env": "AI_DUPLICATE_TOKEN"}
cfg["safety"] = {"mode": "rules", "flag_terms": ["复核示例"], "block_terms": ["拦截示例"]}
pathlib.Path(sys.argv[1]).write_text(json.dumps(cfg, ensure_ascii=False), encoding="utf-8")
PY
python3 scripts/run_local.py --state "$demo_dir" --platform-config "$demo_dir/platform.json"
```

1. 打开终端显示的题库地址。临时演示账号的密码由启动器写到该目录的 `local.json`，仅限本人查看。
2. 教师新建简答题「求解一元一次方程：2x + 3 = 11」，答案填 `4`。在「AI 参数与查重」把投稿查重改为「提醒后可确认」并保存。
3. 学生在「投稿」指定这位教师，选择简答题，输入 `Solve the linear equation: 2*x + 3 = 11.`，答案填 `4`。提交后查看候选及相似度。选择「确认继续投稿」或「返回修改」。打开「我的投稿」核对最终结果。
4. 改成「禁止重复」时相似题只能修改后重试。关闭查重后不调用本服务。修改建议默认排除原题。详细步骤见[投稿与审核](submissions.md)。
5. 按 Ctrl+C 停止本地题库。退出该终端时，上方设置的退出处理会停止本次启动的查重进程。临时目录包含演示库和凭据，请按测试数据保留要求管理。

## 常驻部署与回退

在每一台 C 后端所在主机上部署脚本。可将下面的内容保存为 `/etc/systemd/system/ai-question-bank-duplicate.service`，路径和用户按实际环境修改。

```ini
[Unit]
Description=Question bank local duplicate search
After=network.target

[Service]
User=www-data
EnvironmentFile=/etc/ai-question-bank/duplicate.env
ExecStart=/usr/bin/python3 -B /opt/ai-question-bank/scripts/duplicate_search.py --port 18349
Restart=on-failure
NoNewPrivileges=true
PrivateTmp=true
ProtectSystem=strict
ProtectHome=true

[Install]
WantedBy=multi-user.target
```

- 在仅管理员可读的 `duplicate.env` 中放置单独生成的 `AI_DUPLICATE_TOKEN`，取值为 32 至 256 个可打印的非空格 ASCII 字符。让 C 的 systemd 单元也加载该环境文件。无需将凭据放到平台 JSON、前端或 Pi 进程。
- 执行 `sudo systemctl daemon-reload` 和 `sudo systemctl enable --now ai-question-bank-duplicate.service`，从本机带鉴权检查健康接口。
- 在 C 的 `AI_PLATFORM_CONFIG_FILE` 所指 JSON 顶层加入 `"duplicate_search":{"url":"http://127.0.0.1:18349/semantic","token_env":"AI_DUPLICATE_TOKEN"}`，递增配置版本并重启各 C 实例。配置只在启动时加载。服务不需要外网端口或反向代理。
- 回退时先移除平台配置的 `duplicate_search` 字段，更新版本并重启 C，再停查重服务。这会保留 C 原有的本地字符匹配和教师查重策略。只停止已配置的服务会让启用查重的投稿返回 503。

## 算法与限制

服务对题干做 Unicode NFKC、英文大小写、常见运算符、指数及教学词组归一化。例如 `2x` 与 `2×x`，`x²` 与 `x^2`，以及「一元一次方程」与 `linear equation` 会得到一致的特征。英文按单词、中文按词表及单字切分，同时保留相邻词元对。在当前请求的查询和候选中计算平滑 IDF 和对数词频，强化数字及常用运算符，降低跨语言词序差异的影响，再计算 TF-IDF 文本向量余弦相似度。分数可能随候选集合变化。

该算法用于找出文字或公式表述相近的题目。它没有深度语义模型，也不执行代数化简、数学等价证明或任意语言翻译。高分仍需人工核对，尤其要注意题设条件、否定词、单位和常数。建议先使用提醒模式，根据实测误报决定是否禁止投稿。

- 服务仅返回分数达到 0.8 的候选，按分数降序、同分按题号升序，最多 20 条。C 会与本地结果合并去重，重新核实题号属于可见候选。页面显示的分数可能来自 C 本地匹配。
- 请求应为 UTF-8 JSON，包含 `query` 和 `candidates`，每个候选只含唯一正整数 `question_id` 和非空 `content`。请求体最多 2 MiB、候选最多 10,000 条，单个文本最多 65,536 个 UTF-8 字节。超限会拒绝整个请求。
- 401 表示凭据缺失或不一致，400 表示字段或候选非法，413 表示请求体超限，415 表示媒体类型错误。C 调用预算为 2 秒，超时、不可用或返回错误时，启用查重的投稿返回 503。服务按请求顺序处理，没有持久化索引，适合课程和小规模题库。大题库上线前应以真实候选规模验证请求体大小及延迟。
