# 从 0.1.0 迁移到 0.2.0

## 切换与回退

1. 保留 v1 客户端、配置、密钥和数据库。停止上游投递，按原协议处理剩余上下文请求与回执。用 `runtimectl diagnose` 检查任务，再按旧流程备份。
2. 为 v2 创建新目录、数据库、客户端命名空间及独立管理令牌。并行部署时更改两组监听端口。不要直接修改 SQLite 的 user_version。旧回执及业务状态由原应用保留。
3. 以 `configs/v2.json` 为起点，先用 Mock 验证契约和路由。在每个命名空间先发布 Skill，创建组，再批量注册主体与版本绑定。组成员也可单独建立，无须主体记录。
4. 新客户端切换到 `sdk/typescript/index.ts` 或 `sdk/cpp/runtime_agent.hpp`。对同一次操作持久化同一个请求 ID。只将新请求发送到一个版本。切回时先核对未知费用、未完成任务和幂等记录。两个版本不共享去重表。
5. v1 仍可通过 `configs/demo.json`、`examples/v1.mjs` 和 `sdk/typescript/v1.ts` 使用。旧版服务入口保留在 `src/legacy.cpp`，旧供应商消息模板位于 `src/legacy_wire.cpp`。

| 原流程 | v2 调用方动作 |
| --- | --- |
| 注册后自动唤醒并入队 | 显式创建、更新、采样或推进组，应用选择后续计算 |
| 领取上下文请求，再提供材料 | 给 infer 或 invoke 一次提交完整输入 |
| actions 固定动作集 | 在输出契约中选择 text、choice、structured 或 tool_call |
| AwaitingCommit 和业务 ack | 读取 Completed.output，应用独立执行版本校验与提交 |
| 合成层级占比 | 仅供 runtime-sim 使用的 simulation.agent_target_per_mille |

## 直接推理示例

在 `Authorization: Bearer <client-token>` 下调用 `POST /v2/infer`。预检改用 `POST /v2/inference/estimate`。预检不会占用推理槽、调用生成接口或记账。使用外部计数器时，预检会把最终模型请求发送给该计数器。

```json
{
  "request_id": "sample-001",
  "instruction": "Echo the input",
  "input": "hello",
  "output": {"mode": "text"},
  "compute": {"preferred_tier": "L1", "maximum_tier": "L2", "max_output_tokens": 96},
  "execution": {"timeout_ms": 8000, "max_attempts": 1},
  "privacy": {"allow_cloud": false}
}
```

请求体 request_id 与 HTTP Idempotency-Key 同时存在时必须一致。省略两者时服务生成 ID，首次响应丢失后客户端无法凭空恢复该 ID。请求摘要覆盖主体标识与规范化 JSON 内容。重复请求先查原结果，同键异参返回 409。X-Trace-Id 用于链路跟踪。鉴权令牌映射命名空间，跨空间请求不能读取其他空间的定义、组或结果。

默认等待技术终态。HTTP 200 也可能携带 Failed、TimedOut、Cancelled 或 Unknown。长任务可发送 `Prefer: respond-async` 取得 202，使用 `GET /v2/requests/{id}` 或 `POST /v2/requests/{id}:cancel`。批量推理一次最多 128 项，每项有独立 request_id、request 和可选 agent_id，逐项返回状态，部分成功不会回滚其他项。网络中断后先查询或用原键重放。付费请求结果不明时保留预扣，核账前不要换键重投。取消仅尽力终止远端调用。

## 组与时钟

- `POST /v2/activation/groups` 接收 group_id、members 和可选策略。成员含 agent_id、weight 和 period_ticks。独立强度模式按权重总和除以 mean_ticks 计算速率，固定密度和无放回模式按 density 除以 mean_ticks 计算。stochastic 关闭后仍可使用周期触发和信号。显式 seed 用于重放，缺省随机流由配置种子、命名空间和组标识派生。
- `POST /v2/activation/advance` 需要 group_id、delta_ticks。给每次逻辑推进分配新 request_id。has_more 为真时保留请求中的所有原参数，将 next_cursor 作为下一页 cursor，每页最多 1024 项。中断后可从已知页重放。分页未结束时修改组或发起另一轮推进会收到 409。按组串行消费并保存进度。
- `sample` 进行单次加权抽样。数值 signals 使用衰减、累计、向上越阈和冷却。外部和仿真时钟由调用方驱动。realtime 组通过后台循环推进，使用 drain 读取有限缓冲。重启从已保存时间继续，未启用离线补偿。网络超时、队列截止和 UTC 日预算独立于逻辑时间。
- `PUT /v2/agents/{id}` 使用递增 revision。显式 groups 替换该主体的组关系，省略时保留独立维护的成员关系，disabled 移除现有组成员资格。skills 用于建立指定版本的引用，解除绑定使用专用 DELETE。agents:batch 限 500 项，单批位于同一事务。

## Skill 和输出边界

