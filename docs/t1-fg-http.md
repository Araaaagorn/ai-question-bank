# T1-F / T1-G HTTP 并发与连接复用

本分支基于团队 main 的 8938d5a，T1-A～E 的 Session、ID、KV、连接池与事务改造已通过 #42、#46 合入。功能范围为 C HTTP 调度和 C→Pi 传输，公共业务接口沿用现有契约。

## 启动与配置

默认 MHD_MODE=thread_pool、MHD_THREADS=8、MHD_CONNECTION_LIMIT=256，默认值沿用 concurrency.h 派生关系。DB_POOL_SIZE 至少为 MHD_THREADS，config_load 会向上调整。非法值回退默认并记录变量名，不输出原始值。

固定池使用 MHD_USE_INTERNAL_POLLING_THREAD 与 MHD_OPTION_THREAD_POOL_SIZE。线程数为 1 时使用单个 polling worker 作为基线。MHD_MODE=thread_per_connection 为调试回退，连接总数仍受 MHD_CONNECTION_LIMIT 限制，worker 数由活动连接决定。连接池耗尽时沿用 T1-A 的超时背压。配置修改后重启 C。

所有 seed、数据库和 libcurl 初始化先于 worker 创建。MHD_stop_daemon 等待 worker 停止及请求完成回调归还 DB 连接，再关闭 curl handle 池、执行 curl_global_cleanup、最后关闭数据库池。启动失败也按此顺序释放。忽略 SIGPIPE，避免客户端断开或失效长连接使进程退出。

## libcurl 生命周期

ai_client_init 创建容量上限，easy handle 按需分配。固定池容量等于 MHD_THREADS，调试模式等于连接总上限。请求独占借用，网络执行期间不持池锁，池满返回 503 AI_BUSY。ai_client_close 只在 worker 已结束后调用。独立调用方未初始化池时保留一次性 handle 行为。

每次完成后 curl_easy_reset 清除请求方法、POST body、用户头与回调指针，同时保留连接及 DNS 缓存。默认复用 Pi HTTP/1.1 keep-alive，服务端关闭连接时下次重新建连。请求响应限制、超时、代理绕过、禁止重定向、协议白名单与脱敏错误行为继续生效。

设计采用互斥借还的 easy handle 池。libcurl 官方说明允许 handle 在线程间转移，但不可同时使用同一个 handle；CURLSH 的连接缓存不支持跨线程共享。因此这里不使用跨线程 CURLSH 连接缓存。

[libcurl 线程安全说明](https://curl.se/libcurl/c/threadsafe.html)
[curl_easy_reset 缓存语义](https://curl.se/libcurl/c/curl_easy_reset.html)

## 验证

make lint build test 运行全部回归，http_concurrency 组使用独立临时数据库和本地 HTTP/1.1 Pi 替身。

新增回归检查同一 worker 下复用连接、不同用户轮换头、POST→GET→DELETE 方法/body 清理、内部 401、非法 JSON、超长响应、超时后的恢复、服务端主动断连重连、客户端提前断开，以及单 worker/四 worker/每连接一线程三种调度。慢内部调用期间发 health 请求对比调度延迟，并验证并行上游请求数不超过固定 worker 数。测试不访问真实模型。

这些结果验证本机受控负载的正确性和调度解耦，线上 P99/吞吐仍需在目标部署、真实题库和预期负载下测量。全部 worker 同时阻塞时其他请求仍会排队；更深层异步化属于 T3-A。

本轮 make lint build test 全部通过，C11 -Wall -Wextra 零告警。Pi 21 项、C 测试组 43 个顶层用例（含 T0-2 并发正确性与新增 HTTP 回归）、前端 37 项通过。

受控测试对内部 HTTP 请求加入 600ms 延迟，在其执行期间发起健康检查，结果如下。数据为本机单次调度检查，不是生产 P99。

| 模式 | worker 配置 | 健康检查耗时 | 实测最高上游并行数 |
| --- | --- | --- | --- |
| thread_pool | 1 | 644.0ms | 1 |
| thread_pool | 4 | 1.8ms | 4 |
| thread_per_connection | 每连接一线程 | 1.8ms | 4 |

启动示例（WSL，已有本地配置时）：

```bash
cd /home/hanamiya/projects/ai-question-bank-t1-fg
MHD_MODE=thread_pool MHD_THREADS=8 DB_POOL_SIZE=8 make -C server run
```

只跑本次回归可运行 make -C server build，然后在 server 目录运行 python3 tests/http_concurrency/check_http.py。测试自己启停服务，使用随机空闲端口。
