# log_system

轻量级 C++20 头文件日志库，命名空间 `lcz`，提供同步/异步日志器、多种 sink 与格式化器，以及带调用点级别检查的 `LCZ_*` 宏。

## 特性

- 头文件库，无编译产物
- 同步/异步日志器（默认根日志器为异步、INFO 级别、输出到 stdout）
- 控制台、固定文件、按大小滚动、按时间滚动、JSON Lines sink
- 显式 `SinkResult` 错误返回与 Logger 级错误回调（默认输出到 stderr）；`Logger::flush()` 先 Drain 异步队列再 Flush Sink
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
- JsonCpp：JSON Lines Sink 使用，目标名统一为 `JsonCpp::JsonCpp`。优先
  `find_package(jsoncpp CONFIG QUIET)` 使用已有安装；未找到时通过 FetchContent
  拉取固定版本 1.9.6（带 SHA256 校验）。安装后的 `lcz_log_systemConfig.cmake`
  会对消费方执行 `find_dependency(jsoncpp CONFIG)`。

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

自定义 Sink 示例（只需实现 `LogSink`，不依赖 `AsyncLooper`/`Buffer` 等内部类型）：

```cpp
class MemorySink : public lcz::LogSink {
public:
    lcz::SinkResult log(std::string_view data, size_t len) override
    {
        // 一次调用对应一条已格式化记录；实现不应抛异常，失败返回 SinkResult::failure(...)
        (void)data;
        (void)len;
        return lcz::SinkResult::success();
    }

    lcz::SinkResult flush() override
    {
        // 将自身缓冲推进到输出目标；默认实现为无操作成功
        return lcz::SinkResult::success();
    }
};

auto builder = std::make_unique<lcz::LocalLoggerBuilder>();
builder->buildloggername("memory");
builder->buildloggersink<MemorySink>();
builder->buildloggererrorhandler(
    [](std::string_view operation, const lcz::SinkResult &result) {
        // operation 为 "log" 或 "flush"
    });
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
- `Logger` 以 `shared_ptr` 持有 Sink，自定义 Sink 的寿命至少覆盖 Logger；异步
  日志器析构时先停止并排空消费线程，再销毁 Sink。Sink 接口只暴露 `log()` 与
  `flush()`，不暴露队列或缓冲区内部类型；单个 Logger 串行调用同一 Sink 上的
  `log()`/`flush()`，跨 Logger 共享自定义 Sink 时由 Sink 自行同步。

## Flush 与 Sink 错误语义

### 队列 Drain 与 Sink Flush

- `LogSink::flush()`：将 Sink 自身已缓冲的数据推进到输出目标，返回 `SinkResult`；
  默认实现为无操作成功。普通 `flush()` 不承诺 `fsync`、崩溃持久性或稳定存储语义。
- `AsyncLooper::drain()`：只等待调用时刻之前已接受（`push` 返回 `Accepted`）的全部
  记录完成回调处理，不等待调用之后新接受的记录，也不执行 Sink Flush。可与
  `push()`/`stop()` 并发调用；`stop()` 会排空已接受消息并唤醒 drain 等待者。
- `Logger::flush()`：同步日志器直接 Flush 各 Sink；异步日志器先调用
  `AsyncLooper::drain()`，再 Flush 各 Sink，因此调用边界前已接受的记录会先完成
  Sink `log()`，之后才执行 Sink `flush()`。返回第一个 Flush 失败（`SinkResult`），
  但所有 Sink 的失败都会按错误策略上报。调用期间必须保持 Logger 存活；调用之后
  新产生的记录不属于本次刷新边界。
- 并发与锁：Sink I/O 与错误回调在生产者/队列锁外执行；单个 Logger 用内部锁串行
  化同一 Sink 实例上的 `log()`/`flush()`。内置 Sink 各自加锁，可被多个 Logger
  共享；自定义 Sink 若被多个 Logger 共享则需自行同步。错误回调在 Sink 锁释放后
  调用，可能被多个线程并发调用，回调需自行保证线程安全；默认直接写 stderr，
  不经过日志器/Sink，避免递归。

### 错误上报与恢复策略

- 所有内置 Sink 的 `log()`/`flush()` 返回 `SinkResult`（`SinkErrorCode` 包括
  `OpenFailed`、`WriteFailed`、`FlushFailed`、`RotationFailed`、`NotOpen`、
  `InvalidArgument`、`Exception`）。构造时打开失败不终止进程：
  `FileSink`/`RollfileSink`/`RollbytimefileSink`（及派生 `JsonLinesSink`）可通过
  `isOpen()`、`openError()` 查询，后续 `log()`/`flush()` 返回该错误。
- Logger 采用 **上报后继续（report-and-continue）**：某次 Sink `log()`/`flush()`
  失败时，通过 `Logger::setErrorHandler` 或
  `LoggerBuilder::buildloggererrorhandler` 设置的回调上报（未设置则默认写
  stderr），随后继续调用其余 Sink 并处理后续记录；失败记录不会自动重试/重放。
  自定义 Sink 抛出的异常会被 Logger 捕获并转为 `SinkErrorCode::Exception` 上报，
  不会终止异步后端线程。错误处理回调自身抛出的异常会被捕获并回退到 stderr；
  回调内再次触发 Sink 错误时走 stderr 保护，避免递归上报循环。
- 文件写入可能先进入流缓冲；`std::ofstream` 的错误可能在 `flush()`/关闭时显现，
  此时会以 `FlushFailed` 上报。需要确认错误策略或恢复行为的调用方应检查 Sink
  返回值与 Logger `flush()` 的返回值。

## 滚动文件与 JSON Lines

### 滚动文件

- `RollfileSink(basename, max_size, initial_pathname = {})`：以追加模式打开文件，
  文件名格式为 `<basename><YYYYMMDD_HHMMSS>_<seq>.log`（进程内原子递增序号）。
  `initial_pathname` 为空时生成新文件名，非空时打开指定现有文件续写；构造时通过
  `stat` 读取现有常规文件大小作为初始跟踪大小，不假设文件为空。`max_size` 必须
  大于 0，否则打开状态为 `InvalidArgument`。
- 大小规则：`当前大小 + 记录长度 == max_size` 仍写入当前文件；只有严格超过时才在
  写入前滚动。单条记录长度大于 `max_size` 时绝不拆分/截断：若当前文件非空先滚动
  到新文件，再把整条记录写入空文件（该文件允许超过上限），下一条记录会再次滚动；
  当前文件为空则直接写入。跟踪大小只在写入成功后更新。
- 滚动顺序：先 Flush 旧文件，再打开新文件；只有新文件成功打开后才提交新路径/新
  大小并关闭旧文件。滚动失败返回 `RotationFailed` 并保持旧文件流、路径和跟踪大小
  不变，后续写入可重试恢复。若生成的候选文件名已存在且无法容纳新记录，会尝试下
  一个序号（最多 1024 次），不覆盖已有文件。
- `RollbytimefileSink` 遵循同样的打开失败/滚动失败可观察语义（按时间间隔滚动）。

### JSON Lines

- `JsonLinesSink(path)` 继承 `FileSink` 的打开/Flush 语义；每条日志记录输出一个
  紧凑 JSON 对象并紧跟 `\n`，当前 schema 仅含一个字段：
  - `message`（字符串）：该条日志格式化后的完整记录字节（`%m` 等内容；不额外编造
    thread id、trace id 或结构化属性）。
- JSON 由 JsonCpp 序列化：引号、反斜杠、换行、回车、制表符和其他控制字符均按
  JSON 规则转义，UTF-8 保留；序列化异常返回 `WriteFailed`。异步日志器按记录边界
  逐条调用 Sink，保证一次 `log` 调用恰好产生一个 JSON 对象。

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
JsonCpp 同理，可用 `-DFETCHCONTENT_SOURCE_DIR_JSONCPP=/path/to/jsoncpp-1.9.6`
指向本地源码目录。

可选构建队列基准对比（不进入公开 API，说明见 `benchmarks/README.md`）：

```bash
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release \
  -DLCZ_LOG_SYSTEM_BUILD_TESTS=OFF \
  -DLCZ_LOG_SYSTEM_BUILD_BENCHMARKS=ON
cmake --build build-bench --target lcz_bench_queue -j
./build-bench/bin/lcz_bench_queue --design baseline
```

安装：

```bash
cmake --install build --prefix /usr/local
```

## 目录结构

```
include/log_system/   # 公开头文件
tests/                # 单元测试
benchmarks/           # 队列对比基准（含隔离的 SPSC 实验原型）
cmake/                # CMake 包配置模板
```
