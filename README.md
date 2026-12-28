# log_system

轻量级 C++20 头文件日志库，命名空间 `lcz`，提供同步/异步日志器、多种 sink 与格式化器，以及带调用点级别检查的 `LCZ_*` 宏。

## 特性

- 头文件库，无编译产物
- 同步/异步日志器（默认根日志器为异步、INFO 级别、输出到 stdout）
- 控制台、固定文件、按大小滚动、按时间滚动 sink
- 自定义格式串（`%d` `%T` `%t` `%p` `%c` `%f` `%l` `%m` `%n`）
- 类型化 `{fmt}` 日志接口（`logger->log(level, "user={} cost={}", user, cost)`），格式串编译期检查，级别过滤通过后才编码/格式化
- `LCZ_DEBUG/INFO/WARN/ERROR/FATAL` 在宏调用点判断级别，关闭级别不求值参数、不分配 `std::string`
- 线程安全，异步日志器使用 `std::jthread` 和双缓冲
- 回调与 sink I/O 在生产者互斥锁外执行；缓冲区有硬容量上限，`push` 返回明确状态

## 依赖

- C++20 编译器
- Threads
- {fmt}：优先 `find_package(fmt CONFIG QUIET)` 使用已有安装；未找到时通过
  FetchContent 拉取固定版本 12.2.0（带 SHA256 校验）并以
  `fmt::fmt-header-only` 参与构建。安装后的 `lcz_log_systemConfig.cmake` 会
  对消费方执行 `find_dependency(fmt CONFIG)`。

## 使用

作为子目录引入：

```cmake
add_subdirectory(log_system)
target_link_libraries(your_target PRIVATE lcz_log_system)
```

或安装后使用：

```cmake
find_package(lcz_log_system REQUIRED)
target_link_libraries(your_target PRIVATE lcz::log_system)
```

代码示例：

```cpp
#include "log_system/lcz_log.h"

int main() {
    lcz::getrootLogger()->setLevel(lcz::LogLevel::value::DEBUG);
    LCZ_INFO("service started, port=%d", 8080);
    LCZ_DEBUG("debug detail: %.2f", 3.14);

    // 类型化 fmt 接口：格式串编译期校验，输出格式与旧接口一致
    std::string user = "alice";
    double cost = 12.5;
    lcz::getrootLogger()->log(lcz::LogLevel::Info, "user={} cost={}", user, cost);
    return 0;
}
```

旧有的 `LCZ_*` 宏与 `logger->Debug/Info/Warn/Error/Fatal(file, line, fmt, ...)`
保持 printf 风格（`%d`/`%s` 等）兼容；类型化接口使用 `{}` 占位符，参数在
级别过滤通过后才拷贝/移动进内部拥有式编码边界并格式化。运行期格式串不匹配
（例如 `fmt::runtime(...)` 传入非法格式）不会抛异常，也不会提交该条日志。

自定义日志器示例：

```cpp
auto builder = std::make_unique<lcz::LocalLoggerBuilder>();
builder->buildloggername("app");
builder->buildloggerlevel(lcz::LogLevel::value::INFO);
builder->buildloggersink<lcz::RollfileSink>("logs/app_", 10 * 1024 * 1024);
auto logger = builder->build();

lcz::LoggerManager::getInstance().initRootLogger(logger);
LCZ_WARN("custom logger ready");
```

## 生命周期与容量语义

- `AsyncLooper::stop()` 幂等且会等待：并发或重复调用共享同一次停止过程，返回时
  工作线程已退出，所有 `push` 返回 `Accepted` 的消息都已交给回调处理；析构函数
  等价于调用 `stop()`。
- `AsyncLooper::push` 返回 `PushResult`：`Accepted`、`Stopped`（已停止或停止中）、
  `MessageTooLarge`（超过缓冲区硬上限，不截断、不部分写入）、`BufferFull`
  （仅 `ASYNC_UNSAFE` 满时返回，不阻塞）、`InvalidArgument`（`len > data.size()`）。
  `ASYNC_SAFE` 在缓冲区满时阻塞生产者，直到可写或进入停止状态（此时返回 `Stopped`）。
- 单个 `Buffer` 的硬容量上限为 `MAX_BUFFER_SIZE`（4 MiB）；每个 `AsyncLooper`
  有生产/消费两个缓冲区，默认最多等待处理 8 MiB 缓冲数据（不含格式化与 sink
  内部的内存分配）。`Buffer` 的容量计算与 `can_append` 均做溢出保护。
- `AsyncLooper` 的回调在锁外执行；`LoggerManager::rootLogger()` 与
  `getrootLogger()` 返回 `Logger::ptr` 快照，日志宏每次调用只取一次根日志器快照，
  因此并发替换根日志器时不会出现 `shouldLog` 与实际写入落到不同实例的情况。

## 构建与测试

默认只提供头文件库，开启测试：

```bash
cmake -S . -B build -DLCZ_LOG_SYSTEM_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

若本机已有 fmt 安装可显式指定：`-DCMAKE_PREFIX_PATH=/path/to/fmt/prefix`；
未找到时构建会尝试联网获取固定版本源码。离线环境也可通过
`-DFETCHCONTENT_SOURCE_DIR_FMT=/path/to/fmt-12.2.0` 指向本地源码目录。

安装：

```bash
cmake --install build --prefix /usr/local
```

## 目录结构

```
include/log_system/   # 公开头文件
tests/                # 单元测试
cmake/                # CMake 包配置模板
```
