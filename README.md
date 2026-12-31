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
- 日志负载按 `std::string_view` 长度完整传递，包含内嵌 NUL 字节的二进制内容不会被截断
- 可选的 TSan / ASan+UBSan 构建配置、有界并发压力测试和 Google Benchmark 阶段基准（只作用于测试/基准目标）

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

注意：构建时通过 FetchContent 拉取的 fmt/jsoncpp 不会被本库安装；下游若使用
安装后的包，需要环境中已有可被 `find_package(fmt CONFIG)` 与
`find_package(jsoncpp CONFIG)` 发现的安装，或通过 `CMAKE_PREFIX_PATH` 提供它们的
前缀。`lcz_log_systemConfig.cmake` 会检查 `fmt::fmt-header-only` 与
`JsonCpp::JsonCpp` 目标并传递给 `lcz::log_system`。

## 使用

作为子目录引入：

```cmake
add_subdirectory(log_system)
target_link_libraries(your_target PRIVATE lcz_log_system)
```

或安装后使用：

```cmake
find_package(lcz_log_system 1.0 CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE lcz::log_system)
```

安装后使用时，将本库安装前缀以及 fmt/jsoncpp 的 CMake 包前缀加入
`CMAKE_PREFIX_PATH`（见“安装与下游 CMake 消费”）。

代码示例（可直接作为源文件编译，目标链接 `lcz::log_system` 并启用 C++20）：

