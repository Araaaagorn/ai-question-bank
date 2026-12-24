# 试卷导出后端契约（F09）

> 版本：v1.2（新增按题授权、撤销和批量文件下载复核）。对应功能单元 F09（试卷导出，见 `docs/项目开发时间轴.md`）。
> v1.0 基线：**单份试卷**同步导出 PDF / Markdown / LaTeX / DOCX。
> v1.1 扩展（PingCode 工作包 E，TEA-06）：E1 授权 AI 解答导出（§8）、E2 批量异步导出（§9），并就地修订 §1 / §3.1 / §3.2 / §3.5 / §4.1 中与 `ai` 相关的 v1.0 表述，全文只有一套规定。
> 旧版 `.doc` 不在本契约内。
> 接口范式、鉴权和错误响应对齐 `docs/exams.md` 与 `docs/questions.md`。

## 1. 范围与依据

- `docs/软件需求说明书.md` UC-08 / F-08：试卷导出，格式 PDF、Word、Markdown、LaTeX。
- `docs/AI题库项目整体预期功能说明书.md` §8：可选择题干、选项、答案、解析、AI 官方解答；教师可配置是否允许导出、是否允许带答案导出。
- `docs/项目开发时间轴.md` F09：Sprint 3 先做 PDF/Markdown，Sprint 6 完善 Word/LaTeX；I04 再做导出异步化。

本阶段实现：

- 单份试卷导出为 `pdf`、`markdown`、`latex`、`docx`。
- 题干始终输出；选项、答案、解析可独立开关。
- （v1.1）AI 解答：`ai=1` 读取**已授权公开副本**渲染（§8）；缺失输出占位，不触发推理。
- 教师/管理员可配置单卷的导出策略；学生导出 `active` 试卷时受策略约束。
- （v1.1）多卷批量异步导出作业（§9）。
- （v1.2）题目归属教师可审核、发布、更新和撤销 AI 导出解答（§8.3）。

本阶段不做：

- `.doc` 旧格式；Word 只输出 `.docx`。
- AI 解答的**生成**：导出只读授权副本，不调用 ai-service。

> v1.0 范围声明「批量导出、异步导出、导出文件持久化不在本契约内」与「`ai=1` 明确返回不支持」自 v1.1 起废止，分别由 §9、§8 取代。

## 2. 接口总览

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| `GET` | `/api/v1/exams/{id}/export/{format}` | 导出单份试卷文件 |
| `GET/PUT/DELETE` | `/api/v1/questions/{id}/ai-answer` | 题目归属教师查看、发布或撤销已审核的解答 |
| `GET` | `/api/v1/exams/{id}/export-policy` | 读取导出策略与能力 |
| `PUT` | `/api/v1/exams/{id}/export-policy` | 部分更新导出策略 |
| `POST` | `/api/v1/exports` | 创建批量导出作业（v1.1，§9.2） |
| `GET` | `/api/v1/exports/{job_id}` | 查询作业进度与逐卷结果（v1.1，§9.3） |
| `POST` | `/api/v1/exports/{job_id}/retry` | 失败卷重试（v1.1，§9.4） |
| `GET` | `/api/v1/exports/{job_id}/files/{exam_id}` | 下载该卷文件（v1.1，§9.5） |

上表所有接口都要求 `Authorization: Bearer <token>`；未登录返回 401 `UNAUTHORIZED`。

`format` 必须是小写全名：

| format | 扩展名 | Content-Type |
| --- | --- | --- |
| `pdf` | `pdf` | `application/pdf` |
| `markdown` | `md` | `text/markdown; charset=utf-8` |
| `latex` | `tex` | `application/x-tex; charset=utf-8` |
| `docx` | `docx` | `application/vnd.openxmlformats-officedocument.wordprocessingml.document` |

格式名大小写敏感；`PDF`、`Markdown` 等大写形式返回 400 `EXPORT_UNSUPPORTED_FORMAT`。

## 3. 导出接口

### 3.1 请求

```http
GET /api/v1/exams/12/export/pdf?options=1&answers=1&analysis=0&ai=0
Authorization: Bearer <token>
```

查询参数均为可选，只接受 `0` / `1` / `true` / `false`（大小写不敏感）：

