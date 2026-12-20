# O1 隔离恢复演练

本流程禁止使用真实 Key 进行自动测试。主密钥由密钥保管方提供，内部服务token、Redis/B2/审核/告警凭据由各自渠道提供；不要贴到聊天、Git、清单或演练截图中。

## 备份

构建 `make -C server build` 后生成 `server/credential-check`。运行账户可读数据库和WAL、写备份目标，并通过受保护环境获得AI_KEY_ENCRYPTION_KEY和AI_MASTER_KEY_ID。完整参数见 `python3 scripts/ai_backup.py --help`。

```sh
python3 scripts/ai_backup.py \
  --database /srv/ai-question-bank/data/main.db \
  --output /srv/backups/aqb/drill-001 \
  --master-key-id teaching-key-1 \
  --config /etc/ai-question-bank/platform.json \
  --credential-check server/credential-check
```

目标必须不存在，失败只清理本次创建的临时目录。持续写入WAL时固定只读快照，再用SQLite backup API复制，不复制运行中的主库文件，也不依赖强制checkpoint。大库备份会暂时保留更多WAL，默认60秒超时；应按部署容量设置调用函数的timeout或安排适当窗口。

成功包包括 database.sqlite3、可选platform.json和manifest.json。清单包含文件校验值、HMAC、数据库/配置/主密钥版本、代码版本及脱敏运行配置。无service token、无模型完整Key、无主密钥原文。数据库仍包含业务敏感数据，只授权备份账户及恢复人员读取。

定时流程使用ai_backup_daily.py及backup.service/timer。backup.env只注入DATABASE_PATH、AI_BACKUP_ROOT、AI_MASTER_KEY_ID、AI_KEY_ENCRYPTION_KEY及可选配置文件路径，不放内部服务token。备份介质、异地副本和主密钥不能共用同一泄露渠道。

## 空目录恢复

先准备匹配版本的源码/二进制，并由密钥渠道注入对应主密钥。运行：

```sh
python3 scripts/ai_restore.py \
  --backup /srv/backups/aqb/drill-001 \
  --output /srv/restore-drill/run-001 \
  --master-key-id teaching-key-1 \
  --credential-check server/credential-check
```

输出必须不存在或为空。脚本不会覆盖原库或自动修改生产DATABASE_PATH。校验失败中止，不发布恢复目录。先验证签名、版本与校验值，再做integrity_check、foreign_key_check和全部AES-GCM凭证解密；凭证内容不输出。成功后写restore-report.json。

恢复副本失效旧会话，用户重新登录。queued任务从SQLite重建Stream事件，未调用模型的running任务重新排队；已调用模型的running任务失败为AI_RECOVERY_REQUIRED，人工核对供应商/B2，不自动重跑。不能把进程重启描述成模型可以从半个输出续跑。

## 隔离启动与验证

1. 选择未占用的本机端口和独立Redis目录/Stream命名空间；设置WEB_ROOT为同版本静态资源。
2. DATABASE_PATH指向恢复副本；AI_PLATFORM_CONFIG_FILE指向恢复配置。根据清单runtime_environment核对非敏感配置，不能把生产旧.env直接复制到演练目录。
3. 注入独立的测试服务token。Pi设AI_MOCK=1；审核、语义、预算和告警接收器使用本地替身；不得调用收费供应商。
4. 使用备份中的测试教师账号重新登录，读取恢复题目，检查教师配置只返回masked_key，创建Mock解答并查询到succeeded。
5. 用旧用户token验证失效。再以学生验证题目所属教师的调用资格和次数边界。
6. 模拟错误AI_MASTER_KEY_ID、错误主密钥、篡改清单/数据库以及非空目标目录，均应失败，原库凭证密文和配置保持原样。
7. 收集不含秘密的restore-report、测试计数和时间。停止演练进程，只清理明确的演练目录；不得让生产与演练共用数据文件或Redis命名空间。

自动等价演练：

```sh
python3 -EB server/tests/ai_platform/check_platform.py
```

它使用临时账号、随机主密钥、双C/Pi、真实本地Redis和持续写线程；完成空目录恢复、凭证解密、教师登录、读题及Mock任务成功。自动测试不需要生产账号密码。

## 正式切换与回退

正式恢复另设维护窗口，停止全部旧写入实例和dispatcher，先保留现库完整备份，核对恢复点之后可能丢失的业务写入，再由运维切换DATABASE_PATH并按同一配置启动。不要将已恢复数据库与旧内存Pi任务混用。恢复会回到备份时刻，备份之后的供应商消耗和B2记录需对账；不承诺外部账本随SQLite回滚。

monitor的本地降级告警库不含教师凭证，可在停止monitor后另行备份；主库包含常规告警状态与通知待发送记录。恢复通知可能重投，接收器必须按event_id去重。