```cpp
#include <string>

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

自定义 Sink 的 `log(std::string_view data, size_t len)` 中有效字节为
`data[0..len)`；`data.size()` 可能大于 `len`，必须按 `len` 写入且不能改用
`strlen`/C 字符串函数，否则包含内嵌 NUL 的二进制记录会被截断。内置 Sink 已按
该契约实现，并会拒绝 `len > data.size()`。

### Logger 与 Sink 配置

- `LoggerBuilder` 的默认配置为异步日志器、`ASYNC_SAFE`、`INFO` 级别、默认格式串；
  未添加任何 Sink 时 `build()` 自动添加 `StdoutSink`。可用方法：
  `buildloggertype(LoggerType::LOGGER_SYNC|LOGGER_ASYNC)`、
  `buildunsafeASYNC()`、`buildloggername(...)`、`buildloggerlevel(...)`、
  `buildloggerformatter(pattern)`、`buildloggersink<SinkType>(args...)`、
  `buildloggererrorhandler(handler)`。
- `LocalLoggerBuilder::build()` 返回新建的 `Logger::ptr`，不自动注册。
  `GlobalLoggerBuilder::build()` 还会把日志器按名称加入 `LoggerManager`；
  `LoggerManager::addLogger` 对同名日志器保留先到者。通过
  `LoggerManager::initRootLogger` / `replaceRootLogger` 可替换根日志器；
  `setLoggerLevel`、`renameLogger`、`getLogger`、`hasLogger` 可在运行期使用。
- 内置 Sink：`StdoutSink()`、`FileSink(path)`、`RollfileSink(basename, max_size,
  initial_pathname = {})`、`RollbytimefileSink(basename, roll_interval_seconds)`、
  `JsonLinesSink(path)`。Sink 以 `shared_ptr` 持有；单个日志器在内部互斥锁下
  串行调用同一 Sink 的 `log()`/`flush()`。
- `Logger::setLevel()` 与 `Logger::setErrorHandler()` 线程安全，可在运行时修改；
  `getLevel()` 查询当前级别，`Logger::flush()` 的边界语义见下文。

## 格式化 API

`lcz::Formatter` 由格式串构造，默认格式串为
`[%d{%H:%M:%S}][%t][%c][%f:%l][%p]%T%m%n`。支持的占位符：

| 占位符 | 含义 |
| --- | --- |
| `%d{strftime 格式}` | 本地时间，按 `strftime` 格式化；格式必须写在大括号内（如 `%d{%H:%M:%S}`、`%d{%Y-%m-%d %H:%M:%S}`）。未写大括号的裸 `%d` 按空格式处理，输出为空 |
| `%t` | 线程 id |
| `%c` | 日志器名称 |
| `%f` | 调用点文件名 |
| `%l` | 调用点行号 |
| `%p` | 日志级别名（`DEBUG`/`INFO`/`WARN`/`ERROR`/`FATAL`） |
| `%m` | 日志消息负载 |
| `%T` | 制表符 |
| `%n` | 换行 |
| `%%` | 字面 `%` |

`Formatter::formatTo(std::string &out, const Logmsg &msg) const` 将格式化内容
**追加**到 `out`（不清空调用方已有内容），适合复用缓冲区；
`Formatter::format(const Logmsg &msg)` 返回新字符串。`Logmsg` 包含时间、级别、
文件、行号、线程 id、日志器名与 `std::string _payload`。格式化与日志前端都按
字符串长度追加/传递内容，因此负载中的内嵌 NUL 会保留到 Sink；若需要直接格式化
自定义 `Logmsg`，可调用 `formatTo` 并自行写入 Sink。

类型化 `logger->log(level, "...", ...)` 的格式串在编译期校验；运行期不匹配
（如 `fmt::runtime(...)` 的非法格式）时输出格式错误到 stderr 并跳过该条记录，
不抛异常。`LCZ_*` 宏与 `Debug/Info/...` 方法保持 printf 风格兼容。

## 异步执行模型、顺序与背压

- `AsyncLogger` 由 `AsyncLooper` 驱动，后台一个 `std::jthread` 消费线程；使用
  生产者/消费者双缓冲（`Buffer`）。生产者 `push` 在互斥锁内校验并拷贝记录，
  消费者在锁内交换缓冲区，回调与 Sink I/O 在锁外执行。同一时刻只有一个回调在
  运行；一次回调拿到一个 `Buffer`，可用 `Buffer::for_each_record` 逐条访问记录
  边界。
- 顺序契约：记录按 `push` 在互斥锁下的接受线性化顺序交付回调；同一生产者线程
  连续 `push` 的记录保持调用顺序；不同生产者之间的交错顺序由锁竞争决定，不承诺
  额外公平性。`AsyncLogger` 在生产者线程完成格式化后提交完整记录，消费者按记录
  边界逐条调用 `Sink::log()`，因此滚动与 JSON Lines 的一条记录对应一次 Sink 调用。
- 背压：`AsyncLooper::push` 返回 `PushResult`：
  - `Accepted`：记录已被接受，之后一定会交给回调消费（`len == 0` 时返回
    `Accepted` 但作为空操作，不产生记录/回调）。
  - `Stopped`：`AsyncLooper` 已停止或正在停止（停止过程中的阻塞生产者也会被唤醒并返回此值）。
  - `MessageTooLarge`：记录长度超过 `Buffer` 硬上限（默认 `MAX_BUFFER_SIZE` =
    4 MiB），不截断、不部分写入。
  - `BufferFull`：仅 `ASYNC_UNSAFE` 在缓冲区满时返回，不阻塞。
  - `InvalidArgument`：`len > data.size()`。
  `ASYNC_SAFE` 在缓冲区满时阻塞生产者，直到缓冲区可写或进入停止状态。
- `AsyncLogger::log(...)` 内部调用 `push` 并忽略返回值：`ASYNC_SAFE` 下靠阻塞
  施加背压；`ASYNC_UNSAFE` 下队列满的记录会被丢弃，格式化结果超过单缓冲硬上限
  也会被丢弃而不抛异常。需要观察 `BufferFull`/`MessageTooLarge` 的调用方应直接
  使用 `AsyncLooper::push` 并检查返回值。
- 容量：单个 `Buffer` 硬上限为 `MAX_BUFFER_SIZE`（4 MiB），默认初始容量
  `DEFAULT_BUFFER_SIZE`（1 MiB），超过 3 MiB 后按 1 MiB 增长至硬上限；每个
  `AsyncLooper` 有生产/消费两个缓冲区，因此未完成回调的缓冲数据上界约为 8 MiB
  （不含格式化与 Sink 内部内存）；`AsyncLooper` 构造参数 `max_buffer_size` 可配置
  单缓冲硬上限（默认 `MAX_BUFFER_SIZE`）。`Buffer` 的容量计算与 `can_append`
  做溢出保护。
- 回调异常边界：`AsyncLooper` 不捕获自定义回调抛出的异常，回调必须自行保证不
  抛异常；`Logger` 会捕获 Sink 抛出的异常并按错误策略上报，不会终止消费线程。

## 生命周期、Shutdown Drain 与容量语义

- `AsyncLooper::stop()` 幂等且会等待：并发或重复调用共享同一次停止过程，返回时
  消费线程已退出，所有已接受记录都已交给回调处理。析构函数等价于调用 `stop()`。
  停止后或停止中再 `push` 返回 `Stopped`；被唤醒的阻塞生产者也不会在新记录上
  返回 `Accepted`。
- Shutdown Drain：`stop()` 排空的是调用前已 `Accepted` 的记录（包括正在执行的
  回调和已写入缓冲区的记录），返回前这些记录的回调都已完成；`stop()` 不调用
  Sink 的 `flush()`。`AsyncLooper::drain()` 只等待调用时刻边界之前已 `Accepted`
  的记录完成回调，不等待之后新接受的记录，也不执行 Sink Flush，可与
  `push()`/`stop()` 并发调用；`stop()` 会排空已接受消息并唤醒 drain 等待者。
- `LoggerManager::rootLogger()` 与 `getrootLogger()` 返回 `Logger::ptr` 快照；
  `LCZ_*` 宏每次调用只取一次根日志器快照，因此并发替换根日志器时不会出现
  `shouldLog` 与实际写入落到不同实例的情况。
- `Logger` 以 `shared_ptr` 持有 Sink，自定义 Sink 的寿命至少覆盖 Logger；
  `AsyncLogger` 析构时先 `stop()` 排空消费线程，再销毁 Sink；析构过程不额外调用
  Sink 的 `flush()`，需要刷新 Sink 时应在销毁前显式调用 `Logger::flush()`。调用
  `log()`/`flush()` 期间必须保持 Logger 存活。Sink 接口只暴露 `log()` 与 `flush()`，
  不暴露队列或缓冲区内部类型；单个 Logger 串行调用同一 Sink 上的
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

顶层 CMake 选项：

| 选项 | 默认 | 说明 |
| --- | --- | --- |
| `LCZ_LOG_SYSTEM_BUILD_TESTS` | `OFF` | 构建 GoogleTest 单元测试与并发压力测试 |
| `LCZ_LOG_SYSTEM_BUILD_BENCHMARKS` | `OFF` | 构建基准目标（`lcz_bench_queue`，以及找到 Google Benchmark 时的 `lcz_bench_stages`） |
| `LCZ_LOG_SYSTEM_SANITIZER` | 空 | 仅给测试/基准目标追加 sanitizer：`address`、`undefined`、`address,undefined` 或 `thread` |
| `LCZ_LOG_SYSTEM_STRESS_TIMEOUT` | `120` | CTest 中 `concurrency_stress` 的超时秒数 |

### Sanitizer 构建

Sanitizer 编译/链接选项通过 `lcz_apply_sanitizers(target)` 只以 `PRIVATE`
方式加到本项目的测试和基准可执行文件上，不会进入 `lcz_log_system` 的
`INTERFACE` 选项，也不会导出给下游消费者；普通 Release 构建不受影响。
`thread` 不能与 `address`/`undefined` 组合，且仅支持 GCC/Clang 系编译器。非法
组合或重复 token 会在 configure 阶段报错。

ASan + UBSan（内存与未定义行为，Debug，含泄漏检测）：

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DLCZ_LOG_SYSTEM_BUILD_TESTS=ON \
  -DLCZ_LOG_SYSTEM_SANITIZER=address,undefined
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ctest --test-dir build-asan --output-on-failure
```