| 参数 | 默认值 | 含义 |
| --- | --- | --- |
| `options` | `1` | 是否输出选项 |
| `answers` | `1` | 是否输出答案 |
| `analysis` | `1` | 是否输出解析 |
| `ai` | `0` | 是否输出已授权 AI 解答；v1.1 起支持 `1`（读取 §8 授权副本渲染，按题缺失输出占位、不报错） |

非法值（如 `yes`、空串、`2`）返回 400 `EXPORT_INVALID_REQUEST`。
重复查询参数按服务端当前实现取其中一个值，不承诺顺序语义。

> v1.0 曾规定「`ai` 恒不支持 `1`」；v1.1 起以本表为准（§8.2）。

### 3.2 内容规则

- 试卷标题始终输出。
- 题干始终输出；没有单独的“题干开关”。
- `options=1` 时输出选项；简答题选项为空数组时不额外输出。
- `answers=1` 时输出答案；`analysis=1` 时输出解析。两者互相独立。
- `knowledge_points` 作为题干辅助信息始终输出，不受 `options` / `answers` / `analysis` 控制。
- （v1.1）`ai=1` 时按 §8.2 输出已授权 AI 解答：存在授权副本 → 输出；缺失或值损坏 → 该题输出占位「（暂无已授权的 AI 解答）」；非归属方且 `allow_answers=false` → 与答案/解析同策略，静默忽略。
- 空答案或空解析不输出对应区块。
- 渲染只消费 `exams_get()` 返回的试卷详情，不重复读取题目存储。

> v1.0 的「`ai=1` 且 AI 数据源未就绪时返回 400 `EXPORT_OPTION_UNSUPPORTED`」自 v1.1 起废止；该错误码的保留用途见 §8.2。

### 3.3 权限与策略

可见性沿用 `docs/exams.md`：

- `admin`：可导出所有试卷。
- `teacher`：只能导出自己创建的试卷；自己的归档卷也可导出。
- `student`：只能导出 `status=active` 的试卷；归档卷返回 404。
- 其他角色按 `docs/exams.md` 的可见性规则处理。

导出策略：

- `allow_export`：非归属方（典型为 student）是否允许导出；默认 `true`。
- `allow_answers`：非归属方是否允许带答案/解析；默认 `true`。v1.1 起 `ai=1` 的 AI 解答同受此约束（§8.2）。
- `admin` 和试卷创建者属于归属方，始终不受这两个开关限制。
- `allow_export=false` 时，非归属方导出返回 403 `EXPORT_FORBIDDEN`。
- `allow_answers=false` 时，非归属方请求中的 `answers` / `analysis` 被静默忽略（不报错，响应中不出现答案/解析）。

策略只影响导出，不改变试卷详情接口。

### 3.4 响应

成功返回文件内容，状态码 200：

```http
Content-Type: application/pdf
Content-Disposition: attachment; filename="exam-12.pdf"; filename*=UTF-8''exam-12-%E6%9C%9F%E4%B8%AD%E5%8D%B7.pdf
Cache-Control: no-store
X-Content-Type-Options: nosniff
```

