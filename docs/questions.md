# 题库检索、编辑与批量导入

## 从题目列表开始

1. 输入题干或解析中的关键词，按回车或点「搜索」。可以叠加题型、知识点、标签、难度，然后按题号正序或倒序翻页。列表默认新题在前，点击题干进入详情。学生可提交修改建议，教师和管理员可管理题目。
2. 教师或管理员点「批量导入」。选择 Word .docx、UTF-8 编码的 .md、.txt 或 .tex，也可直接粘贴文本。「填入示例」提供两道题。「预览校验」只做检查，按题序显示结果与原因。直接改原文，再次预览。
3. 检查题干、选项、答案、解析等，点「确认导入」只写入预览通过的题。若有错误，建议先全部改好，也可以只导入正确项，记下错误题号，下一批只带修正的失败题。网络中断时先检索核实，避免重复创建。
4. Word .docx 可用支持 DecompressionStream 的现代浏览器直接选择，浏览器只在本机读取正文并生成 Markdown 草稿。按「1.」「2、」「第3题」等题号开头的段落分题，将选项和答案分别放在独立段落最可靠。自动编号、公式对象、图片、页眉页脚可能丢失，需人工核对。
5. PDF、图片及浏览器不能读取的 Word 文件可按下方「本地提取」转成 Markdown。识别阶段不需要 API，也不会连接题库。预览时草稿文字才会通过登录会话发给当前题库。

### 本地提取

在存有文件的电脑上进入项目根目录。Python 3.9+ 可直接读取 .docx 正文。PDF 需要 Poppler，图片和扫描页需要 Tesseract 及中英文语言包。Ubuntu 可运行以下命令。

~~~sh
sudo apt install poppler-utils tesseract-ocr tesseract-ocr-chi-sim tesseract-ocr-eng
python3 scripts/extract_questions.py 练习.docx -o 练习.md
python3 scripts/extract_questions.py 试卷.pdf -o 试卷.md
python3 scripts/extract_questions.py 试题.png -o 试题.md
~~~

支持 .docx、.pdf、.jpg、.jpeg、.png。单文件最多 20 MiB，PDF 最多 30 页，输出目标须是新文件。PDF 按页读取文字，无文字页自动调用 OCR，混合排版需要时可用 --ocr 强制识别整份 PDF。脚本根据独占行起始的「1.」「2、」「第3题」与答案标记划分题目，在终端报告来源页码或段落。未标号时请检查分题并手工补齐 Markdown 标题。旧 .doc 请先另存为 .docx。嵌入对象、复杂公式、分栏及手写内容可能丢失，尤其要逐一核对 OCR 答案和选项。只处理可信文件，脚本不会执行宏或排版命令。

## 学生投稿

学生端使用 [投稿接口](submissions.md) 跟踪状态、查看意见、撤回、重提和建议改题。本文的 `/questions` 仍供旧客户端使用，旧协议的待审和驳回列表只列出有旧题号的投稿。

## 数据初始化

- 首次初始化 `qdata` 写入 5 道演示题，保留原有管理员归属。已有题库重启时不重写种子题，删除或修订可持久保留。
- 服务端用 `counters` 原子取号。客户端必须使用返回的 ID，预留号和撤回可造成空号。
- 生效题写入 `qdata`，旧投稿通过 `legacy_question_id` 保留旧地址。历史迁移和恢复步骤见 [投稿接口](submissions.md)。

## 接口契约（供题目列表页、对话页与接口文档维护者使用）

所有题目接口均需登录取得 token，然后携带 `Authorization: Bearer <token>`。
未登录、无效或已登出 token 返回 401。

读接口（GET 列表/详情）：管理员、教师、学生及现有有效会话使用相同的只读接口；
非 active 题目的详情另按提交人/教师收口（见「GET /api/v1/questions/{id}」）。
写接口：
- `POST 新增`：任意已登录角色；`student` 默认进入人工审核队列。指定教师时按该教师策略处理。
- 生效题 PUT 修改、DELETE 删除仅限所属教师与管理员。越权返回 403，归属不明的旧题需管理员处理。为兼容课程演示，初始化时写入的 5 道共享种子题保留教师编辑、删除及公共人工审核的行为。服务端同时核对管理员归属与内部 seed_key，管理员新建或导入的普通题不共享写权限，也不接受公共改题建议。
- `POST 审核（/api/v1/questions/{id}/review）`：仅 `teacher`，`student`/`admin` 返回 403。

题目状态：`pending`（待审核）、`active`（生效）、`rejected`（审核不通过）。
学生提交的题目记录 `submitted_by`（提交人），审核后记录 `reviewed_by`（审核人）；
两者与 `teacher_id` 一样为内部字段，不出现在题目 JSON 中。

### GET /api/v1/questions