TSan（数据竞争，RelWithDebInfo；只跑并发相关测试即可）：

```bash
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DLCZ_LOG_SYSTEM_BUILD_TESTS=ON \
  -DLCZ_LOG_SYSTEM_SANITIZER=thread
cmake --build build-tsan -j
TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" \
  ctest --test-dir build-tsan --output-on-failure \
  -R 'test_async_looper|test_logger_manager|concurrency_stress'
```

也可以只构建/运行单个测试目标；不需要在每个 sanitizer 配置下重复运行全部普通
单元测试。

### 有界并发压力测试

压力测试是独立可执行目标 `lcz_log_system_stress_tests`（CTest 名
`concurrency_stress`，标签 `stress`），不会混入普通短单元测试的运行时间。
覆盖：多生产者经 `AsyncLooper` 的无丢失/无重复/无损坏交付；`ASYNC_UNSAFE`
满缓冲拒绝与拒绝计数；并发 `stop()`/`push()` 的 Shutdown Drain 与 `Stopped`
会计；`AsyncLogger` 并发提交/刷新及 Sink 写/flush 失败注入；`LoggerManager`
并发根替换、宏日志、注册/重命名/查重。每条记录带唯一生产者编号、序号和校验和，
被拒绝的记录单独计数，顺序只在公共契约保证的范围内断言。

