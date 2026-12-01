# T0-2 并发正确性测试脚手架

> 状态：**独立运行，暂不接入 `make test`**（改造前会失败，避免拖垮主套件）。

## 目的

在并行化改造（T1-A~E）之前，用「多线程共享同一共享状态」直接调用存储层函数，
复现各 T1 工作项对应的并发缺陷；改造后这些**确定性不变量**应全部成立（转绿），作为验收标准。

## 测试 ↔ T1 工作项映射

| 测试 | 并发场景 | 不变量 | 对应 T1 工作项 |
|------|----------|--------|----------------|
| 并发建号 ID 唯一 | `db_create_user` × N 线程 | 所有用户 ID 全局唯一 | T1-D（原子 ID） |
| 并发追加题目无丢失更新 | `exams_append_question` × N 线程 | 卷内题目数 == N | T1-E（读改写事务） |
| 并发扣次额度计数一致 | `teacher_api_resolve(charge=1)` × N 线程 | `teacher_ai_usage.used == N` | T1-A（连接池）、T1-E |
| kv_store 表名并发安全 | 多命名空间并发 `kv_set` | 各命名空间数据完整、无错位 | T1-C（safe_table_name 去静态共享） |
| Session 并发创建无丢失 | `session_create` × N 线程 | 唯一有效会话数 == N | T1-B（Session 加锁） |

## 为什么 T1-F/G/H 没有对应单元测试

- **T1-F（MHD 线程池）**：是「启用并发」的动作，不是共享状态修复；其正确性由上述 5 个存储层测试 + 线程池开启后的 HTTP 压测（T0-1 基线）共同验收。
- **T1-G（libcurl 连接复用）**：纯性能优化，无正确性不变量，用压测对比验收。
- **T1-H（nginx 静态卸载）**：部署层，无单元测试。

## 运行

```bash
cd server
bash tests/concurrency/run.sh
```

- 改造前（当前 main，单共享连接 + 无应用层锁）：预期**失败**（复现缺陷），退出码非 0。
- T1-A~E 落地后：预期**全部通过**，退出码 0。

## 接入主套件（T1-A~E 完成后）

1. 在 `tests/run_tests.sh` 的 `COMPILE_RULES` 增加一行编译 `concurrency_unit`；
2. 新增 `tests/concurrency/case_unit.sh`（引用 `AQB_TEST_BIN_DIR/concurrency_unit`）；
3. 删除本目录的「独立运行」说明，纳入 `make test` 的 Phase 1。