- ASCII `filename` 固定为 `exam-{id}.{ext}`，作为旧客户端兜底。
- `filename*` 使用 RFC 5987 UTF-8 百分号编码；其中包含清洗后的试卷名。
- 试卷名中的控制字符、`"`、`\`、`/`、`;`、`%` 替换为 `_`，并按 UTF-8 边界截断到 60 字节。
- 单份文件上限 8 MiB；超过返回 413 `EXPORT_TOO_LARGE`。

错误响应沿用统一格式：

```json
{
  "error": "该试卷不允许导出",
  "code": "EXPORT_FORBIDDEN"
}
```

### 3.5 错误码

| 状态码 | code | 场景 |
| --- | --- | --- |
| 400 | `EXPORT_UNSUPPORTED_FORMAT` | 格式不在四种受支持格式内 |
| 400 | `EXPORT_INVALID_REQUEST` | 查询参数非法、请求体非法 |
| 400 | `EXPORT_OPTION_UNSUPPORTED` | `ai=1` 但 AI 解答尚未接入（v1.0 行为；v1.1 正常路径不返回，仅分批交付过渡期出现，见 §8.2） |
| 401 | `UNAUTHORIZED` | 未登录或 token 失效 |
| 403 | `EXPORT_FORBIDDEN` | 非归属方被策略禁止导出，或非归属方修改策略 |
| 404 | `EXPORT_NOT_FOUND` | 试卷不存在、不可见、路径不合法 |
| 405 | `METHOD_NOT_ALLOWED` | 方法不支持，响应带 `Allow` |
| 413 | `EXPORT_TOO_LARGE` | 渲染结果超过 8 MiB |
| 500 | `EXPORT_RENDER_FAILED` | 渲染失败 |
| 500 | `EXPORT_STORE_FAILED` | 策略读写或响应构造失败 |

## 4. 导出策略接口

### 4.1 `GET /api/v1/exams/{id}/export-policy`

有试卷可见性的用户可以读取。成功返回 200：

```json
{
  "export_policy": {
    "allow_export": true,
    "allow_answers": true
  },
  "capabilities": {
    "formats": ["pdf", "markdown", "latex", "docx"],
    "ai_answer": true
  }
}
```

- `ai_answer` 反映 AI 解答数据源是否接入（`export_ai_available()`）。v1.0 恒为 `false`；v1.1 起存储契约就绪、恒为 `true`（按题缺失属正常态，见 §8.1）。
- 未设置策略时返回默认值 `allow_export=true`、`allow_answers=true`。

单卷详情页对所有可查看试卷的用户读取此接口。读取期间或读取失败时，导出保持禁用。只有创建者和管理员能看到策略编辑器，他们自己的下载不受这两项限制。其他用户看到的控件按下表处理。

| 读取结果 | 单卷详情页 |
|---|---|
| `allow_export=false` | 停用格式、内容和下载按钮，提示出卷人未开放导出 |
| `allow_export=true` 且 `allow_answers=false` | 可以选择格式和选项，答案、解析和 AI 解答全部取消勾选并停用，请求显式传递 `answers=0&analysis=0&ai=0` |
| 两项均为 `true` | 允许按需勾选。若 `capabilities.ai_answer=false`，仍停用 AI 解答 |

页面提示反映上次读取时的权限。下载时服务端再次核验策略，若返回 `EXPORT_FORBIDDEN`，页面会关闭导出并提示刷新。策略仅控制导出文件的内容，不会隐藏在线试卷中的解析。

验收请使用运行中的在线服务。以 `file://` 打开或网络不可达时，前端 API 客户端可能改用演示数据，演示策略、文件及保存结果不能用于核对真实权限。服务端返回的 403、404 不会触发这种回退。

### 4.2 `PUT /api/v1/exams/{id}/export-policy`

仅试卷创建者或管理员可写；其他角色返回 403 `EXPORT_FORBIDDEN`。请求体必须是 JSON 对象，且只能包含：

```json
{
  "allow_export": false,
  "allow_answers": true
}
```

- 两个字段都可选，但至少提供一个。
- 字段必须是布尔值；否则返回 400 `EXPORT_INVALID_REQUEST`。
- 未提供的字段保持当前值。
- 成功返回与 GET 相同的完整策略响应。
- 不修改试卷 `updated_at`。

## 5. 数据存储

策略复用 `kv_store` 的 `edata` 命名空间：

| 层级 | 值 |
| --- | --- |
| namespace | `edata` |
| key | 试卷 id 的十进制字符串 |
| value_name | `export_policy` |

`value` 为 JSON 对象字符串：

```json
{"allow_export":true,"allow_answers":true}
```

缺失或损坏时按默认值处理；读取存储本身失败（SQLite 准备/执行错误、OOM）返回 500 `EXPORT_STORE_FAILED`，不得 fail-open。损坏包括非对象 JSON、非布尔字段以及 JSON 之后的尾随垃圾。不新增表，不复制题目内容。

（v1.1）AI 解答授权副本不新增命名空间，存于 `qdata` 题目 key 下，见 §8.1。

## 6. 实现约定

