# AI+题库智能教学平台 — AI 辅助开发阶段补充说明

> 第二组 · 第五阶段材料 · 2026-12-26

本文与第一至第三阶段 AI 材料原件、第四阶段《测试分析报告_提交版》配套阅读。课程实践说明第 21 页分别列出测试分析报告和测试阶段 AI 使用说明，第 23 页要求汇总各阶段说明与过程文档。以下按阶段补录可追溯的任务、产物和验证，保留缺少原始记录的部分。

## 一、第一阶段：工作流与首轮实践

《AI辅助开发计划》记录了上下文最小充分集、后端／前端／文档提示词模板，以及 CI 和人工 Review 的分工。10 月 8 日的课堂展示也介绍了这套工作流。计划中的初始代码生成比例及效率区间属于计划目标或估算。

10 月 12 日，在第一阶段课堂展示后、文档提交截止前，PR #5 合入目录式 kv_store、题目接口接入及测试。合并提交有 AiWork 合著署名，《AI辅助开发计划》§1.3 将该项列为首轮实践。提交差异能够核对产物和测试位置，未能确认逐次提示词、AI 生成的具体行或各环节耗时。 [PR #5](https://github.com/Araaaagorn/ai-question-bank/pull/5) · [合并提交](https://github.com/Araaaagorn/ai-question-bank/commit/ec7b91a)

## 二、第二、三阶段：历史原稿的证据口径

- 第二阶段《AI使用报告-分析设计阶段》采用当时的项目基线。11 月 12 日课堂展示及配套讲稿记载，团队在 OOA/OOD 分析中采用 AI 辅助生成初稿，随后比对课程文档、模拟流程并组织复查。PR #27 的合并提交有 AiWork 合著署名。《05_课程规范审查与修改报告》提供逐图核查、问题及修订结果。GitHub 账号 `hyl06luh` 提交了批准审查，审查未附正文。各图的具体复核人和生成模型版本未知。 [PR #27 批准记录](https://github.com/Araaaagorn/ai-question-bank/pull/27#pullrequestreview-5887765555) · [设计审查记录](https://github.com/Araaaagorn/ai-question-bank/blob/ef7818e/OOA_OOD/05_课程规范审查与修改报告.md)
- 第三阶段《AI 使用说明（开发阶段）》和《AI辅助开发过程性文档》保留原有任务与复核案例。开发阶段报告 §1.1 记载团队使用过 DeepSeek-V4-Pro、Qwen3.8-Max，来源为团队成员自述。Git 记录可识别 AiWork 合著和 `aiwork-bot[bot]` 提交账号。现有材料未记录这两个模型与 AiWork、具体任务或调用次数的对应关系。可核对的直接痕迹包括题库管理页重建中的合著署名与测试、CI 改动，以及 AI bot 提交的 PR #26 审查问题修复。 [PR #29](https://github.com/Araaaagorn/ai-question-bank/pull/29) · [AI bot 修复提交](https://github.com/Araaaagorn/ai-question-bank/commit/b1f3d51)
- 第三阶段过程文档 §9.1 的案例 1–4 是通用模板，案例 5 是提示内容概述，案例 6 是原稿所标明的 PR #28 实际审查任务 Prompt。开发说明中也收入了该任务，本次未重复摘抄。该任务要求审查 PR 最新提交的权限、回归和合并条件。GitHub 记录显示，`peace-cherry` 提出自助注册角色边界问题，作者通过 `e0b73b5` 收紧注册与审核权限并补测试，`peace-cherry` 复核后批准。现有材料可以提供任务原文和公开审查结果，无法提供完整 Agent 回答，或说明公开审查意见中的哪些段落来自该回答。 原稿引用的旧整理目录可通过阶段原件的同名文件定位。历史课堂 PPT 的导出方案以过程文档 §7.1 的纠正为准。 [修改请求](https://github.com/Araaaagorn/ai-question-bank/pull/28#pullrequestreview-5949559829) · [批准记录](https://github.com/Araaaagorn/ai-question-bank/pull/28#pullrequestreview-6038462510)

## 三、第四阶段：AI 使用说明（测试阶段）

### 任务与协作证据

测试阶段关注并发改造后会话、存储层及连接池的行为，并用单元测试、接口脚本及前端断言核对回归。第三阶段过程文档 §5 已记录团队约定的测试设计方法和“实现需伴随补充用例”的提示词约束。第四阶段可定位 AiWork 署名和公开审查、测试改动。后台模型、逐次提示词、输入文件清单、完整 AI 输出和逐条人工采纳记录未见于存档。

