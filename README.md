# log_system

轻量级 C++20 头文件日志库，命名空间 `lcz`，提供同步/异步日志器、多种 sink 与格式化器，以及带调用点级别检查的 `LCZ_*` 宏。

## 特性

- 头文件库，无编译产物
- 同步/异步日志器（默认根日志器为异步、INFO 级别、输出到 stdout）
- 控制台、固定文件、按大小滚动、按时间滚动 sink
- 自定义格式串（`%d` `%T` `%t` `%p` `%c` `%f` `%l` `%m` `%n`）
- `LCZ_DEBUG/INFO/WARN/ERROR/FATAL` 在宏调用点判断级别，关闭级别不求值参数、不分配 `std::string`
- 线程安全，异步日志器使用 `std::jthread` 和双缓冲

## 依赖

- C++20 编译器
- Threads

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
    return 0;
}
```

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

## 构建与测试

默认只提供头文件库，开启测试：

```bash
cmake -S . -B build -DLCZ_LOG_SYSTEM_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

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