- 渲染模块独立为 `server/include/export.h` + `server/src/export.c`，不接触 HTTP。
- 路由层只做鉴权、可见性、策略、参数解析、状态码映射和响应头。
- 渲染层不打印用户内容到日志；错误日志只允许固定分类和试卷/题目 id。
- 四种格式均不引入第三方渲染库：PDF 手工拼装 PDF 1.4，DOCX 手工拼装无压缩 OOXML ZIP。
- Markdown / LaTeX / DOCX 的文本内容使用 UTF-8；PDF 使用 PDF 1.4 结构，文本以 UTF-16BE 十六进制串写入，并使用 `UniGB-UCS2-H` / `STSong-Light` 支持中文。
- 四种格式仅从 `export_ai_answer()` 读取公开副本。教师授权请求使用题目模块的写事务，提交前复核会话、题目归属和两个版本号。

## 7. 验收要点

- 四种格式均可下载且文件结构可被对应解析器打开；PDF 校验 xref 偏移、对象头和 stream `/Length`，DOCX 校验 ZIP 内全部 OOXML/XML 部件可解析。
- Markdown / LaTeX 内容包含题干、选项、答案、解析，且开关生效。
- PDF 包含 `%PDF-1.4`、`%%EOF`、`/UniGB-UCS2-H`、`/STSong-Light`，且 xref 指向的对象偏移与 stream 长度自洽。
- DOCX 可被 Python `zipfile` 打开，包含 `[Content_Types].xml`、`_rels/.rels`、`word/document.xml`、`word/_rels/document.xml.rels`，且所有 XML/rels 部件均可被 XML 解析器解析。
- 权限矩阵、策略默认值、部分更新、归档卷行为、401/403/404/405/413 均通过 HTTP 回归。
- 现有 F03 试卷测试不回归。

---

# 工作包 E 契约扩展（v1.1）

> 对应 PingCode 工作包 E（TEA-06）：**E1 授权 AI 解答导出（P0，全局第 10）** 与 **E2 批量异步导出（P2，全局第 25）**。
> 基线：`main@06e5edf`（评审基线 `main@c2ed017`，无冲突）。v1.0 的单卷同步导出与策略接口**保持不变**；受 `ai` 语义影响的 §1 / §3.1 / §3.2 / §3.5 / §4.1 已就地修订，全文对 `ai` 只有一套规定。

## 8. E1：授权 AI 解答导出

### 8.1 数据源约定（授权公开副本）

- 存储：复用 `kv_store` 的 **`qdata`** 命名空间，key 为题目 id 的十进制字符串，value_name 为 **`ai_answer`**，不新增命名空间——这是 `server/src/export.c`「AI 解答预留位」注释预留的接线方案，四种渲染器已写好 `ai_answer` 输出分支，实现时无需改动渲染代码。
- `value` 为 JSON 对象字符串：

```json
{"answer":"……","publisher":"teacher:12","version":3,"question_version":2}
```

  - `answer`：已授权公开的解答文本（非空字符串）；
  - `publisher` 由服务器按当前教师身份生成；
  - `version` 是授权修订号，与同题的 `ai_answer_revision` 一致。首次发布为 1，更新和撤销均递增，撤销保留计数以防旧页面重放；
  - `question_version` 是发布时题目版本。教师编辑或修订投稿通过时，同事务移除旧解答。读取时校验修订号、题目版本及归属，避免错配。兼容 v1.1 未带 `question_version` 且没有修订计数的已有公开副本，首次编辑原题即移除。

- **生命周期（反向清理）**：题目删除链路对 `qdata` 题目 key 整键删除（`kv_delete_key(db, "qdata", key)`，当前调用点 `server/src/submissions.c`）。`ai_answer` 与题目同 key，**随删除连带清理、不留孤儿**；这是采用 `qdata` 而非独立命名空间的直接原因，写入方不得绕过 `qdata` 另立存储。
- **写入方**：归属教师显式审核后发布独立文本（§8.3）。不会读取私聊表、推荐标志、模型任务或学生回答。
- **读取容错**：存储读取本身失败（SQLite 准备/执行错误）→ 500 `EXPORT_STORE_FAILED`，不得 fail-open；值损坏（非对象 JSON、必填字段缺失或类型不符、JSON 后尾随垃圾）→ 按「缺失」处理（安全默认：不输出该题 AI 解答），与 §5 策略「损坏按默认值」同模式。
- 三类样例（E1 验收口径，PingCode 协作项）：
  1. **授权**：`qdata` 该题存在合法 `ai_answer` → 渲染进文件；
  2. **缺失**：不存在（或值损坏）→ 该题输出占位「（暂无已授权的 AI 解答）」，**不报错**；
  3. **无权**：`allow_answers=false` 且请求方为非归属方 → AI 解答与答案/解析同策略，**静默忽略**（不报错、不输出）。