200 响应为 `{"questions":[题目对象,...]}`，按 id 升序返回题目；空列表返回 `{"questions":[]}`。
默认仅返回 `status=active` 的题目。可选查询参数 `?status=active|pending|rejected`；
`pending`/`rejected` 仅有审核范围的 `teacher` 或 `admin` 可查（`student` 返回 403），非法值返回 400。

指定下列任一参数后，响应增加 total、page、page_size，统计只包含当前用户可见且匹配的题。仅指定 status 或不带参数时保持旧的全量响应。
分页查询生效题时，教师收到每题的 can_edit 布尔值。页面据此隐藏无权操作的按钮。服务端在写事务中重查题目归属，不采信客户端的权限信息。

| 参数 | 用法 |
|---|---|
| keyword | 题干或解析子串，区分大小写 |
| type | single_choice 或 short_answer |
| knowledge_point、tags | 知识点、标签分别精确匹配，多项用英文逗号分隔，所有条件取交集 |
| difficulty | 1–5 的整数，未设难度的旧题不命中 |
| sort | id 或 -id，默认 id 升序 |
| page、page_size | 正整数，默认 1、20，页大小超过 100 时截为 100，越界页返回空列表，非法值返回 400 |

例如 GET /api/v1/questions?type=short_answer&difficulty=2&sort=-id&page=1&page_size=10。

### GET /api/v1/questions/{id}

200 响应示例（新数据库第一道题）：

```json
{
  "question": {
    "id": 1,
    "content": "解方程：2x + 3 = 11，x 的值是多少？",
    "options": [
      {"label": "A", "text": "2"},
      {"label": "B", "text": "3"},
      {"label": "C", "text": "4"},
      {"label": "D", "text": "5"}
    ],
    "answer": "C",
    "analysis": "两边减去 3 得到 2x = 8，再除以 2，得到 x = 4。",
    "knowledge_points": ["一元一次方程", "等式性质"],
    "type": "single_choice"
  }
}
```

默认列表与详情字段相同。生效题详情附加 `?include_version=1` 时，`question.version` 返回正整数。教师编辑页将其作为 `version` 一并 PUT，过期则返回 409。
`type` 为 `single_choice` 或 `short_answer`；单选题 answer 是选项 label，
简答题 answer 是文本且 options 为 `[]`；知识点始终为字符串数组。
生效题还可带 difficulty（1–5 的整数，null 清除）及 tags（非空字符串数组，[] 清除），由教师或管理员在新增、修改或导入时填写。未指定时保留已有值。学生投稿仍使用原六字段协议。
旧表迁移的记录缺少选项/知识点时以空数组返回，不捏造内容。

详情可见性：`active` 题目对所有已登录角色可见；`pending`/`rejected` 题目仅有审核范围的 `teacher` 或 `admin`
或提交人本人（`submitted_by` 匹配当前用户）可见，否则返回 404（不泄露存在性）。

### POST /api/v1/questions（新增，任意登录角色）

请求体为题目字段（不含 id/status，服务端分配）：

```json
{
  "content": "新增题：2 + 2 = ?",
  "type": "single_choice",
  "options": [
    {"label": "A", "text": "3"},
    {"label": "B", "text": "4"},
    {"label": "C", "text": "5"},
    {"label": "D", "text": "6"}
  ],
  "answer": "B",
  "analysis": "2 + 2 = 4。",
  "knowledge_points": ["加法"]
}
```

字段校验：`content` 必填非空；`type` 必填且为 `single_choice`/`short_answer`；
`answer` 必填非空；`options` 为数组（single_choice 必须非空且每项含非空 `label`/`text`、
`answer` 须为某选项 label；short_answer 必须为空数组）；`analysis`/`knowledge_points` 可选
（knowledge_points 须为字符串数组）。

成功：`201` + `{"question":{题目对象}}`（与 GET 详情同构）。
`student` 默认 `status=pending`，指定目标教师并满足自动通过条件则为 `active`。`teacher`/`admin` 提交的题目 `status=active`。
失败：`400` 请求体缺失/JSON 非法/字段校验失败；`401` 未登录；`500` 存储失败。

### POST /api/v1/questions/import（teacher/admin，批量导入）

从结构化文本批量导入题目，自动拆分为多题并逐题校验入库（详细功能说明书 §5.5，方案 A）。
`student` 返回 403。

请求体（仅允许 `format`/`text`/`dry_run` 三个字段）：

```json
{
  "format": "markdown",
  "text": "## 1. 1+1=?\nA. 1\nB. 2\n**答案：B**\n**解析：基础加法。**\n**知识点：加法，口算**",
  "dry_run": false
}
```

- format 支持 markdown、text、latex。Word、PDF、图片先在本地转换为 markdown。
- `text`：必填非空的多题文本。
- `dry_run`：可选，默认 `false`。`true` 时只解析+校验、不写库。

