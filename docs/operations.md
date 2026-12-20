# v1 接入和运行手册

## 数据与时钟

- Runtime 只输出 actions 中的单个字符串。调用方在一个业务事务内检查主体版本、read_set、有效期和动作权限，以 result_id 做唯一约束，写入结果并保存回执。网络断开时复用同一回执。模型返回的文本不会作为命令执行。
- 服务持有逻辑时钟，clock.scale 为现实秒对应的逻辑秒。暂停和离线区间不补发。进程内 deadline 用单调钟经过的时间计算，持久化为 Unix 毫秒，重启时以系统时间恢复。账本独立使用 UTC 自然日。
- 单个主体可有多条 Queued 记录，SQLite 部分唯一索引保证最多一个 Ready、Prepared、Running、Backoff 或 AwaitingCommit。更新至更高 version 后旧任务失效，即使旧模型随后返回也不会写入新提案。sleeping 可由新版激活，revoked 禁止接收事件，deleted 是禁止复用 ID 的墓碑。物理删除需要离线数据治理。
- 事务、预算预扣和运行状态先落盘，模型网络请求在工作池中执行。每个模型槽最多一个请求。读集由应用权威验证，服务无法独自判断外部数据是否已变化。
- 每组一条独立随机流，按 namespace 和 profile 隔离。profile.count 是仿真人数和固定密度基准，服务只使用实际注册成员。注册不填 profile 就关闭随机激发。period_sim_seconds 为 0 关闭周期唤醒。可用 independent_rate、fixed_density、shuffle_epoch。注册变更后下次激发前按 ID 重建索引，大批量导入前先 pause，完成后 resume。常规到期按时间轮和 Fenwick 树处理。

## 协议

凭据文件格式见 [开发样本](../examples/demo.secret.json)。clients 的键是命名空间，值是互不相同的 Bearer 令牌，admin 单独使用。服务没有入站 TLS，使用私有网络并在可信代理终止 TLS。健康与汇总指标端点无需令牌，限制访问范围。请求体上限 64 KiB，批量最多 256 条，按项返回状态。请求可带 X-Trace-Id，响应含 schema_version、request_id、trace_id。

1. PUT /v1/agents/x，提交 `{"version":1,"profile":"D","weight":1}`。同版本同载荷可安全重送。
2. POST /v1/agents/x/events，提交 `{"event_id":"e1","type":"changed","version":1,"ttl_ms":60000}`。只对确实可合并的信号填写 merge_key。同代理、来源、对象、主题、池与因果父项的排队记录在 1 秒内可合并。明确的事件版本变更会使上一批失效。配置 activation.threshold 可过滤低强度常规信号。转发已确认结果须带 parent_result_id，超过 max_hops 返回 409。
3. POST /v1/work:poll，提交 `{"cursor":0,"wait_ms":1000}`。每批最多 32 条，最多并行 8 个长轮询。cursor 只影响本次读取。断线从上次处理完毕的水位或 0 开始。未确认结果可以重投。
4. 对 context 类型，PUT /v1/tasks/{id}/context，提交 `{"nonce":"从轮询取得","context":{"read_set":{"doc":7},"material":"授权摘要","actions":["hold","continue"]}}`。nonce 和载荷重放稳定。取材不占推理槽。min_tier 是 1 到 3，max_output 可收紧输出。默认禁止向云端发送。
5. 对 result 类型，处理后 PUT /v1/results/{id}/ack，提交 `{"status":"accepted","commit_ref":"业务事务引用"}`。也可报告 stale、rejected、expired。仍在期限内的主体任务报告 stale 时重新请求材料。结果号在本实例与任务号相同，应用跨实例去重需额外带实例身份。
6. 直接任务通过 POST /v1/tasks 提交 `{"context":{"material":"摘要","read_set":{},"actions":["yes","no"]}}`，必须提供 Idempotency-Key。GET /v1/tasks/{id} 查询进展，POST /v1/tasks/{id}:cancel 请求终止。已交付结果不能撤销。SDK 超时后仍可用原键查询或重送。相同键不同载荷返回 409。429 和 503 可退避后重试，422 需修正输入。

