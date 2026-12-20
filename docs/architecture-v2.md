# v0.2 架构审计

基线为 14ee24e。逐文件核对 v0.1.0 源码包后，保留 core 的随机流、树、时间轮、六池 DRR、Controller、Bucket、预算检查，以及执行线程池、SQLite 单写者和 HTTP 网关。

旧调用链中 Service::advance 在随机回调与到期回调内调用 submit，promote 把排队记录转为上下文请求，adapters/io 强制 actions，complete 写 AwaitingCommit，ack 再次参与事件传播。ctx、summary 和 receipts.body 会复制载荷。旧路径继续由版本 1 配置与独立数据库提供，沿用原测试。v2 不接管未完成的 v1 业务回执。

```mermaid
flowchart TD
    SDK --> HTTP
    HTTP --> Registry
    HTTP --> Activation
    Activation --> Math
    HTTP --> Inference
    Inference --> Registry
    Inference --> Contracts
    Inference --> Tokenizer
    Inference --> Scheduler
    Scheduler --> DRR
    Scheduler --> Admission
    Admission --> Executor
    Executor --> Provider
    Provider --> Contracts
    Registry --> StorageBackend
    Activation --> StorageBackend
    Scheduler --> StorageBackend
```

v2 激发只写组时钟、采样状态和重放数据。推理显式接收完整输入，编译到独立请求快照。组、版本、绑定和计算回执各自拥有生命周期。Provider 只看编译后的通用契约。校验与令牌计数无需持有存储写事务。GPU 端负责实际合批和序列隔离。