**文本语法**

- LaTeX 仅识别独占一行的 \begin{question} 和 \end{question} 配对边界，块内沿用下方选项与标记行。公式原文保留，忽略块外导言，不执行命令。缺少边界、嵌套、未闭合均返回 400。例如

~~~tex
\begin{question}
当 $x=2$ 时，$x^2$ 等于多少？
答案：4
知识点：代入
难度：1
标签：期中，基础
\end{question}
~~~

- 分题：markdown 全文存在标题行（`#`~`######` 开头 + 空格）时，每个标题开始一道新题，
  标题文字计入题干首行，标题之前的内容忽略；否则以空行分题。`text` 格式始终按空行分题。
- 选项行：`A. 文本` / `A、文本` / `A．文本`（label 为 A–Z）。存在选项即为 `single_choice`，
  否则为 `short_answer`。
- 标记行（独占一行，允许 `**` 加粗包裹）：`答案：X` 或 `【答案】X`；`解析：…`/`【解析】…`；
  `知识点：a，b`/`【知识点】…`（分隔符：`，` `、` `,` `；` `;` 空格）。
  单选题答案取答案文本中首个 A–Z 字母。「标签」与知识点分隔规则相同。「难度」填写 1 到 5，旧文本的非数字难度说明仍忽略。
- 其余非空行并入题干，换行保留。

**逐题隔离**：单题校验失败不影响其他题，失败项在 `results` 中给出原因（复用题目 CRUD
校验规则）。单次最多 500 题，包含 JSON 包装的请求体不能超过 64 KiB，过大请分批提交。

响应：

- `dry_run=false` → `201`（含部分失败）：
  `{"imported":4,"failed":1,"results":[{"index":1,"status":"ok","question_id":9},{"index":2,"status":"error","reason":"answer 为必填非空字段"}]}`。
  入库题 `teacher_id` 为导入者，`status=active`，`index` 从 1 起按文中顺序编号。
- `dry_run=true` → `200`，附加 `"dry_run":true`；`ok` 项带 `"question"`（解析后的题目字段，
  无 id）而无 `question_id`；`imported` 为拟导入数，题库不变。
- 失败：`400` 字段缺失/非法、format 不支持、未解析到任何题目、超过 500 题；
  `401` 未登录；`403` 学生；`500` 存储失败（整批回滚，不产生半截导入）。

### PUT /api/v1/questions/{id}（teacher/admin，修改）

部分更新：请求体中出现的字段覆盖旧值，未提供的字段保留；`id` 不可修改。
校验基于「旧题 + 请求覆盖」合并后的完整题目执行，因此与 POST 规则一致
（例如把 answer 改为不在新 options 内的 label 会返回 400）。

成功：`200` + `{"question":{题目对象}}`。
失败：`404` 题目不存在/id 非法；`400` 字段校验失败；`401`/`403` 同 POST。

### DELETE /api/v1/questions/{id}（teacher/admin，删除）

成功：`200` + `{"status":"ok"}`（删除后该 id 的 GET 返回 404）。
失败：`404` 题目不存在/id 非法；`401` 未登录；`403` 学生越权。

### POST /api/v1/questions/{id}/review（teacher，审核）

请求体：`{"action":"approve"}`（通过）或 `{"action":"reject"}`（不通过）。
仅可审核 `status=pending` 的题目。

- `approve`：题目转为 `status=active`，`teacher_id` 设为审核人，`reviewed_by` 记录审核人；
  之后与教师提交的题目流程一致（可被列表/详情/对话使用）。
- `reject`：题目转为 `status=rejected`，`reviewed_by` 记录审核人。

成功：`200` + `{"question":{题目对象}}`。
失败：`400` 请求体缺失/JSON 非法/action 缺失或非法；`401` 未登录；`403` 学生越权；
`404` 题目不存在/id 非法；`409` 题目不在待审核状态；`500` 存储失败。

- 旧题号映射到唯一投稿，驳回后学生可在“我的投稿”查看原因并重提。旧教师 PUT 待审稿会递增轮次，已复核的稿件必须驳回重提才能改稿。
- 教师与管理员保留旧题目 DELETE 清理权限。管理员在新投稿接口只读，新旧审核均限教师，定向稿只允许目标教师处理。
- 不指定教师的新题进入公共人工队列。显式指定 `target_teacher_id` 时与新投稿执行相同的关闭、人工或自动策略。通过后的 `teacher_id` 决定 AI 路由。