### 8.2 `ai` 参数语义（v1.1 全文统一）

| 项 | v1.0 | v1.1 |
| --- | --- | --- |
| `ai=1`（单卷 §3.1 与批量 §9.2 同义） | 400 `EXPORT_OPTION_UNSUPPORTED`（恒不支持） | 读取 `qdata.ai_answer` 授权副本渲染；缺失→占位，不报错 |
| `export_ai_available()` | 恒 0 | 恒 1（存储契约就绪；按题缺失属正常态） |
| `capabilities.ai_answer`（§4.1） | 恒 `false` | `true` |
| 导出是否触发推理 | — | **禁止**：渲染只读存储，不调用 ai-service |
| 私人对话 | — | **禁止导出**：仅 `qdata.ai_answer` 授权副本可出 |

- 归属方（创建者/admin）不受 `allow_answers` 约束，与答案/解析一致。
- 撤销授权 = 删除该题 `ai_answer` 值（写入方负责）；删除后导出回落到「缺失」占位。
- **保留 `EXPORT_OPTION_UNSUPPORTED` 的原因**：PingCode 允许 E2 先于 E1 交付（「E2 可直接使用 `ai=0` 独立交付」）。分批交付的过渡期内 `ai=1` 仍返回该错误；E1 合入后正常路径不再触发（§3.5 已同步标注）。

### 8.3 教师操作与接口（v1.2）

1. 用创建该题的教师账号打开生效题目，展开「AI 解答导出授权」。也可在自己对话树的已完成助手回复旁点「复制到授权草稿」，只复制这一段到编辑框。此时没有发布，收藏或推荐也不会触发发布。
2. 校对解答并删除姓名、个人信息、上下文等私密内容。点「授权导出」并确认。该副本适用于**所有引用本题且允许带答案的试卷**，试卷归属方按 §3.3 享有导出权限。
3. 在试卷导出中勾选 AI 解答，下载文件检查。更新时修改文本再确认。点「撤销授权」并确认后，新导出只显示占位，含旧内容的批量文件将无法再次下载。已经下载到他人设备的文件无法召回。

同一路径 `/api/v1/questions/{id}/ai-answer` 仅允许该题的归属教师使用，需 Bearer 登录。三个操作均返回 200 和当前公开状态。未发布的初始状态为 `{"question_version":1,"revision":0,"published":false,"answer":""}`。

| 方法 | 请求 |
| --- | --- |
| GET | 读取当前状态。只返回已发布的公开副本，不保留草稿。 |
| PUT | JSON 示例 `{"question_version":1,"revision":0,"confirm":true,"answer":"将等式两边同时减 3。"}`。四字段必填，文本非空且最多 32 KiB。拒绝其他字段（包括自定义发布人、会话或节点 ID）。 |
| DELETE | 带当前版本，如 `?question_version=1&revision=1`。删除公开内容，保留递增的修订号。 |

授权不改变题目本身的版本。缺少确认、无效版本、空解答或多余字段返回 400。未登录返回 401，学生、管理员及其他教师返回 403，无生效题返回 404。原题或授权在其他页面发生变化返回 409，请刷新并重新核对后提交。存储故障返回 500。错误沿用题目接口的 `{"error":"说明"}`。

## 9. E2：批量异步导出

### 9.1 接口与鉴权

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| `POST` | `/api/v1/exports` | 创建批量导出作业（多卷、统一格式与选项） |
| `GET` | `/api/v1/exports/{job_id}` | 查询作业：进度、逐卷结果；**轮询即推进** |
| `POST` | `/api/v1/exports/{job_id}/retry` | 失败卷重试（重置为 pending） |
| `GET` | `/api/v1/exports/{job_id}/files/{exam_id}` | 下载该卷文件（下载时卷级复核） |

**作业级归属鉴权（适用于上表全部四个接口）**：仅作业创建者（`created_by == 当前 user_id`）或 `admin` 可访问；其他已登录用户一律 404 `EXPORT_JOB_NOT_FOUND`（不泄露作业存在性）。归属校验先于卷级复核执行；`GET .../files/{exam_id}` 在归属校验通过后叠加 §9.5 的卷级复核。