运行：

```bash
ctest --test-dir build -L stress --output-on-failure
# 或直接运行并放大规模（仍受环境变量上限约束）
LCZ_STRESS_PRODUCERS=8 LCZ_STRESS_RECORDS=10000 \
LCZ_STRESS_ITERATIONS=3000 LCZ_STRESS_DURATION_MS=2000 \
  ./build/bin/lcz_log_system_stress_tests
```

环境变量（非法或超界值会被回退/钳制到范围内，默认值适合短跑）：

| 环境变量 | 默认 | 范围 | 含义 |
| --- | --- | --- | --- |
| `LCZ_STRESS_PRODUCERS` | `4` | `[1, 16]` | 生产者线程数 |
| `LCZ_STRESS_RECORDS` | `2000` | `[100, 200000]` | 每个生产者的记录数 |
| `LCZ_STRESS_ITERATIONS` | `1000` | `[100, 200000]` | `LoggerManager` 并发访问迭代次数 |
| `LCZ_STRESS_DURATION_MS` | `1000` | `[100, 30000]` | 并发 stop/push 用例生产者侧定时上界（毫秒） |

单次默认运行有界；`LCZ_LOG_SYSTEM_STRESS_TIMEOUT` 是 CTest 超时保护，不是测试
目标时长本身。

### 基准构建与运行

M4 的队列对比基准 `lcz_bench_queue` 是自定义可执行目标，不依赖 Google
Benchmark，用于测量队列吞吐、producer 与端到端尾延迟、背压、容量/内存、
生命周期与 shutdown drain。详细参数与指标见 `benchmarks/README.md`：

```bash
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release \
  -DLCZ_LOG_SYSTEM_BUILD_TESTS=OFF \
  -DLCZ_LOG_SYSTEM_BUILD_BENCHMARKS=ON
cmake --build build-bench --target lcz_bench_queue -j
./build-bench/bin/lcz_bench_queue --design baseline
```

Google Benchmark 阶段基准 `lcz_bench_stages` 是可选目标：只有当
`find_package(benchmark CONFIG QUIET)` 找到 `benchmark::benchmark` 与
`benchmark::benchmark_main` 时才会被创建；找不到时配置会打印提示并跳过，
不影响 `lcz_bench_queue` 或普通库构建。安装 Google Benchmark 后可通过
`-DCMAKE_PREFIX_PATH=/path/to/benchmark/prefix`（或 `-Dbenchmark_DIR=...`）
指向它：

```bash
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release \
  -DLCZ_LOG_SYSTEM_BUILD_TESTS=OFF \
  -DLCZ_LOG_SYSTEM_BUILD_BENCHMARKS=ON \
  -DCMAKE_PREFIX_PATH="/path/to/fmt/prefix;/path/to/benchmark/prefix"
cmake --build build-bench --target lcz_bench_stages -j
./build-bench/bin/lcz_bench_stages \
  --benchmark_min_time=0.1s --benchmark_format=console
```

阶段覆盖：级别过滤（`LevelFiltering/*`）、消息格式化
（`MessageFormatting/*`，复用缓冲区与新建字符串）、`Logmsg` 构造、生产者侧队列
提交（`QueueSubmission/ProducerSide` 与 `AsyncLoggerProducer`）以及端到端日志
（`EndToEndLogging/SyncLogger` 与 `AsyncLoggerRoundTrip`，后者每提交一条即等待
Sink 计数确认往返完成）。输出包含吞吐/耗时和可选的 `alloc_calls_per_op` /
`alloc_bytes_per_op` 线程局部计数；计数只在被测操作的作用域内生效，不统计
setup/析构，也不是通用堆分析器。队列尾延迟、背压、容量/内存与 drain 用
`lcz_bench_queue` 测量。基准目标同样是可选的，不会在普通构建中启用。

### 性能回归策略

- 在共享、noisy 的 CI/runner 上不设置硬性能阈值或失败门禁；这些环境中的基准
  结果只作信息记录，用于发现明显趋势。
- 正确性/冒烟基准（例如参数校验必须通过、短时间基准可完成并输出指标）可以
  作为普通快速检查；失败返回码只用于基准自身的正确性校验。
- 硬阈值只在受控、可重复的 runner 上有基准稳定性证据后使用：固定硬件/编译
  器/构建类型/CPU 绑定/workload，记录可比较的基线并留出噪声容差（或使用同一次
  运行内的配对基线），阈值变更需与基线更新一起评审。
