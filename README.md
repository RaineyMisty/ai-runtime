# AI Runtime 0.2.0

面向通用计算主体的 C++23 单实例调度服务。应用可以单独推进激发组、直接提交推理，或把同一份声明式 Skill 绑定给大量主体。应用决定何时计算、如何授权以及如何处理返回值。默认配置只用本地 Mock，关闭云端和付费调用。

[验收记录](docs/acceptance.md) · [量化报告](docs/performance-v2.md) · [架构审计](docs/architecture-v2.md) · [迁移及运维](docs/migration-v2.md) · [HTTP API](api/openapi.json) · [配置 Schema](api/config.schema.json)

## 五分钟运行示例

Windows x64 便携包解压后，在包根目录打开 PowerShell。保持服务进程运行。

```powershell
Set-Location share/runtime
../../bin/runtimectl.exe validate configs/v2.json
../../bin/runtimed.exe configs/v2.json
```

另开一个窗口，从包根目录运行以下命令。示例使用 Node 24+ 直接加载 TypeScript SDK。

```powershell
Set-Location share/runtime
node examples/demo.mjs
```

客户端验证并发布两种 Skill，注册并绑定主体，分页获取激发结果，执行预检与独立推理，最后校验设备检查结果中的嵌套数组和文献评阅的自由文本。Mock 生成符合示例契约的数据，文本模式回显渲染后的输入。可在 300 秒输出缓存期内重启服务并再次运行，验证同一请求的回放。旧结果过期后请用新的示例请求 ID 或新的演示数据库。

## 源码和嵌入式构建

在仓库根目录使用 CMake 3.25+、Ninja、支持 C++23 和 `std::expected` 的工具链。Linux 需 OpenSSL 开发库。测试需要 Python 3.10+ 和 Node 24+。首次配置下载 SQLite、cpp-httplib 和 nlohmann/json 并核对 SHA-256。离线构建可指定已填充的 `-DDEPS=/path/to/cache`。

```sh
cmake --preset release
cmake --build --preset release -j 4
ctest --preset release
cmake --install build/release --prefix dist/local
dist/local/bin/runtimectl validate configs/v2.json
dist/local/bin/runtimed configs/v2.json
```

第二个终端在源码根目录执行 `node examples/demo.mjs`。配置中的相对路径以进程工作目录为准。安装包的示例、配置、API 和 SDK 位于 `share/runtime`。Windows 包随附 LLVM 运行库，HTTPS 模型端点请用启用 OpenSSL 的 Linux 构建。

只嵌入数学库和调度内核时，无需网络、SQLite 或模型依赖。下游可用 `find_package(Runtime 0.2 CONFIG REQUIRED)` 和 `Runtime::runtime_core`。

```sh
cmake -S . -B build/core -G Ninja -DRUNTIME_CORE_ONLY=ON
cmake --build build/core
ctest --test-dir build/core
cmake --install build/core --prefix dist/core
cmake -S examples/embed -B build/embed -G Ninja -DCMAKE_PREFIX_PATH="$PWD/dist/core"
cmake --build build/embed
build/embed/consumer
```

## 容器部署

在源码目录运行。Compose 构建 `ai-runtime:0.2.0` 并通过内部网络启动独立的 Node 客户端。服务使用非 root 用户、只读根文件系统和持久化卷。测试重启时保留原卷。

```sh
docker compose config --quiet
docker compose up -d --build --wait runtime
docker compose run --rm example
docker compose restart runtime
docker compose up -d --wait runtime
docker compose run --rm example
docker compose down
```

集成时把服务作为应用的 Compose 依赖，挂载配置、凭据和专用卷，客户端连接 `http://runtime:8080`。示例密钥是公开测试数据，部署前必须替换。管理口只监听实例回环地址。默认网络限制出站，外接模型需明确配置网络可达性和允许的主机。请在受控网络或有 TLS、鉴权与限流的网关后运行，限制健康检查和指标的访问范围。

## 调用入口

| 需求 | 接口或文件 |
| --- | --- |
| 直接推理，无需注册 | `POST /v2/infer` |
| 试算 Token 与路由 | `POST /v2/inference/estimate`、`GET /v2/models` |
| 激发与数值信号 | `/v2/activation/{groups,sample,advance,signals,drain}` |
| 注册及绑定 | `/v2/agents:batch`、`/v2/skills`、`/v2/agents/{id}/skills/{skill}` |
| 调用与查询 | `/v2/agents/{id}/invoke`、`/v2/infer:batch`、`/v2/requests/{id}` |
| 客户端 | [TypeScript](sdk/typescript/index.ts)、[C++](sdk/cpp/runtime_agent.hpp)、[完整示例](examples/demo.mjs) |
| 模拟与压测 | [仿真配置](configs/simulation.json)、[可复现脚本](benchmarks/v2_smoke.py) |

下例使用开发配置中的客户端令牌。调用方应在首次提交前生成并保存幂等键。网络中断后复用同一键和请求体，收到响应后检查 `state`。

```powershell
$token = (Get-Content examples/demo.secret.json -Raw | ConvertFrom-Json).clients.demo
$headers = @{ Authorization = "Bearer $token"; "Idempotency-Key" = [guid]::NewGuid().ToString() }
$body = @{ instruction = "Echo"; input = "hello"; output = @{ mode = "text" } } | ConvertTo-Json
Invoke-RestMethod -Method Post -Uri http://127.0.0.1:8080/v2/infer -Headers $headers -ContentType application/json -Body $body
```

## 兼容与版本

`schema_version: 1` 启用原有 /v1 和业务确认流程，`schema_version: 2` 启用 /v2。两套服务必须使用不同数据库。旧版入口见 [v1 API](api/v1.openapi.json)、[原验收记录](docs/acceptance-v1.md)、[原性能报告](docs/performance.md) 和 [原运维说明](docs/operations.md)。版本化 CI 生成 Linux 安装包，容器任务在版本标签上导出镜像归档和校验和。第三方依赖见 [THIRD_PARTY.md](THIRD_PARTY.md)。