| 证据 | 可确认事项 | 归因边界 |
| --- | --- | --- |
| [PR #41](https://github.com/Araaaagorn/ai-question-bank/pull/41)，12 月 1 日 | 合入 T0-2 并发正确性测试脚手架。 | 属于测试建设背景，该合并提交未见 AiWork 合著尾注。 |
| [PR #42](https://github.com/Araaaagorn/ai-question-bank/pull/42)，12 月 7 日 | 合并提交有 AiWork 署名，包含会话单测、并发用例和测试运行器改动。 | `peace-cherry` 对 SQLite 版本防护和并发改动提出修改意见，复审 `27b4df6` 后批准。复审明确为静态审查，本地未运行并发及会话单测。各断言的编写分工未知。 [修改请求](https://github.com/Araaaagorn/ai-question-bank/pull/42#pullrequestreview-6131719284) · [批准记录](https://github.com/Araaaagorn/ai-question-bank/pull/42#pullrequestreview-6217380120) |
| [PR #46](https://github.com/Araaaagorn/ai-question-bank/pull/46)，12 月 7 日 | 合并提交有 AiWork 署名，改动包含连接池相关并发测试和教师 API 单测。 | `peace-cherry` 复核冲突处理、连接池和事务范围，批准记录记载 server 与 web CI 通过。各用例作者和 AI 生成范围未知。 [批准记录](https://github.com/Araaaagorn/ai-question-bank/pull/46#pullrequestreview-6219452053) |
| 第四阶段《测试分析报告_提交版》“测试用例执行结果” | 原报告记录 38 个设计用例中执行 27 个。37 个后端脚本、Pi 21 项测试及 Web 106 条断言通过，另有 6 个后端 API 集成脚本未执行。 | 脚本、测试项和断言分别统计。报告未记录 AI 执行该次运行或生成测试分析报告。 |

### 如何核对测试质量

按原报告的用例和执行结果区分并发正确性、权限边界、异常输入和未覆盖场景。原报告记载教师 API 集成用例在测试驱动的超时包装路径出现问题，直接执行通过。聊天链路和平台授权的 6 个 API 集成脚本未执行，性能与压力采用此前基线，界面以静态检查为主。该次记录覆盖已执行场景。未执行聊天和平台授权全链路集成、改造后的性能与压力复测，也未做真实浏览器视觉走查。提交署名和断言通过只能为相应工作提供证据，测试完备性仍需按场景和断言单独判断。

测试报告引用了 10 月 14 日的产品评测，其中 Codex 对 30 个基础题评测结果逐题核对，历史记录中的 human_review 留空。这是可追溯的早期 AI 辅助质量评估。产品内 Pi、解题模型及 Mock 是受测对象或测试替身，原报告未记载第四阶段重新运行真实模型评测。 [历史评测结果及限制](https://github.com/Araaaagorn/ai-question-bank/blob/ef7818e/docs/pi-chat-evaluation.md)

## 四、第五阶段：交付与文档协作

- 第五阶段课堂版 PPTX 第 10 页及讲者备注以 PR #56 为例。GitHub 记录显示，`peace-cherry` 在 `38240bc` 指出并发锁顺序问题并请求修改，`AdmiralNagumo` 在 `d8f7b50` 提交修复。作者与仓库验收记录均记载，确定性回归在旧版复现教师保存超时、修复后通过，并增加教师保存配置与学生提交、取消任务的 HTTP 并发测试。作者记录该轮本地 C 54/54、Pi 24/24、前端全通过，复审记录确认对应 Head 的 server 与 web CI 通过并批准。公开记录提供了审查、修复、复测及采纳过程，具体测试的 AI 起草或执行范围未知。 [修改请求](https://github.com/Araaaagorn/ai-question-bank/pull/56#pullrequestreview-6428838141) · [作者修订说明](https://github.com/Araaaagorn/ai-question-bank/pull/56#issuecomment-7883117379) · [复审批准](https://github.com/Araaaagorn/ai-question-bank/pull/56#pullrequestreview-6430081799) · [验收记录](https://github.com/Araaaagorn/ai-question-bank/blob/ef7818e/docs/ai-platform-validation.md)
- 12 月 26 日的 Codex 会话记录了交付文档核查。用户要求代码冻结，指定事实口径、目标分支和 PR 文案。Codex 按上游实现核查接口、架构和测试说明，整理 17 份 Markdown 并创建 PR #60。用户指出遗漏三份项目管理文档后，Codex 在独立工作树补入三份，保留原稿及历史排期。两个提交可定位处理范围。 [技术文档提交](https://github.com/Araaaagorn/ai-question-bank/pull/60/commits/dfcdd17f4fffebced77bac9611b17af32db95170) · [项目管理文档提交](https://github.com/Araaaagorn/ai-question-bank/pull/60/commits/2d937742e5ad3fac5e080e7066e139dc46b6f453)
- 该次协作的可核对结果包括文档差异、链接、UML 文件配对和三份项目管理文档的任务一致性。本轮核查时，PR #60 仍开放，包含两个提交、改动 20 份 Markdown。GitHub 讨论和审查记录为空，无人工批准或合入记录。 当次未重跑项目构建、全量测试或部署验收。 [PR #60](https://github.com/Araaaagorn/ai-question-bank/pull/60)
- 本次材料盘点也由 Codex 辅助。用户限定只基于阶段原件、工作区和 Git 证据，保留原始材料并等待小组检查。Codex 对照四个压缩包、课程说明和本地报告，识别重复版本并补录可追溯内容。本轮再以 GitHub 公开审查核对上述归因。会话可确认工具和任务，未提供完整导出附件，后台模型版本、工时、Token/Credits 与采纳率未知。两份材料没有已记录的最终人工验收结论。

## 五、原始记录缺口

可提供阶段报告、通用提示词模板、一份已归档的历史任务 Prompt、Git 署名、公开审查和测试结果。无法提供各阶段完整提示词与输出、测试阶段原始 AI 调试会话，以及 AI 输出与人工逐条采纳或退回的映射。开发及 Codex 会话的逐次模型版本、调用次数、工时、Token/Credits 和代码贡献比例在现有材料中均无可核对的统计。