调用 `skills:validate` 检查定义，再发布并绑定。相同版本只允许相同定义，新版本由应用显式迁移绑定。弃用阻止新绑定，原绑定可继续调用。删除前先解除引用，已删除版本不能重用。配置预置的 Skill 在启动时向每个命名空间发布，永久删除前同步移除配置。排队请求已固定渲染输入和版本。

模板只支持 `{{input}}` 与顶层字段引用。输入在渲染前校验。输出支持文本、字符串选择、嵌套结构和单个工具调用建议。工具由调用者自行授权与执行。Schema 支持对象及必填字段、布尔 additionalProperties、数组与元素、长度、枚举、数值区间、基础类型和版本标记。省略 additionalProperties 时保留额外字段。未支持的关键字如 $ref 会拒绝。声明 native_schema 时使用原生结构约束，其余情况在消息中提供 Schema。Runtime 对两种结果都做本地校验。read_set 原样返回且不进入供应商请求。

## 推理与资源

- 通过 `GET /v2/models` 查看声明能力和槽位。preferred_tier 是选层下界，maximum_tier 是上界。按输出类型、required_capabilities、输入、输出预留、上下文窗口、max_batch_tokens 与费用筛选，再根据空闲槽、预期延迟、层级偏好与成本排序。预检是实时快照，不能保证后续可用性。
- conservative 使用最终序列化请求字节数加 overhead 作为保守估计。approximate 对 UTF-8 码点应用 tokens_per_char 和 safety_factor。model 读取 JSON 字符串数组词表，按最长前缀匹配，缺失时逐字节退回，仅适用相同分词规则。精确 BPE 等应接入可信 external 计数服务，其 POST 接收完整请求并返回 `{"tokens":120}`。按模型校准聊天模板和特殊令牌开销。
- 将 mode 设为 live，按层配置 local、gpu 或 cloud 以及完整的兼容聊天补全端点。在 billing.cloud_allowed_hosts 显式允许各目标主机。local/gpu 的 HEAD 检查只验证可达性。云端使用 HTTPS、独立原始令牌文件、正数 flat_micro_usd、日预算和 allow_paid。调用云端还需请求允许，绑定模式也需 Skill 允许。cloud 不使用外部计数器。供应商返回必须包含 usage 和完整 finish_reason。后端负责连续合批、KV 缓存及显存隔离。
- 按模型槽位创建有界执行池。分层选择之后使用六池 DRR、截止时间、加权虚拟运行时间及等待老化。预留份额可借用，Controller 根据占用率调节后台准入。可选 scheduler.rate_limits 按实例、层、命名空间请求数与令牌数扣减。队列满或同步等待者达到 12 个时返回 429，暂停或存储不可用返回 503，调用方应遵守 Retry-After。结构不兼容返回 422。
- 单次尝试按 flat_micro_usd 预留整数微美元。max_cost_micro_usd 约束单请求累计尝试。UTC 日预算按实例分为 agent 与 task，独立于命名空间限流。账本含预留和未知金额，不能直接当作实际供应商发票。服务重启后运行中请求标记 Unknown，模型配置变更时旧排队请求标记 provider_changed。

## 存储与运维

SQLite 采用单进程独占、WAL 和 FULL 同步。memory 走 SQLite 内存数据库，进程退出即丢失。配置 retention 的单位为秒。输入只在执行和恢复期间必需，默认结束即清。输出默认保存 300 秒，过期后幂等期内返回 output_expired，不重复执行。输出 TTL 为零时只有正在等待的同步调用可以取得正文。异步调用请设置足够长的 TTL。默认幂等窗口 86400 秒，到期后可再执行同键请求。

激发历史为零时仍保留恢复与去重所需的分页结果，期限取激发历史与幂等窗口的较大值，未完成分页受保护。技术日志仅记录编号、时间和状态。账本按 UTC 日清理，当前预算窗口和未知预留会保留。逻辑清理不保证物理擦除 WAL、卷快照或供应商副本。请限制文件访问和备份保留时间。

```sh
runtimectl ready configs/v2.json
runtimectl diagnose configs/v2.json
runtimectl reload configs/v2.json
runtimectl checkpoint configs/v2.json
```

热加载允许调度和预算等策略变更，监听端口、模型、时钟、存储、激发默认值与预置 Skill 需重启。备份前停止上游新请求并等待活动计算结束。checkpoint 在同目录导出脱敏副本并移除任务输入、结果、摘要和技术日志。恢复时停止服务，把副本放在新目录并指向新路径，勿与旧 WAL 混用。副本仍含注册定义、组、幂等与账本数据。大库导出会占用与数据库规模相关的内存，应安排维护窗口。

监控 `/readyz` 与 `/metrics`。核心计数为 runtime_activation_total、runtime_admission_total、runtime_inference_total、runtime_completion_total、runtime_rejected_total、runtime_deferred_requests_total、runtime_retry_total 和 runtime_tokens_total。按 tier 查看 runtime_slots、runtime_running、runtime_utilization、runtime_admission_ratio 和 runtime_circuit_open。进程计数在重启时重置，限流延后按发生次数统计。