### 9.2 创建 `POST /api/v1/exports`

请求体（选项字段与 §3.1 查询参数**同名同义**，扁平布尔）：

```json
{
  "exam_ids": [3, 7, 12],
  "format": "pdf",
  "options": true, "answers": true, "analysis": false, "ai": false
}
```

- `exam_ids`：1..20 个互异正整数；去重后排序；非法 → 400 `EXPORT_INVALID_REQUEST`。
- `format`：四格式之一；`ai` 语义同 §8.2。
- 选项字段（`options` / `answers` / `analysis` / `ai`）：可选布尔，缺省值与 §3.1 查询参数默认值一致；类型非法 → 400 `EXPORT_INVALID_REQUEST`。
- 201 响应：

```json
{
  "export_job": {
    "job_id": "f81d4fae-7dec-11d0-a765-00a0c91e6bf6",
    "status": "pending",
    "format": "pdf",
    "options": {"options": true, "answers": true, "analysis": false, "ai": false},
    "items": [
      {"exam_id": 3,  "status": "pending"},
      {"exam_id": 7,  "status": "pending"},
      {"exam_id": 12, "status": "pending"}
    ],
    "created_at": 1765000000,
    "expires_at": 1765086400
  }
}
```

- **请求/响应层级说明**：请求体的选项字段是扁平输入，与 §3.1 查询参数一一对应、同名同义；201 / GET / retry 响应中的 `export_job.options` 是服务端**归一化后的选项快照**（嵌套对象、字段同名），冻结创建时取值用于渲染与回显，作业生命周期内不受后续取值影响。两层字段名完全一致，无转换歧义。
- **逐卷独立判定**：创建不因个别卷失败而拒绝整批——不可见卷在 items 中标 `not_found`（404 语义，不泄露存在性）、策略禁止卷标 `failed` + `code: EXPORT_FORBIDDEN`；其余从 `pending` 起步。
- `created_by` 为创建者 user_id（内部字段，不出现在响应；用于 §9.1 归属鉴权）；`expires_at = created_at + 24h`（服务端常量）。

### 9.3 进度 `GET /api/v1/exports/{job_id}`（轮询即推进）

- **鉴权**：先做 §9.1 作业级归属校验；不通过 → 404 `EXPORT_JOB_NOT_FOUND`。
- 每次 GET 在短事务（`BEGIN IMMEDIATE`）内**原子认领**至多 4 个可渲染项（`pending`，或按下述超时规则回收的 `running`）置 `running` 并写 `claimed_at`（Unix 秒）；事务提交后逐卷渲染：成功 → `succeeded`（记录文件名与字节数），失败 → `failed`（记录 `code`）。并发轮询不会重复渲染同一卷。
- **认领时策略复核**：置 `running` 前按当前用户、当前可见性与当前策略再判定一次——卷不可见 → 直接置终态 `not_found`；`allow_export=false` 的非归属方 → 终态 `failed` + `EXPORT_FORBIDDEN`。不渲染、不落盘（防「创建后、渲染前撤权」仍生成文件）。
- **`running` 超时回收**：item 处于 `running` 且 `claimed_at` 距今超过 `EXPORT_JOB_CLAIM_TIMEOUT`（服务端常量，默认 120 秒）→ 视为渲染进程崩溃/中断遗留的孤儿项，在认领事务中原子重置为 `pending` 重新渲染（覆盖旧文件，幂等）。
- `status`（作业级）= 全部 items 终态则 `completed`，否则 `processing`。
- 404 `EXPORT_JOB_NOT_FOUND`：job 不存在、归属校验不通过、或**已过期**（过期访问顺带清理元数据与文件目录，见 §9.6）。
- 响应同 §9.2 的 `export_job`（items 含各自 `status` / `filename` / `bytes` / `code`）。

### 9.4 重试 `POST /api/v1/exports/{job_id}/retry`

- **鉴权**：先做 §9.1 作业级归属校验；不通过 → 404 `EXPORT_JOB_NOT_FOUND`。
- 无 body：重置**全部** `failed` 项为 `pending`；body `{"exam_ids":[...]}`：仅重置指定且 `failed` 的项（不在交集中的 id 忽略；id 非法 → 400 `EXPORT_INVALID_REQUEST`）。
- 200 返回完整作业；job 过期 404。已成功项不受影响（**不重建已成功文件**）。

