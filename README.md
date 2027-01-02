# log_system

[![CI](https://github.com/lczllx/ly_bifurc/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/lczllx/ly_bifurc/actions/workflows/ci.yml)

`log_system` 是一个轻量级、头文件形式的 C++20 日志库，提供同步与异步日志、类型化格式化、多种输出 Sink，以及可扩展的自定义 Sink 接口。

## 特性

- **同步与异步日志**：支持同步 Logger 和基于后台消费线程的异步 Logger。
- **类型安全格式化**：使用 `{fmt}` 提供编译期格式串检查；保留 `LCZ_*` 宏和旧式 printf 风格接口。
- **多种输出目标**：控制台、普通文件、按大小滚动文件、按时间滚动文件和 JSON Lines。
- **可扩展 Sink**：应用可以实现自己的 `LogSink`，无需依赖内部队列或缓冲区类型。
- **可配置背压**：异步队列支持阻塞等待和满载拒绝两种策略，并提供明确的 `PushResult`。
- **明确的刷新语义**：异步 `Logger::flush()` 先等待已接受的日志完成队列处理，再刷新 Sink。
- **错误可观察**：Sink 操作返回 `SinkResult`，Logger 支持自定义错误回调。
- **并发质量验证**：提供单元测试、有界并发压力测试、Sanitizer 配置和可选基准测试。

## 环境要求

- 支持 C++20 的编译器
- CMake 3.16 或更高版本
- Threads
- `{fmt}`：优先使用系统的 CMake package；未找到时通过 FetchContent 获取项目配置的版本 12.2.0
- JsonCpp：JSON Lines Sink 使用；优先使用系统的 CMake package，未找到时通过 FetchContent 获取项目配置的版本 1.9.6

> **依赖说明**：从源码构建时，CMake 可以通过 FetchContent 获取 `{fmt}` 和 JsonCpp。安装本库后，依赖本身不会随本库一起安装；下游项目需要能通过 `find_package()` 找到这两个依赖，必要时设置 `CMAKE_PREFIX_PATH`。
>
> 当前实现使用了 POSIX 头文件和系统接口，主要面向 Linux/POSIX 环境；其他平台的兼容性尚未声明。

## 安装与集成

### 作为子目录引入

```cmake
add_subdirectory(path/to/log_system)
target_link_libraries(your_target PRIVATE lcz::log_system)
```

### 安装后通过 CMake package 使用

先构建并安装：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
cmake --install build --prefix /path/to/install
```

在消费项目中：

```cmake
find_package(lcz_log_system 1.0 CONFIG REQUIRED)

target_link_libraries(your_target PRIVATE lcz::log_system)
```

确保安装前缀以及 `{fmt}`、JsonCpp 的 CMake package 所在前缀能够被 CMake 找到，例如通过 `CMAKE_PREFIX_PATH` 指定。

## 快速开始

```cpp
#include "log_system/lcz_log.h"

int main()
{
    auto logger = lcz::getrootLogger();
    logger->setLevel(lcz::LogLevel::value::DEBUG);

    // 兼容 printf 风格的日志宏
    LCZ_INFO("service started, port=%d", 8080);
    LCZ_DEBUG("debug detail: %.2f", 3.14);

    // 类型化 {fmt} 接口
    logger->log(lcz::LogLevel::value::INFO,
                "request={} cost_ms={}", 42, 12.5);

    // 等待异步队列中的已接受记录处理完成，并刷新 Sink
    logger->flush();
    return 0;
}
```

默认根日志器为异步模式、`INFO` 级别，并输出到标准输出。`LCZ_DEBUG`、`LCZ_INFO`、`LCZ_WARN`、`LCZ_ERROR` 和 `LCZ_FATAL` 宏会在调用点检查日志级别；被关闭的级别不会执行宏参数表达式。

旧接口 `logger->Debug/Info/Warn/Error/Fatal(file, line, fmt, ...)` 仍使用 printf 风格占位符（如 `%d`、`%s`）；类型化 `logger->log(level, "...", ...)` 使用 `{}` 占位符。两种格式化接口不要混用占位符语法。

## Logger 配置

可以通过 Builder 创建独立 Logger，并根据需要替换根日志器：

```cpp
#include "log_system/lcz_log.h"

#include <memory>

int main()
{
    auto builder = std::make_unique<lcz::LocalLoggerBuilder>();
    builder->buildloggername("app");
    builder->buildloggerlevel(lcz::LogLevel::value::INFO);
    builder->buildloggersink<lcz::RollfileSink>(
        "logs/app_", 10 * 1024 * 1024);

    auto logger = builder->build();
    lcz::LoggerManager::getInstance().initRootLogger(logger);

    LCZ_INFO("application logger is ready");
    logger->flush();
    return 0;
}
```

`LoggerBuilder` 默认创建异步、`ASYNC_SAFE`、`INFO` 级别的 Logger；未指定 Sink 时会添加 `StdoutSink`。常用配置接口包括：

- `buildloggertype(LoggerType::LOGGER_SYNC | LoggerType::LOGGER_ASYNC)`
- `buildunsafeASYNC()`
- `buildloggername(...)`
- `buildloggerlevel(...)`
- `buildloggerformatter(...)`
- `buildloggersink<SinkType>(...)`
- `buildloggererrorhandler(...)`

`LocalLoggerBuilder::build()` 创建但不自动注册 Logger；`GlobalLoggerBuilder::build()` 会按名称注册。根日志器可通过 `LoggerManager::initRootLogger()` 或 `replaceRootLogger()` 替换。

## 格式化

默认格式串：

```text
[%d{%H:%M:%S}][%t][%c][%f:%l][%p]%T%m%n
```

| 标记 | 含义 |
| --- | --- |
| `%d{...}` | 使用 `strftime` 格式的本地时间，例如 `%d{%Y-%m-%d %H:%M:%S}` |
| `%t` | 线程 ID |
| `%c` | Logger 名称 |
| `%f` | 源文件名 |
| `%l` | 源代码行号 |
| `%p` | 日志级别 |
| `%m` | 日志消息 |
| `%T` | 制表符 |
| `%n` | 换行 |
| `%%` | 字面量 `%` |

`Formatter::formatTo(out, msg)` 将结果追加到已有字符串；`Formatter::format(msg)` 返回新的字符串。

## 内置 Sink

| Sink | 用途 |
| --- | --- |
| `StdoutSink` | 输出到标准输出 |
| `FileSink` | 写入普通文件 |
| `RollfileSink` | 按文件大小滚动 |
| `RollbytimefileSink` | 按时间间隔滚动 |
| `JsonLinesSink` | 每条日志输出一个 JSON Lines 对象 |

多个 Sink 可以挂载到同一个 Logger。Sink 由 `shared_ptr` 持有；同一个 Logger 会串行调用其 Sink 的 `log()` 和 `flush()`。跨 Logger 共享自定义 Sink 时，Sink 实现需要自行保证线程安全。

自定义 Sink 只需实现 `lcz::LogSink` 的接口，不需要依赖 `AsyncLooper` 或 `Buffer`。`log(std::string_view data, size_t len)` 中有效数据范围为 `data[0..len)`；实现必须按 `len` 写入，不能使用 `strlen()`，以免截断包含内嵌 NUL 的负载。

## 异步日志行为

异步 Logger 使用生产者/消费者双缓冲和一个后台消费线程。当前生产实现保留双缓冲队列；SPSC 仅作为独立基准原型，不属于生产 API。

### 背压策略

- `ASYNC_SAFE`：缓冲区满时阻塞生产者，直到缓冲区可写或 Logger 停止。
- `ASYNC_UNSAFE`：不等待；缓冲区满时拒绝当前记录。
- 单个 Buffer 默认硬容量上限为 4 MiB。超过上限的单条消息会被拒绝，不会被截断或无限等待。

直接使用 `AsyncLooper::push()` 时，可以检查以下结果：`Accepted`、`Stopped`、`MessageTooLarge`、`BufferFull` 和 `InvalidArgument`。通过 `AsyncLogger::log()` 提交时，内部 Push 结果不会返回给调用方；在 `ASYNC_UNSAFE` 模式下，队列满或消息超限可能导致该条日志被丢弃。

### Drain、Stop 与 Flush

- `AsyncLooper::drain()`：等待调用边界之前已接受的记录完成回调处理，不执行 Sink Flush。
- `AsyncLooper::stop()`：停止接收新记录，排空已接受的记录并等待消费线程退出；重复调用是安全的。
- `Logger::flush()`：异步 Logger 先 Drain 队列，再 Flush 各 Sink；同步 Logger 直接 Flush Sink。

普通 `flush()` 不等于 `fsync`，不承诺崩溃后持久化或稳定存储保证。

## 错误处理

内置 Sink 的 `log()` 和 `flush()` 返回 `SinkResult`。Logger 在 Sink 操作失败时会调用配置的错误处理回调；未配置时默认写入标准错误输出。内置错误处理策略为上报后继续处理，不会自动重试或重放失败记录。

可以通过 `Logger::setErrorHandler()` 或 `LoggerBuilder::buildloggererrorhandler()` 配置错误回调。错误回调可能被并发调用；自定义回调应保证自身线程安全。

## 构建、测试与基准

### 构建并运行测试

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DLCZ_LOG_SYSTEM_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### Sanitizer

ASan + UBSan：

```bash
cmake -S . -B build-asan \
  -DCMAKE_BUILD_TYPE=Debug \
  -DLCZ_LOG_SYSTEM_BUILD_TESTS=ON \
  -DLCZ_LOG_SYSTEM_SANITIZER=address,undefined
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure
```

TSan：

```bash
cmake -S . -B build-tsan \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DLCZ_LOG_SYSTEM_BUILD_TESTS=ON \
  -DLCZ_LOG_SYSTEM_SANITIZER=thread
cmake --build build-tsan -j
ctest --test-dir build-tsan --output-on-failure \
  -R 'test_async_looper|test_logger_manager|concurrency_stress'
```

### CMake 选项

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `LCZ_LOG_SYSTEM_BUILD_TESTS` | `OFF` | 构建单元测试和并发压力测试 |
| `LCZ_LOG_SYSTEM_BUILD_BENCHMARKS` | `OFF` | 构建可选基准目标 |
| `LCZ_LOG_SYSTEM_SANITIZER` | 空 | `address`、`undefined`、`address,undefined` 或 `thread` |
| `LCZ_LOG_SYSTEM_STRESS_TIMEOUT` | `120` | CTest 并发压力测试的超时秒数 |

Sanitizer 选项只应用于本项目测试和基准目标，不会传递给安装后的库消费者。TSan 不与 ASan/UBSan 组合使用。

### 基准测试

启用基准目标：

```bash
cmake -S . -B build-bench \
  -DCMAKE_BUILD_TYPE=Release \
  -DLCZ_LOG_SYSTEM_BUILD_BENCHMARKS=ON
cmake --build build-bench --target lcz_bench_queue -j
./build-bench/bin/lcz_bench_queue --design baseline
```

队列对比基准说明、参数和指标见 [`benchmarks/README.md`](benchmarks/README.md)。如果系统中找到 Google Benchmark，还会创建可选的 `lcz_bench_stages` 阶段基准目标。

## 项目结构

```text
include/log_system/   公共头文件
 tests/                单元测试与并发压力测试
 benchmarks/           队列对比基准、阶段基准和 SPSC 实验原型
 cmake/                CMake package 配置
```
