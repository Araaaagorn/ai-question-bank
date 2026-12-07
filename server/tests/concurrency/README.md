# T0-2 并发正确性测试脚手架

> 状态：**已接入 `make test` Phase 1**（T1-A~E 落地后五个不变量全部转绿，
> 作为并行化改造的持续回归门禁）。独立复跑方式见下文「运行」。

## 目的

用「多线程共享同一共享状态」直接调用存储层函数，断言各 T1 工作项对应的
**确定性不变量**——改造前它们被违反（复现缺陷），T1-A~E 落地后必须全部成立，
任何一次回归（如有人 reintroduce 共享可变状态）都会在这里红。

## 测试 ↔ T1 工作项映射

| 测试 | 并发场景 | 不变量 | 对应 T1 工作项 |
|------|----------|--------|----------------|
| 并发建号 ID 唯一 | `db_create_user` × N 线程 | 所有用户 ID 全局唯一 | T1-D（原子 ID） |
| 并发追加题目无丢失更新 | `exams_append_question` × N 线程 | 卷内题目数 == N | T1-E（读改写事务） |
| 并发扣次额度计数一致 | `teacher_api_resolve(charge=1)` × N 线程 | `teacher_ai_usage.used == N` | T1-A（连接池）、T1-E |
| kv_store 表名并发安全 | 多命名空间并发 `kv_set` | 各命名空间数据完整、无错位 | T1-C（safe_table_name 线程局部） |
| Session 并发创建无丢失 | `session_create` × N 线程 | 唯一有效会话数 == N | T1-B（rwlock + 值拷贝语义） |

## 为什么 T1-F/G/H 没有对应单元测试

- **T1-F（MHD 线程池）**：是「启用并发」的动作，不是共享状态修复；其正确性由上述 5 个存储层测试 + 线程池开启后的 HTTP 压测（T0-1 基线）共同验收。
- **T1-G（libcurl 连接复用）**：纯性能优化，无正确性不变量，用压测对比验收。
- **T1-H（nginx 静态卸载）**：部署层，无单元测试。

## 运行

```bash
cd server
bash tests/concurrency/run.sh      # 独立编译运行（与 make test 等价）
make -C server test                # Phase 1 会自动执行本测试
```

- 改造前（T1-A~E 之前的 main）：五个测试全部 FAIL（复现缺陷），退出码非 0。
- T1-A~E 落地后：全部 PASS，退出码 0；此后作为 `make test` 的常规回归。

## 接入主套件（已完成）

1. `tests/run_tests.sh` 的 `COMPILE_RULES` 增加 `concurrency_unit` 规则（含 `src/ids.c`）；✔
2. 新增 `tests/concurrency/case_unit.sh`（引用 `AQB_TEST_BIN_DIR/concurrency_unit`）；✔
3. 本目录纳入 `make test` Phase 1（`case_unit*` 模式自动发现）；✔
4. `case_unit.c` 已迁移到 T1-B 的值拷贝 Session API 与 T1-A 的显式传连接签名。✔