| 状态码 | 响应 | 场景 |
| --- | --- | --- |
| 200 | 见各接口 | GET 列表/详情、PUT、DELETE、审核成功 |
| 201 | `{"question":{...}}` | POST 创建成功 |
| 400 | `{"error":"..."}` | 请求体缺失/JSON 非法/字段校验失败/action 非法/status 参数非法 |
| 401 | `{"error":"未登录或 token 已过期"}` | 无有效会话，优先于题目参数校验 |
| 403 | `{"error":"仅教师或管理员可执行此操作"}` | 非 teacher/admin 调用 PUT/DELETE、非 teacher 调用审核，或查询非 active 列表 |
| 404 | `{"error":"question not found"}` | 不存在题目、无权读取的非 active 题目，或不是正整数的 id、溢出、额外路径段 |
| 405 | `{"error":"method not allowed"}` | 登录后对题目接口使用 GET/POST/PUT/DELETE 之外的方法；响应含 `Allow: GET, POST, PUT, DELETE` |
| 409 | `{"error":"题目不在待审核状态"}` | 对非 pending 题目执行审核 |
| 500 | `{"error":"query/create/update/delete/review question failed"}` | 数据库不可读、查询/JSON 处理失败 |

id 必须是正的十进制整数。客户端先登录，再 GET 列表，点击后用该条 id GET 详情；
将 id 传给对话接口的实现者。客户端收到 401 应提示重新登录。

## 代码位置与集成点

- `server/src/kv_store.c`：键值对存储层，namespace "qdata" 存储题目数据（content, options, answer, analysis, type, knowledge_points, status 等）。
- `server/include/kv_store.h`：kv_store 查询接口和返回约定。
- `server/src/routes.c`：严格匹配路由、有效会话校验、id 校验和 HTTP 状态映射，`handle_questions` 委托 `submissions.c` 统一控制事务。
- `server/src/questions.c` 读写题目字段与整数版本，`submission_schema.c` 迁移旧稿和建索引。
- server/src/question_import.c 将 Markdown、纯文本、LaTeX 拆成多道题，校验与入库复用 question_prepare 和 question_write。submissions.c 的 import_questions 负责 HTTP 边界与逐题隔离。
- web/js/questions.js 与 web/js/question-form.js 管理检索、编辑和权限展示。web/js/question-import.js 负责校验预览与确认，web/js/question-docx.js 仅在本机提取 Word 正文。
- `server/include/routes.h`：更新路由说明，沿用现有 route_dispatch 签名。
- `server/src/db.c`：启动时通过 `db_seed_questions` 将 5 道固定题 seed 到 kv_store。

## 本地验证

在 Linux 或 WSL 中进入仓库根目录，按部署文档安装依赖后执行以下命令。

```bash
make lint
make build
make test
# 仅跑题目组（先 build）
bash server/tests/run_tests.sh questions
# 开发运行（另一个终端用已有登录接口获取 token）
make -C server run
```

新增用例放在 server/tests/questions 目录下，运行器自动发现以 case_ 开头的 shell 脚本。
HTTP 回归使用 Python 3 标准库（Ubuntu 与 ubuntu-latest 已提供），不增加 pip 依赖。
测试运行器默认使用独立临时数据库，不读写开发数据库，也不会杀死占用测试端口的其他进程。
如果指定 DATABASE_PATH，目标文件必须尚不存在。

| 用例 | 验证内容 |
| --- | --- |
| questions/case_1.sh | admin/student 全量列表、5 题、字段与选项结构、中文、默认行为兼容 |
| questions/case_2.sh | 所有详情与列表一致；不存在/非法/溢出 id 的 JSON 404 |
| questions/case_3.sh | 缺失/无效/登出 token 的 401，非 GET 的 405，路径前缀不误匹配 |
| questions/case_4.sh | 数据库缺失返回 500，不创建空库，恢复后正常 |
| questions/case_5.sh | 旧库迁移保留数据，重复 seed 不重复且不覆盖修改，空列表和归档 |
| questions/case_6.sh | 创建 single_choice/short_answer 成功；非法负载 400；自清理 |
| questions/case_7.sh | 部分更新保留未传字段；跨字段一致性校验 |
| questions/case_8.sh | 删除后不可读、重复删除/非法 id 404 |
| questions/case_9.sh | student 新增进待审、不能改删/审核；teacher 直接生效 |
| questions/case_unit_submissions.sh | 独立双实例、审核竞争、事务回滚、版本保护、重启迁移、教师跨账号写保护及管理员权限 |
| questions/case_10.sh | 学生提交进待审队列；教师审核通过/拒绝；列表/详情状态过滤、越权收口与清理 |
| questions/case_11.sh | 批量导入：dry_run 不写库、标题/空行分题、标记与选项解析、部分失败隔离、401/403/405/400、自清理 |
| questions/case_12.sh | 组合筛选、分页边界、旧题兼容、权限、LaTeX 拆题和扩展字段 |

前端测试运行 make -C web test。本地提取脚本测试运行 python3 scripts/test_extract_questions.py。
