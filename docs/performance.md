# 0.1.0 容量实验

## 先看运行中的服务

[实测快照](../benchmarks/results/windows-live.json) 来自 Windows 11 x64，LLVM MinGW 20.1.0，C++23 Release，SQLite 3.49.1，Node 26，Python 3.12。进程可见 8 个逻辑处理器，未限制为参考机规格。测试脚本只使用公开 HTTP API 和新建的临时卷。模型均为 Mock，配置为 [12/2/1](../configs/runtime-capacity.json)，平均占槽 2 秒，对数正态分布，变异系数 1，时钟倍率 6。

| 指标 | 本次观测 |
| --- | ---: |
| 8 个客户端并发注册 10,000 个主体，暂停调度 | 9.234 秒 |
| 恢复后采样 | 60.109 秒 |
| 自主候选 / 已合并 | 177 / 3 |
| 返回授权材料 / 派发 | 173 / 173 |
| 已确认 / 在途 / 排队 | 166 / 7 / 1 |
| 内部选取 p99，173 个样本 | 105.7 微秒 |

计数可核对，177 − 3 = 166 + 7 + 1。选取计时从检查域可用后开始，首项包括本批 SQLite 就绪查询和堆构造，后续项计下一次选择，截止选出任务，排除模型、应用、预算预扣和持久写入。结束时直接截取快照，没有等待排空。初次试跑发现管理连接在注册期间空闲超时，脚本已改为各管理动作分开连接，上表来自修正后的完整运行。

```sh
python benchmarks/live_smoke.py dist/bin/runtimed 60
```

这是短时功能与负载检查。单次结果无法验收 Linux 4 vCPU、8 GiB、SSD 的内部选取门槛，也不能外推生产日吞吐、真实 GPU 容量、24 小时资源增长或端到端 p99。AgentControlBlock 在本机为 40 字节，不含容器、索引、堆分配、数据库、线程栈或工作集。

## 离散仿真

基线理论值来自各组人数 × 518400 ÷ 平均模拟秒数之和，每现实日 261,912 次。每个实验从种子 42 至 71 运行 30 轮，每轮 7 个模拟日，对应 100,800 现实秒。基线平均 305,407.47 次到达，折算每现实日约 261,778 次。固定密度下增加 S 人数不改变该组总强度。独立强度下把 28 人从 E 移到 S，理论值增为每天 503,776 次。

| [原始 CSV](../benchmarks/results) | S 人数 | L1 槽 | 额外事件 | 每轮平均到达 | L1 利用率 | 每轮排队 p99 均值 | 每轮平均超期 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| [基线](../benchmarks/results/slots8.csv) | 12 | 8 | 0 | 305407.47 | 74.86% | 5.685 秒 | 3.00 |
| [扩容](../benchmarks/results/slots12.csv) | 12 | 12 | 0 | 305407.47 | 49.91% | 0.188 秒 | 1.00 |
| [事件](../benchmarks/results/burst8.csv) | 12 | 8 | 20% | 366494.37 | 89.57% | 27.481 秒 | 1017.60 |
| [事件扩容](../benchmarks/results/burst12.csv) | 12 | 12 | 20% | 366494.37 | 59.90% | 1.065 秒 | 1.33 |
| [固定密度](../benchmarks/results/fixed40.csv) | 40 | 8 | 0 | 305407.47 | 74.86% | 5.690 秒 | 3.70 |
| [独立强度](../benchmarks/results/independent40.csv) | 40 | 12 | 0 | 587429.93 | 95.27% | 33.811 秒 | 4065.60 |

每轮先用同一聚合随机时钟、Fenwick 抽样器生成到达，再按千分比抽取层级、对数正态样本生成服务时长。各域复用内核 Scheduler，只有 self 池有请求。额外事件在每次到达时按概率追加一条独立服务请求。假设各请求独立，关闭合并、升级、重试、控制器和上下文往返。模拟器在槽位可用时利用已抽出的服务时长判定是否赶得上期限，赶不上计入超期且不占槽。这会低估未知服务时长的真实代价。排队分位数只统计完成项，利用率按所有完成项的服务时间除以采样宽度与槽数，包含尾部排空。均值为各轮分位数平均。CSV 中 dispatch_hash 是重放比较值。

当前结果支持把 12/2/1 作为下一轮实机测试起点，尤其是额外事件负载。独立强度场景 40 名 S 时需要重新测算，不能复用基线推荐。

```sh
runtime-sim configs/runtime.json 30 7 > slots8.csv
runtime-sim configs/runtime-capacity.json 30 7 > slots12.csv
runtime-sim configs/runtime.json 30 7 12 independent_rate 20 > burst8.csv
runtime-sim configs/runtime-capacity.json 30 7 12 independent_rate 20 > burst12.csv
runtime-sim configs/runtime.json 30 7 40 fixed_density > fixed40.csv
runtime-sim configs/runtime-capacity.json 30 7 40 independent_rate > independent40.csv
python benchmarks/summarize.py
```

汇总脚本默认读取 benchmarks/results。核对每轮守恒、种子序列与 6 组计数，按 30 轮汇总泊松均值的 5 倍标准差作为容差。复现文件放入同名目录后可再次校验。

## 后续 HTTP 压测

运行中的服务可使用 `runtime-bench http://127.0.0.1:8080 client-token.secret 3 7200 32` 发起 40 分钟的直接任务。令牌文件只含一个客户端令牌。第三至五个参数为每秒请求、总请求数、并发发生器上限。输出 CSV 含计划、发送、接收、结果、确认相对毫秒时间。发生器落后超过 100 ms 的项标为 generator_overload，不能把这些项当作服务成功。结果由 20 ms 间隔查询取得，不能测首 Token。建议分开报告 10 分钟预热、30 分钟采样并重复三次。当前仅做了工具连通性验证，未执行长压或付费调用。