- 关注至少：吞吐、尾延迟（producer 与端到端 p99/p999）、分配次数/字节、
  背压/阻塞比例、容量与内存占用、shutdown drain 时间。策略保持小而可维护，
  不需要另建监控平台。

### CI 覆盖

`.github/workflows/ci.yml` 在 `ubuntu-22.04` 上执行四个独立 job：

- `build-and-test`：Release 构建并运行全部单元测试/默认压力测试，再运行一次
  放大的有界压力负载（`LCZ_STRESS_PRODUCERS=8`、`RECORDS=5000` 等）。
- `sanitizers`：`asan-ubsan` 配置运行全部测试；`tsan` 配置只运行
  `test_async_looper`、`test_logger_manager`、`concurrency_stress`。
- `benchmarks`：源码构建固定版本 Google Benchmark，确认 `lcz_bench_stages` 与
  `lcz_bench_queue` 均生成并执行短冒烟/`validation=PASS` 检查；不设性能阈值。
- `install-consumer`：安装到临时前缀，检查公开头文件与 CMake 包、无源码树路径
  与 sanitizer 标志泄漏，再构建并运行独立 `find_package` 消费方。

CI 构建统一从固定版本源码获取 fmt 12.2.0（ubuntu-22.04 的 fmt 8.1.1 缺少
`fmt/std.h`，fmt 9.x 也缺少所需接口），`install-consumer` 单独安装该版本 fmt
到临时前缀供下游 `find_package(fmt CONFIG)` 使用。

## 安装与下游 CMake 消费

```bash
cmake --install build --prefix /tmp/lcz_log_system_install
```

安装内容为公开头文件 `<prefix>/include/log_system/*.hpp`、`detail/*.hpp` 以及
`<prefix>/lib*/cmake/lcz_log_system/` 下的配置、版本和导出目标（无库二进制，
因为 `lcz::log_system` 是头文件 INTERFACE 目标）。

最小独立消费方 `CMakeLists.txt`：

```cmake
cmake_minimum_required(VERSION 3.16)
project(lcz_consumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(lcz_log_system 1.0 CONFIG REQUIRED)
add_executable(lcz_consumer main.cc)
target_link_libraries(lcz_consumer PRIVATE lcz::log_system)
```

`main.cc` 只包含公开头文件，例如：

```cpp
#include "log_system/lcz_log.h"

int main() {
    lcz::getrootLogger()->log(lcz::LogLevel::value::INFO, "hello {}", 42);
    lcz::getrootLogger()->flush();
    return 0;
}
```

配置和构建，确保 fmt 与 JsonCpp 的 CMake 包可被发现：

```bash
cmake -S /path/to/consumer -B /path/to/consumer/build \
  -DCMAKE_PREFIX_PATH="/tmp/lcz_log_system_install;/path/to/fmt/prefix;/path/to/jsoncpp/prefix"
cmake --build /path/to/consumer/build
```

`lcz_log_systemConfig.cmake` 会通过 `find_dependency` 查找 fmt/jsoncpp，并把
`fmt::fmt-header-only` 与 `JsonCpp::JsonCpp` 追加到 `lcz::log_system` 的接口
依赖；消费方不需要源码树路径，只需可发现的安装包。若环境已通过系统包提供
jsoncpp（例如 `/usr/lib/*/cmake/jsoncpp`），可省略对应前缀。

## 队列架构决策（M4 结论）

生产代码保留 `AsyncLooper` 双缓冲队列。M4 在隔离目录
`benchmarks/spsc_queue_prototype.hpp` 中评估了 per-thread SPSC 原型，但**未接入**
`AsyncLooper`、Logger 或公开 API：在本地测量中，SPSC 在 minimal/高竞争负载下
吞吐最高约快 7.8 倍，但 `FileSink` workload 吞吐大致持平，且 SPSC 的端到端/
producer p99、慢消费者 p99（轮询量子 32）、生命周期/内存开销与固定容量限制
更不利于当前使用方式；其轮询空闲策略还会让消费线程持续占用 CPU。该原型仅作为
`lcz_bench_queue --design spsc` 的对比基准保留。

## 目录结构

```
include/log_system/   # 公开头文件
tests/                # 单元测试与有界并发压力测试
benchmarks/           # 队列对比基准、Google Benchmark 阶段基准与隔离的 SPSC 原型
cmake/                # CMake 包配置模板
```
