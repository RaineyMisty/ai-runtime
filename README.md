# AI Runtime · 0.1.0

独立的 C++23 单实例调度服务。应用拥有主体身份、记忆、授权上下文、读集复核和最终写入。Runtime 负责唤醒、排队、计算准入、模型调用、结果投递和恢复。默认配置全程使用确定性 Mock，无需 GPU、模型权重或云账户。

当前交付适合在受控网络做集成验收。[验收记录](docs/acceptance.md) 逐项列出已测范围和未完成项。[性能报告](docs/performance.md) 分开列出模拟与运行进程的数据。

## 本地启动

源码构建需要 CMake 3.25+、Ninja、支持 C++23 和 std::expected 的工具链，Linux 另需 OpenSSL 开发库。开启测试需要 Python 3.10+，运行 TypeScript 示例需要 Node 24+。首次配置下载三个经 SHA-256 校验的依赖，可用预填充的 DEPS 目录离线构建。

```sh
cmake --preset release
cmake --build --preset release -j 4
ctest --preset release
cmake --install build/release --prefix dist
dist/bin/runtimectl validate configs/demo.json
dist/bin/runtimed configs/demo.json
```

Windows 便携包解压后，在包根目录使用两个 PowerShell 窗口。BIN 目录包含 LLVM 运行库，无需先安装编译器。

```powershell
Set-Location share/runtime
../../bin/runtimed.exe configs/demo.json
```

在第二个窗口也进入 share/runtime。使用源码构建时，直接在仓库根目录运行下一条命令。

```sh
node examples/demo.mjs
```

输出应包含 sensor 的 inspect 和 research 的 review，以及各自的任务号和 accepted。停止并用同一目录重启服务，再执行相同命令。两次输出的任务号应相同。示例使用两个主体、两个独立事件与不同的授权动作集，走正式的上下文、调度、发件箱与确认路径。示例没有外部业务副作用，只适用于专用的 demo 命名空间。

## Compose

```sh
docker compose up -d --build --wait runtime
docker compose run --rm example
docker compose restart runtime
docker compose up -d --wait runtime
docker compose run --rm example
docker compose down
```

Compose 构建本地镜像 ai-runtime:0.1.0，状态保存在命名卷，管理通道只在容器内部监听。构建和获取基础镜像需要联网。示例凭据是公开的开发数据。正式接入前必须替换凭据、配置自己的隔离网络和加密入口。没有发布远程镜像。

## 接入点

| 入口 | 位置与用途 |
| --- | --- |
| C++ 内核 | [公开头文件](include/runtime/core.hpp)，[独立消费者](examples/embed)，用 find_package(Runtime 0.1 CONFIG REQUIRED) 引入 Runtime::runtime_core。只构建内核可指定 -DRUNTIME_CORE_ONLY=ON |
| HTTP v1 | [OpenAPI](api/openapi.json)、[配置 Schema](api/config.schema.json)、[集成和恢复](docs/operations.md) |
| SDK | [TypeScript](sdk/typescript/index.ts) 与 [C++](sdk/cpp/runtime_agent.hpp)。安装包 share/runtime/sdk/cpp 附带 HTTP 和 JSON 头文件 |
| 服务 | runtimed CONFIG，runtimectl 的 validate、ready、diagnose、pause、resume、drain、reload、checkpoint 均以配置路径为最后一个参数 |
| 负载工具 | runtime-sim 复现随机到达和分池服务，runtime-bench 按绝对发送时刻向运行中的 HTTP 服务提交任务 |
| 自动验证 | [CTest 黑盒](tests/protocol.py)、[内核性质](tests/core.cpp)、[确定性重放](tests/replay.py)、[Linux CI](.github/workflows/ci.yml) |

单主、单本地卷是本版的部署边界。禁止多副本各自从旧快照接管同一命名空间。现阶段不会自动清理历史上下文、任务或幂等记录，部署前需制定存储、备份和数据保留策略。