## 路由和预算

模型层级和激发等级互相独立。实际选择满足 min_tier、输入上限、输出上限与外发授权的最低等级。输入按序列化 UTF-8 字节加 64 估算，结果输出必须是白名单动作。agent_target_per_mille 只用于生成合成负载。格式错误最多升一级，网络或 429 在原层重试。累计三次失败后暂停该层两秒，再试一个请求。尝试上限最多 2。

配置 mode 为 live 后，可将某个 models 层改为下列格式，另在 billing.cloud_allowed_hosts 显式列出 infer-small。gpu 模式使用同一兼容 API 并发提交独立请求，连续合批与 KV 隔离由独立引擎负责。启动会向本地与 GPU 模型发送一条中文格式探针。提供方应返回 finish_reason 为 stop、content 为 JSON 字符串如 `{"action":"确认"}`，并附 usage.prompt_tokens 和 usage.completion_tokens。

```json
{"provider":"local","model":"deployed-model-revision","endpoint":"http://infer-small:8101/v1/chat/completions","max_input":2048,"max_output":96,"temperature":0.2,"slots":8}
```

cloud 限 Linux TLS 构建。必须指定 HTTPS、服务端 credential_file、精确主机白名单和正整数 flat_micro_usd。仅允许外部网关能保证每次固定价上限的情况。billing.allow_paid、上下文 allow_cloud 与对应 agent 或 task 日预算全部满足才能调用。付费探针不会自动运行。未核实价格、数据授权或供应商能力时保持关闭。账本按预留上限计费，未知结果保持冻结。对按实际 Token 计费且无上限保证的端点，不能据此宣称硬预算安全。

可选 scheduler.rate_limits 对四维令牌桶原子扣减。示例 `{"instance_rps":100,"namespace_rps":20,"tier_rps":50,"namespace_tokens_per_minute":120000}`。每个桶初始容量为对应一秒或一分钟的上限，按时间连续补充。Token 按估算输入加允许输出保守扣减。额度不足延后 250 ms，不增加 attempt。controller.enabled 设为 false 可做固定并发对照。

## 运维和故障

- /livez 报告进程，/readyz 报告存储与准入，/metrics 公开汇总计数、各层占用、熔断、反馈系数与最近最多 4096 个选取样本的 p99。进程指标重启归零，diagnose 的任务与费用来自持久库。
- runtimectl validate 先校验候选文件。reload 可切换调度、预算、Mock 故障与路由参数，接口、存储、模型、激发、时钟、分组和运行模式变化返回 409 并要求排空重启。保留上一份合法文件，回滚时恢复文件再 reload。任务保留创建时策略号、截止时间和尝试上限，共享调度资源服从当前配置。
- pause 暂停逻辑时间和派发，仍接受注册和排队。drain 停止新增请求和派发，允许回执及取消。resume 恢复。服务退出等待最多 3 秒在途完成，网络关闭还可能受连接超时影响。重启后 Running 记录标记 Failed/unknown_outcome，ledger 标为 unknown。先对账再决定是否用新键重发。
- checkpoint 在同目录生成 runtime.db.backup.时间戳，备份过程中单写者暂停。恢复时先停止实例，保留整个旧卷，在新空目录将备份副本用作数据库，配置指向副本，验证 diagnose 和未确认结果后再切流。不要把旧 WAL 混入新目录。恢复到较早水位前须核对后续业务回执与费用。不要直接复制运行中的主库文件。
- 磁盘写入异常会停止新准入。检查卷剩余空间、权限和 WAL 后恢复并重启。上下文和凭据需分别按敏感数据管理，卷由部署方加密和限制访问。不要把开发 Secret 或真实数据放进镜像。