### 9.5 下载 `GET /api/v1/exports/{job_id}/files/{exam_id}`

- **鉴权**：先做 §9.1 作业级归属校验；不通过 → 404 `EXPORT_JOB_NOT_FOUND`（不泄露存在性）。
- 命中 `succeeded` 项 → 回放已生成文件（`Content-Disposition` 同单卷 §3.4 规则）。
- 请求过 AI 解答，或带答案策略现已收紧时，下载前按当前解答和策略在内存中复核文件，不改写已生成文件。内容不再一致则拒绝旧文件，返回 403 `EXPORT_FORBIDDEN`，请重新创建导出。
- **下载时卷级复核**（验收标准 2）：归属校验通过后，再按当前用户、当前可见性与当前策略判定——策略 `allow_export=false` 的非归属方 → 403 `EXPORT_FORBIDDEN`；卷不可见 → 404 **`EXPORT_NOT_FOUND`**（卷级错误码，沿用 §3.5，与作业级 `EXPORT_JOB_NOT_FOUND` 区分）。**撤权后不能再下载旧文件**即由此保证。
- 作业缺失或过期 → 404 `EXPORT_JOB_NOT_FOUND`；item 非 `succeeded` → 409 `EXPORT_ITEM_NOT_READY`。

### 9.6 存储

- 元数据：`kv_store` 命名空间 **`xport`**，key = `job_id`，value 为 items 状态 JSON（含 `created_by`、选项快照、逐卷 `status` / `filename` / `bytes` / `code` / `claimed_at`）。
- 文件：`server/data/exports/{job_id}/exam-{exam_id}.{ext}`，渲染成功即落盘；重复查询/下载直接复用。
- 清理：过期（`expires_at`）后首次被访问时删除目录与元数据（惰性清理）；不做后台定时任务。
- **惰性清理失败行为（fail-open）**：清理失败不影响本次请求响应（仍按 404 `EXPORT_JOB_NOT_FOUND` 返回）；失败仅记日志（固定分类 + job_id，不打印用户内容），目录与元数据留待下次访问重试清理；不得因清理失败复活作业或改写 items 状态。

### 9.7 错误码（新增）

| 状态码 | code | 场景 |
| --- | --- | --- |
| 400 | `EXPORT_INVALID_REQUEST` | `exam_ids` 非法/超限/重复、body 或选项字段非法 |
| 403 | `EXPORT_FORBIDDEN` | 认领或下载时策略复核失败（撤权） |
| 404 | `EXPORT_JOB_NOT_FOUND` | 作业不存在、归属校验不通过、或已过期（GET / retry / 下载同） |
| 404 | `EXPORT_NOT_FOUND` | 下载时卷级不可见（沿用 §3.5 卷级语义） |
| 409 | `EXPORT_ITEM_NOT_READY` | 下载的卷尚未成功 |
| 500 | `EXPORT_STORE_FAILED` | 元数据/文件读写失败 |

## 10. E 包验收对照（PingCode 三条）

1. 四格式呈现授权解答；禁止带答案时不泄露 AI 解答或私人追问；导出禁用 403、归档卷学生 404（复用 v1.0 §3.3 矩阵）。**补充：非归属用户访问他人作业（GET / retry / 下载）一律 404 `EXPORT_JOB_NOT_FOUND`。**
2. 混合批次逐卷反馈、成功项独立下载、重复查询不重建文件、撤权后不能下载（认领 §9.3 与下载 §9.5 双重复核）、到期可清理（惰性清理失败 fail-open 不影响响应）。
3. 回归：执行 `bash server/tests/run_tests.sh export`、`node web/tests/test-exam-export.cjs` 和 `node web/tests/test-chat-branch.cjs`，覆盖教师授权、版本冲突、跨用户访问、撤销及四种导出格式。

> 实现拆分：E2 后端（`routes.c` 四路由 + 作业落盘 + C 测试）→ E1 后端（`export.c` 渲染 + `qdata.ai_answer` 读取 + capabilities）→ 前端（批量导出页 `#exports` + AI 解答开关 + `api.js` + harness 测试）。每步独立 commit，同 PR 交付。
