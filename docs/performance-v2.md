# 0.2.0 量化报告

## 理论容量

万人基线沿用六组参数。时钟倍率为 6，按各组人数乘 518,400 再除以各自的平均逻辑秒数求和，每现实日的期望自主候选数为 **261,912**。v2 的激发和推理独立，真实模型请求数取决于应用选择、额外直接调用与重试。

## 离散事件模拟

使用 configs/simulation.json 的 10,000 个主体，L1/L2/L3 槽位为 12/2/1。每轮 7 个模拟日，对应 100,800 现实秒，种子 42 至 71。合成任务按千分比 989/10/1 分层，模拟占槽时长均值 2 秒，变异系数 1。为对照旧基线，模拟器把每个到达都投入合成调度。

[30 轮原始 CSV](../benchmarks/v2/simulation.csv) 与 [v1 同参数结果](../benchmarks/results/slots12.csv) 解析后逐字段一致，包括 dispatch_hash。总到达 9,162,224，完成 9,162,194，过期 30，拒绝 0。每轮平均到达 305,407.47，折算约 261,778 次/现实日。各轮队列等待 P99 的算术平均值为 188.35 毫秒，三层平均占用率分别为 49.91%、3.02%、0.61%。其他槽位与突发对照保留在 [v1 报告](performance.md)。

## Windows 本机 Mock 服务

使用 LLVM MinGW 20.1.0 Release、SQLite 3.49.1 WAL、回环 HTTP，独立客户端进程。两项实验分别在新库执行，计时范围不同。

| 实验 | 方法 | 观测 |
| --- | --- | --- |
| 注册和绑定 | 先发布 1 个 Skill，随后串行提交 40 批，每批 250 个主体，计时含请求编码、HTTP 与事务 | 两次 Release 回归分别为 0.922 秒和 1.078 秒，校验 10,000 个引用 |
| 同步直接推理 | 10 个客户端线程，目标 40 请求/秒，400 条请求，使用 v2.json 固定 Mock 服务时间 100 毫秒 | 400 次 Completed，观测 39.528 次/秒，P50 127.51、P95 143.78、P99 146.89 毫秒 |

[客户端逐请求记录](../benchmarks/v2/mock.csv) 中，延迟为 result_ms 减 send_ms，按最近秩取分位数。完成速率为总数除以从计划起点到最后响应的时间。v2 不经过业务回执，receipt_ms 和 ack_ms 均标为 -1。此短测未定位饱和点，也未执行万人同时推理、长稳或断电恢复实验。

## 复现

使用源码根目录和 Release 构建。输出写入 build 以保留原始记录。Windows 可为可执行文件添加 .exe 后缀。

```sh
build/release/runtime-sim configs/simulation.json 30 7 > build/replay.csv
python benchmarks/v2_smoke.py build/release/runtimed build/mock.csv
python tests/v2.py build/release/runtimed V2.test_A01_A02_A05_A14
```

压测自有服务可调用 `runtime-bench BASE CLIENT_TOKEN_FILE RATE_PER_S REQUESTS WORKERS v2`。令牌文件只放原始客户端令牌。该程序会实际提交请求，运行前确认目标与费用策略。

## 真实模型

尚无真实 GPU 或付费 API 的性能数据。HTTP 测试端点只验证请求、计数和输出校验。正式选型需分别记录模型与分词器版本、输入和输出分布、硬件与批处理、首 Token 和总耗时、拒绝率、吞吐和实际费用。
