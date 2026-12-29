// =============================================================================
// test_sink_layer.cc — Sink 输出层：Flush/错误/滚动/JSON Lines/自定义 Sink
// -----------------------------------------------------------------------------
// 总测什么：
//   §1 Logger::flush 先排空队列已接受记录，再执行 Sink::flush。
//   §2 Sink flush 失败与写失败可观察，错误策略为上报后继续处理后续记录。
//   §3 文件打开失败可观察；Sink 异常不会终止异步后端。
//   §4 滚动文件从现有文件初始化大小、精确边界/跨边界、超大记录策略、
//      滚动失败后状态保持一致并可恢复。
//   §5 JSON Lines 每条记录一个合法 JSON 对象，特殊字符/控制字符正确转义。
//   §6 自定义 Sink 生命周期与单 Logger 串行调用约定。
// =============================================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>
#include <json/json.h>

#include "log_system/Logger.hpp"
#include "log_system/buffer.hpp"

namespace {

using namespace std::chrono_literals;
using lcz::SinkErrorCode;
using lcz::SinkResult;

class TempDir {
public:
    TempDir()
    {
        std::string tmpl =
            (std::filesystem::temp_directory_path() / "lcz_log_sink_XXXXXX").string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char *made = ::mkdtemp(buf.data());
        if (made != nullptr)
        {
            _path = made;
        }
    }

    ~TempDir()
    {
        if (!_path.empty())
        {
            std::error_code ec;
            std::filesystem::remove_all(_path, ec);
        }
    }

    const std::string &path() const { return _path; }

    std::string file(const std::string &name) const
    {
        return (std::filesystem::path(_path) / name).string();
    }

private:
    std::string _path;
};

void write_file(const std::string &path, const std::string &content)
{
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    ASSERT_TRUE(out.good());
}

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

std::vector<std::string> split_lines(const std::string &text)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < text.size())
    {
        const size_t end = text.find('\n', start);
        if (end == std::string::npos)
        {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}

lcz::Logger::ptr make_sync_logger(std::string name,
                                  std::vector<lcz::LogSink::ptr> sinks,
                                  std::string pattern = "%m")
{
    return std::make_shared<lcz::SyncLogger>(
        name,
        std::make_shared<lcz::Formatter>(std::move(pattern)),
        lcz::LogLevel::value::DEBUG,
        sinks);
}

class Gate {
public:
    void arrive_and_wait()
    {
        std::unique_lock<std::mutex> lock(_mtx);
        _arrived = true;
        _cv.notify_all();
        _cv.wait(lock, [this]() { return _released; });
    }

    bool wait_arrived(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(_mtx);
        // TSan 下 steady_clock 条件变量等待会误报，测试统一使用 system_clock。
        return _cv.wait_until(lock, std::chrono::system_clock::now() + timeout,
                              [this]() { return _arrived; });
    }

    void release()
    {
        std::lock_guard<std::mutex> lock(_mtx);
        _released = true;
        _cv.notify_all();
    }

private:
    std::mutex _mtx;
    std::condition_variable _cv;
    bool _arrived = false;
    bool _released = false;
};

struct ErrorEvent {
    std::string operation;
    SinkResult result;
};

class ErrorCapture {
public:
    void attach(const lcz::Logger::ptr &logger)
    {
        logger->setErrorHandler([this](std::string_view operation, const SinkResult &result) {
            std::lock_guard<std::mutex> lock(_mtx);
            _events.push_back(ErrorEvent{std::string(operation), result});
        });
    }

    std::vector<ErrorEvent> events() const
    {
        std::lock_guard<std::mutex> lock(_mtx);
        return _events;
    }

private:
    mutable std::mutex _mtx;
    std::vector<ErrorEvent> _events;
};

class BlockingOrderSink : public lcz::LogSink {
public:
    explicit BlockingOrderSink(Gate &gate) : _gate(gate) {}

    SinkResult log(std::string_view data, size_t len) override
    {
        if (!_blocked_once.exchange(true))
        {
            _gate.arrive_and_wait();
        }
        std::lock_guard<std::mutex> lock(_mtx);
        if (len > 0)
        {
            _data.append(data.data(), len);
        }
        return {};
    }

    SinkResult flush() override
    {
        std::lock_guard<std::mutex> lock(_mtx);
        ++_flush_calls;
        _size_at_flush.push_back(_data.size());
        return {};
    }

    std::string output() const
    {
        std::lock_guard<std::mutex> lock(_mtx);
        return _data;
    }

    size_t flush_calls() const
    {
        std::lock_guard<std::mutex> lock(_mtx);
        return _flush_calls;
    }

    std::vector<size_t> size_at_flush() const
    {
        std::lock_guard<std::mutex> lock(_mtx);
        return _size_at_flush;
    }

private:
    Gate &_gate;
    std::atomic<bool> _blocked_once{false};
    mutable std::mutex _mtx;
    std::string _data;
    size_t _flush_calls{0};
    std::vector<size_t> _size_at_flush;
};

class FlushFailSink : public lcz::LogSink {
public:
    explicit FlushFailSink(std::string message = "forced flush failure")
        : _message(std::move(message))
    {
    }

    SinkResult log(std::string_view, size_t) override { return {}; }
    SinkResult flush() override
    {
        return SinkResult::failure(SinkErrorCode::FlushFailed, _message);
    }

private:
    std::string _message;
};

class FlakyWriteSink : public lcz::LogSink {
public:
    SinkResult log(std::string_view data, size_t len) override
    {
        const size_t call = _calls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (call == 1)
        {
            return SinkResult::failure(SinkErrorCode::WriteFailed, "first write failed");
        }
        std::lock_guard<std::mutex> lock(_mtx);
        if (len > 0)
        {
            _data.append(data.data(), len);
        }
        return {};
    }

    std::string output() const
    {
        std::lock_guard<std::mutex> lock(_mtx);
        return _data;
    }

private:
    std::atomic<size_t> _calls{0};
    mutable std::mutex _mtx;
    std::string _data;
};

class ThrowingSink : public lcz::LogSink {
public:
    SinkResult log(std::string_view, size_t) override
    {
        throw std::runtime_error("sink log bomb");
    }
};

class RecordingSink : public lcz::LogSink {
public:
    SinkResult log(std::string_view data, size_t len) override
    {
        std::lock_guard<std::mutex> lock(_mtx);
        if (len > 0)
        {
            _data.append(data.data(), len);
        }
        return {};
    }

    std::string output() const
    {
        std::lock_guard<std::mutex> lock(_mtx);
        return _data;
    }

private:
    mutable std::mutex _mtx;
    std::string _data;
};

struct CustomSinkState {
    std::atomic<bool> destroyed{false};
    std::atomic<int> active{0};
    std::atomic<int> max_active{0};
    std::atomic<int> log_calls{0};
    std::atomic<int> flush_calls{0};
};

class CustomSink : public lcz::LogSink {
public:
    explicit CustomSink(std::shared_ptr<CustomSinkState> state)
        : _state(std::move(state))
    {
    }

    ~CustomSink() override { _state->destroyed.store(true, std::memory_order_relaxed); }

    SinkResult log(std::string_view, size_t) override
    {
        enter();
        _state->log_calls.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::sleep_for(300us);
        leave();
        return {};
    }

    SinkResult flush() override
    {
        enter();
        _state->flush_calls.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::sleep_for(300us);
        leave();
        return {};
    }

private:
    void enter()
    {
        const int now = _state->active.fetch_add(1, std::memory_order_acq_rel) + 1;
        int previous = _state->max_active.load(std::memory_order_relaxed);
        while (now > previous &&
               !_state->max_active.compare_exchange_weak(
                   previous, now, std::memory_order_relaxed))
        {
        }
    }

    void leave() { _state->active.fetch_sub(1, std::memory_order_acq_rel); }

    std::shared_ptr<CustomSinkState> _state;
};

}  // namespace

// -----------------------------------------------------------------------------
// §1 Logger flush 先 Drain 队列再 Flush Sink
// -----------------------------------------------------------------------------

TEST(SinkLayerTest, LoggerFlushDrainsAcceptedRecordsBeforeSinkFlush)
{
    Gate gate;
    auto sink = std::make_shared<BlockingOrderSink>(gate);
    auto logger = std::make_shared<lcz::AsyncLogger>(
        "flush_drain",
        std::make_shared<lcz::Formatter>("%m"),
        lcz::LogLevel::value::DEBUG,
        std::vector<lcz::LogSink::ptr>{sink},
        lcz::AsyncType::ASYNC_SAFE);

    logger->Info("test_sink_layer.cc", 1, "one");
    ASSERT_TRUE(gate.wait_arrived(5000ms));
    logger->Info("test_sink_layer.cc", 2, "two");

    std::atomic<bool> flush_done{false};
    SinkResult flush_result;
    std::thread flusher([&]() {
        flush_result = logger->flush();
        flush_done.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(100ms);
    EXPECT_FALSE(flush_done.load(std::memory_order_acquire));
    EXPECT_EQ(0u, sink->flush_calls());

    gate.release();
    flusher.join();

    EXPECT_TRUE(flush_done.load(std::memory_order_acquire));
    EXPECT_TRUE(flush_result.ok()) << flush_result.message;
    EXPECT_EQ(1u, sink->flush_calls());
    EXPECT_EQ("onetwo", sink->output());
    const auto sizes = sink->size_at_flush();
    ASSERT_EQ(1u, sizes.size());
    EXPECT_EQ(6u, sizes[0]);

    // Flush 后队列继续接受并处理后续记录
    logger->Info("test_sink_layer.cc", 3, "three");
    EXPECT_TRUE(logger->flush().ok());
    EXPECT_EQ("onetwothree", sink->output());
}

TEST(SinkLayerTest, BufferTracksRecordBoundariesAcrossSwapAndPartialRead)
{
    lcz::Buffer buffer;
    ASSERT_EQ(lcz::BufferPushResult::Accepted, buffer.push("abc"));
    ASSERT_EQ(lcz::BufferPushResult::Accepted, buffer.push("defg"));
    ASSERT_EQ(2u, buffer.record_count());

    std::vector<std::string> records;
    buffer.for_each_record([&](std::string_view record) {
        records.emplace_back(record);
    });
    EXPECT_EQ((std::vector<std::string>{"abc", "defg"}), records);

    buffer.movereader(4);  // 消费 "abc" + 'd'，留下 "efg"
    ASSERT_EQ(1u, buffer.record_count());
    records.clear();
    buffer.for_each_record([&](std::string_view record) {
        records.emplace_back(record);
    });
    EXPECT_EQ((std::vector<std::string>{"efg"}), records);

    lcz::Buffer other;
    buffer.swap(other);
    EXPECT_EQ(0u, buffer.record_count());
    ASSERT_EQ(1u, other.record_count());
    records.clear();
    other.for_each_record([&](std::string_view record) {
        records.emplace_back(record);
    });
    EXPECT_EQ((std::vector<std::string>{"efg"}), records);
    other.reset();
    EXPECT_EQ(0u, other.record_count());
}

// -----------------------------------------------------------------------------
// §2 Flush/写失败可观察与错误策略
// -----------------------------------------------------------------------------

TEST(SinkLayerTest, SinkFlushFailuresAreObservable)
{
    auto sink = std::make_shared<FlushFailSink>();
    auto logger = make_sync_logger("flush_fail", {sink});
    ErrorCapture capture;
    capture.attach(logger);

    logger->Info("test_sink_layer.cc", 1, "x");
    const SinkResult result = logger->flush();

    EXPECT_FALSE(result.ok());
    EXPECT_EQ(SinkErrorCode::FlushFailed, result.code);
    EXPECT_EQ("forced flush failure", result.message);

    const auto events = capture.events();
    ASSERT_EQ(1u, events.size());
    EXPECT_EQ("flush", events[0].operation);
    EXPECT_EQ(SinkErrorCode::FlushFailed, events[0].result.code);
}

TEST(SinkLayerTest, LoggerFlushReportsAllFailuresAndReturnsFirst)
{
    auto first = std::make_shared<FlushFailSink>("first failure");
    auto second = std::make_shared<FlushFailSink>("second failure");
    auto logger = make_sync_logger("flush_fail_all", {first, second});
    ErrorCapture capture;
    capture.attach(logger);

    const SinkResult result = logger->flush();

    EXPECT_FALSE(result.ok());
    EXPECT_EQ(SinkErrorCode::FlushFailed, result.code);
    EXPECT_EQ("first failure", result.message);
    const auto events = capture.events();
    ASSERT_EQ(2u, events.size());
    EXPECT_EQ("first failure", events[0].result.message);
    EXPECT_EQ("second failure", events[1].result.message);
}

TEST(SinkLayerTest, BuilderInstallsErrorHandler)
{
    std::mutex mtx;
    std::vector<std::string> operations;
    std::vector<SinkErrorCode> codes;

    auto builder = std::make_unique<lcz::LocalLoggerBuilder>();
    builder->buildloggername("builder_error_handler");
    builder->buildloggertype(lcz::LoggerType::LOGGER_SYNC);
    builder->buildloggerformatter("%m");
    builder->buildloggersink<FlushFailSink>();
    builder->buildloggererrorhandler([&](std::string_view operation, const SinkResult &result) {
        std::lock_guard<std::mutex> lock(mtx);
        operations.emplace_back(operation);
        codes.push_back(result.code);
    });
    auto logger = builder->build();
    builder.reset();

    logger->Info("test_sink_layer.cc", 1, "x");
    const SinkResult result = logger->flush();

    EXPECT_FALSE(result.ok());
    EXPECT_EQ(SinkErrorCode::FlushFailed, result.code);
    std::lock_guard<std::mutex> lock(mtx);
    ASSERT_EQ(1u, operations.size());
    EXPECT_EQ("flush", operations[0]);
    EXPECT_EQ(SinkErrorCode::FlushFailed, codes[0]);
}

TEST(SinkLayerTest, BuiltInFileSinkReportsFlushAndWriteFailures)
{
    if (!std::filesystem::exists("/dev/full"))
    {
        GTEST_SKIP() << "/dev/full unavailable";
    }

    {
        lcz::FileSink sink("/dev/full");
        ASSERT_TRUE(sink.isOpen());
        EXPECT_TRUE(sink.log("small", 5).ok());
        const SinkResult result = sink.flush();
        EXPECT_FALSE(result.ok());
        EXPECT_EQ(SinkErrorCode::FlushFailed, result.code);
    }

    {
        lcz::FileSink sink("/dev/full");
        ASSERT_TRUE(sink.isOpen());
        std::string large(200000, 'x');
        const SinkResult result = sink.log(large, large.size());
        EXPECT_FALSE(result.ok());
        EXPECT_EQ(SinkErrorCode::WriteFailed, result.code);
    }
}

TEST(SinkLayerTest, WriteFailuresReportedAndBackendContinues)
{
    auto sink = std::make_shared<FlakyWriteSink>();
    auto logger = std::make_shared<lcz::AsyncLogger>(
        "write_policy",
        std::make_shared<lcz::Formatter>("%m"),
        lcz::LogLevel::value::DEBUG,
        std::vector<lcz::LogSink::ptr>{sink},
        lcz::AsyncType::ASYNC_SAFE);
    ErrorCapture capture;
    capture.attach(logger);

    logger->Info("test_sink_layer.cc", 1, "first");
    logger->Info("test_sink_layer.cc", 2, "second");
    EXPECT_TRUE(logger->flush().ok());

    auto events = capture.events();
    ASSERT_EQ(1u, events.size());
    EXPECT_EQ("log", events[0].operation);
    EXPECT_EQ(SinkErrorCode::WriteFailed, events[0].result.code);
    EXPECT_EQ("second", sink->output());

    // 后续记录继续交给同一个 Sink，允许其恢复
    logger->Info("test_sink_layer.cc", 3, "third");
    EXPECT_TRUE(logger->flush().ok());
    EXPECT_EQ("secondthird", sink->output());
    EXPECT_EQ(1u, capture.events().size());
}

TEST(SinkLayerTest, SinkExceptionDoesNotTerminateAsyncBackend)
{
    auto throwing = std::make_shared<ThrowingSink>();
    auto recording = std::make_shared<RecordingSink>();
    auto logger = std::make_shared<lcz::AsyncLogger>(
        "throwing_sink",
        std::make_shared<lcz::Formatter>("%m"),
        lcz::LogLevel::value::DEBUG,
        std::vector<lcz::LogSink::ptr>{throwing, recording},
        lcz::AsyncType::ASYNC_SAFE);
    ErrorCapture capture;
    capture.attach(logger);

    logger->Info("test_sink_layer.cc", 1, "still-alive");
    const SinkResult result = logger->flush();

    EXPECT_TRUE(result.ok());
    EXPECT_EQ("still-alive", recording->output());
    const auto events = capture.events();
    ASSERT_EQ(1u, events.size());
    EXPECT_EQ("log", events[0].operation);
    EXPECT_EQ(SinkErrorCode::Exception, events[0].result.code);
}

// -----------------------------------------------------------------------------
// §3 文件打开失败可观察
// -----------------------------------------------------------------------------

TEST(SinkLayerTest, FileOpenFailureIsObservableWithoutTerminating)
{
    TempDir dir;
    const std::string blocker = dir.file("blocker");
    write_file(blocker, "regular file, not a directory");
    const std::string path = (std::filesystem::path(blocker) / "app.log").string();

    auto sink = std::make_shared<lcz::FileSink>(path);
    EXPECT_FALSE(sink->isOpen());
    EXPECT_EQ(SinkErrorCode::OpenFailed, sink->openError().code);

    const SinkResult write_result = sink->log("abc", 3);
    EXPECT_FALSE(write_result.ok());
    EXPECT_EQ(SinkErrorCode::OpenFailed, write_result.code);

    const SinkResult flush_result = sink->flush();
    EXPECT_FALSE(flush_result.ok());
    EXPECT_EQ(SinkErrorCode::OpenFailed, flush_result.code);

    auto logger = make_sync_logger("open_failure", {sink});
    ErrorCapture capture;
    capture.attach(logger);
    logger->Info("test_sink_layer.cc", 1, "x");
    const auto events = capture.events();
    ASSERT_EQ(1u, events.size());
    EXPECT_EQ("log", events[0].operation);
    EXPECT_EQ(SinkErrorCode::OpenFailed, events[0].result.code);
}

// -----------------------------------------------------------------------------
// §4 滚动文件：现有文件初始化、边界、超大记录、失败恢复
// -----------------------------------------------------------------------------

TEST(SinkLayerTest, RollingFileInitializesSizeFromExistingFile)
{
    TempDir dir;
    const std::string existing = dir.file("existing.log");
    write_file(existing, "12345678");

    const std::string basename = dir.file("roll_");
    lcz::RollfileSink sink(basename, 10, existing);
    ASSERT_TRUE(sink.isOpen());
    EXPECT_EQ(existing, sink.path());
    EXPECT_EQ(8u, sink.currentSize());

    EXPECT_TRUE(sink.log("ab", 2).ok());
    EXPECT_EQ(existing, sink.path());
    EXPECT_EQ(10u, sink.currentSize());
    ASSERT_TRUE(sink.flush().ok());
    EXPECT_EQ("12345678ab", read_file(existing));

    EXPECT_TRUE(sink.log("c", 1).ok());
    const std::string rotated = sink.path();
    EXPECT_NE(existing, rotated);
    EXPECT_EQ(0u, rotated.find(basename));
    EXPECT_EQ(1u, sink.currentSize());
    ASSERT_TRUE(sink.flush().ok());
    EXPECT_EQ("12345678ab", read_file(existing));
    EXPECT_EQ("c", read_file(rotated));
}

TEST(SinkLayerTest, RollingFileRotatesOnlyWhenCrossingSizeLimit)
{
    TempDir dir;
    const std::string basename = dir.file("boundary_");
    lcz::RollfileSink sink(basename, 12);
    ASSERT_TRUE(sink.isOpen());

    const std::string first = sink.path();
    EXPECT_TRUE(sink.log("12345", 5).ok());
    EXPECT_EQ(first, sink.path());
    EXPECT_EQ(5u, sink.currentSize());

    // 恰好达到上限仍写入当前文件
    EXPECT_TRUE(sink.log("6789012", 7).ok());
    EXPECT_EQ(first, sink.path());
    EXPECT_EQ(12u, sink.currentSize());
    ASSERT_TRUE(sink.flush().ok());
    EXPECT_EQ("123456789012", read_file(first));

    // 超过上限前先滚动
    EXPECT_TRUE(sink.log("x", 1).ok());
    const std::string second = sink.path();
    EXPECT_NE(first, second);
    EXPECT_EQ(1u, sink.currentSize());
    ASSERT_TRUE(sink.flush().ok());
    EXPECT_EQ("123456789012", read_file(first));
    EXPECT_EQ("x", read_file(second));
}

TEST(SinkLayerTest, RollingFileOversizedRecordPolicy)
{
    TempDir dir;
    const std::string basename = dir.file("oversize_");
    lcz::RollfileSink sink(basename, 10);
    ASSERT_TRUE(sink.isOpen());

    const std::string first = sink.path();
    EXPECT_TRUE(sink.log("123", 3).ok());
    EXPECT_EQ(first, sink.path());

    std::string oversized(25, 'B');
    EXPECT_TRUE(sink.log(oversized, oversized.size()).ok());
    const std::string second = sink.path();
    EXPECT_NE(first, second);
    EXPECT_EQ(oversized.size(), sink.currentSize());
    ASSERT_TRUE(sink.flush().ok());
    EXPECT_EQ("123", read_file(first));
    EXPECT_EQ(oversized, read_file(second));

    // 超大文件写入后，下一条记录触发滚动
    EXPECT_TRUE(sink.log("z", 1).ok());
    EXPECT_NE(second, sink.path());
    EXPECT_EQ(1u, sink.currentSize());
    ASSERT_TRUE(sink.flush().ok());
    EXPECT_EQ(oversized, read_file(second));
    EXPECT_EQ("z", read_file(sink.path()));

    // 当前文件为空时，超大记录直接整体写入新文件
    lcz::RollfileSink empty_sink(dir.file("empty_oversize_"), 10);
    ASSERT_TRUE(empty_sink.isOpen());
    const std::string empty_first = empty_sink.path();
    EXPECT_TRUE(empty_sink.log(oversized, oversized.size()).ok());
    EXPECT_EQ(empty_first, empty_sink.path());
    EXPECT_EQ(oversized.size(), empty_sink.currentSize());
    ASSERT_TRUE(empty_sink.flush().ok());
    EXPECT_EQ(oversized, read_file(empty_first));
}

TEST(SinkLayerTest, RollingFileUpdatesSizeOnlyAfterSuccessfulWrite)
{
    if (!std::filesystem::exists("/dev/full"))
    {
        GTEST_SKIP() << "/dev/full unavailable";
    }

    TempDir dir;
    lcz::RollfileSink sink(dir.file("full_"), 100000, "/dev/full");
    ASSERT_TRUE(sink.isOpen());
    EXPECT_EQ(0u, sink.currentSize());

    std::string large(200000, 'x');
    const SinkResult result = sink.log(large, large.size());
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(SinkErrorCode::WriteFailed, result.code);
    EXPECT_EQ(0u, sink.currentSize());
}

TEST(SinkLayerTest, RollingFileRejectsZeroLimitAndReportsOpenFailure)
{
    TempDir dir;
    lcz::RollfileSink zero_limit(dir.file("zero_"), 0);
    EXPECT_FALSE(zero_limit.isOpen());
    EXPECT_EQ(SinkErrorCode::InvalidArgument, zero_limit.openError().code);
    const SinkResult log_result = zero_limit.log("x", 1);
    EXPECT_FALSE(log_result.ok());
    EXPECT_EQ(SinkErrorCode::InvalidArgument, log_result.code);

    const std::string blocker = dir.file("blocker");
    write_file(blocker, "regular file, not a directory");
    lcz::RollfileSink blocked((std::filesystem::path(blocker) / "roll_").string(), 10);
    EXPECT_FALSE(blocked.isOpen());
    EXPECT_EQ(SinkErrorCode::OpenFailed, blocked.openError().code);
}

TEST(SinkLayerTest, RollingFileRotationFailureKeepsStateConsistent)
{
    TempDir dir;
    const std::string existing = dir.file("existing.log");
    write_file(existing, "1234");

    const std::string blocker = dir.file("blocker");
    write_file(blocker, "regular file, not a directory");
    const std::string basename = (std::filesystem::path(blocker) / "app_").string();

    lcz::RollfileSink sink(basename, 6, existing);
    ASSERT_TRUE(sink.isOpen());
    EXPECT_EQ(existing, sink.path());
    EXPECT_EQ(4u, sink.currentSize());

    EXPECT_TRUE(sink.log("ab", 2).ok());
    ASSERT_EQ(6u, sink.currentSize());

    const SinkResult failed = sink.log("cd", 2);
    EXPECT_FALSE(failed.ok());
    EXPECT_EQ(SinkErrorCode::RotationFailed, failed.code);
    EXPECT_TRUE(sink.isOpen());
    EXPECT_EQ(existing, sink.path());
    EXPECT_EQ(6u, sink.currentSize());
    EXPECT_EQ("1234ab", read_file(existing));

    // 修复滚动目录后，同一 Sink 可继续完成滚动与写入
    ASSERT_TRUE(std::filesystem::remove(blocker));
    ASSERT_TRUE(std::filesystem::create_directory(blocker));
    EXPECT_TRUE(sink.log("cd", 2).ok());
    EXPECT_NE(existing, sink.path());
    EXPECT_EQ(2u, sink.currentSize());
    ASSERT_TRUE(sink.flush().ok());
    EXPECT_EQ("1234ab", read_file(existing));
    EXPECT_EQ("cd", read_file(sink.path()));
}

// -----------------------------------------------------------------------------
// §5 JSON Lines 输出与转义
// -----------------------------------------------------------------------------

TEST(SinkLayerTest, JsonLinesOutputsValidJsonAndEscapesSpecialCharacters)
{
    TempDir dir;
    const std::string path = dir.file("events.jsonl");
    auto sink = std::make_shared<lcz::JsonLinesSink>(path);
    ASSERT_TRUE(sink->isOpen());

    auto logger = make_sync_logger("json_lines", {sink}, "%m");
    const std::string special =
        "quote=\" backslash=\\ tab=\t newline=\n carriage=\r ctrl=\x01";
    logger->Info("test_sink_layer.cc", 1, "plain");
    logger->Info("test_sink_layer.cc", 2, "%s", special.c_str());
    ASSERT_TRUE(logger->flush().ok());

    const std::string content = read_file(path);
    ASSERT_FALSE(content.empty());
    EXPECT_EQ('\n', content.back());
    const auto lines = split_lines(content);
    ASSERT_EQ(2u, lines.size());

    const std::vector<std::string> expected = {"plain", special};
    for (size_t i = 0; i < lines.size(); ++i)
    {
        EXPECT_EQ(std::string::npos, lines[i].find('\n'));
        EXPECT_EQ(std::string::npos, lines[i].find('\r'));
        EXPECT_EQ(std::string::npos, lines[i].find('\x01'));

        Json::CharReaderBuilder builder;
        std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
        Json::Value root;
        std::string errors;
        ASSERT_TRUE(reader->parse(lines[i].data(), lines[i].data() + lines[i].size(),
                                  &root, &errors))
            << errors;
        ASSERT_TRUE(root.isObject());
        EXPECT_EQ(1u, root.size());
        ASSERT_TRUE(root.isMember("message"));
        EXPECT_EQ(expected[i], root["message"].asString());
    }
}

TEST(SinkLayerTest, JsonLinesAsyncWritesOneObjectPerRecord)
{
    TempDir dir;
    const std::string path = dir.file("async.jsonl");
    auto sink = std::make_shared<lcz::JsonLinesSink>(path);
    auto logger = std::make_shared<lcz::AsyncLogger>(
        "json_lines_async",
        std::make_shared<lcz::Formatter>("%m"),
        lcz::LogLevel::value::DEBUG,
        std::vector<lcz::LogSink::ptr>{sink},
        lcz::AsyncType::ASYNC_SAFE);

    constexpr int kThreads = 2;
    constexpr int kPerThread = 15;
    std::vector<std::string> expected;
    std::vector<std::thread> producers;
    for (int tid = 0; tid < kThreads; ++tid)
    {
        for (int seq = 0; seq < kPerThread; ++seq)
        {
            expected.push_back("t" + std::to_string(tid) + "-m" + std::to_string(seq));
        }
        producers.emplace_back([&, tid]() {
            for (int seq = 0; seq < kPerThread; ++seq)
            {
                logger->log(lcz::LogLevel::value::INFO, "t{}-m{}", tid, seq);
            }
        });
    }
    for (auto &producer : producers)
    {
        producer.join();
    }
    ASSERT_TRUE(logger->flush().ok());
    logger.reset();

    const std::string content = read_file(path);
    ASSERT_FALSE(content.empty());
    EXPECT_EQ('\n', content.back());
    const auto lines = split_lines(content);
    ASSERT_EQ(expected.size(), lines.size());

    std::vector<std::string> actual;
    for (const auto &line : lines)
    {
        Json::CharReaderBuilder builder;
        std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
        Json::Value root;
        std::string errors;
        ASSERT_TRUE(reader->parse(line.data(), line.data() + line.size(), &root, &errors))
            << errors;
        ASSERT_TRUE(root.isObject());
        ASSERT_EQ(1u, root.size());
        ASSERT_TRUE(root.isMember("message"));
        actual.push_back(root["message"].asString());
    }
    std::sort(expected.begin(), expected.end());
    std::sort(actual.begin(), actual.end());
    EXPECT_EQ(expected, actual);
}

// -----------------------------------------------------------------------------
// §6 自定义 Sink：生命周期与并发调用契约
// -----------------------------------------------------------------------------

TEST(SinkLayerTest, CustomSinkLifetimeMatchesLogger)
{
    auto state = std::make_shared<CustomSinkState>();
    auto builder = std::make_unique<lcz::LocalLoggerBuilder>();
    builder->buildloggername("custom_sink_lifecycle");
    builder->buildloggerformatter("%m");
    builder->buildloggersink<CustomSink>(state);
    auto logger = builder->build();  // 默认异步 Logger：析构须先停止消费线程再释放 Sink
    builder.reset();  // 释放 builder 持有的 Sink 引用，仅由 Logger 保活

    auto sinks = logger->getSinks();
    ASSERT_EQ(1u, sinks.size());
    std::weak_ptr<lcz::LogSink> weak = sinks[0];
    sinks.clear();

    // Logger 以 shared_ptr 持有 Sink，外部的临时指针释放后仍由 Logger 保活
    EXPECT_FALSE(weak.expired());
    EXPECT_FALSE(state->destroyed.load(std::memory_order_relaxed));
    logger->Info("test_sink_layer.cc", 1, "a");
    EXPECT_TRUE(logger->flush().ok());
    EXPECT_EQ(1, state->log_calls.load(std::memory_order_relaxed));
    EXPECT_EQ(1, state->flush_calls.load(std::memory_order_relaxed));

    logger.reset();
    EXPECT_TRUE(weak.expired());
    EXPECT_TRUE(state->destroyed.load(std::memory_order_relaxed));
}

TEST(SinkLayerTest, SingleLoggerSerializesSinkLogAndFlush)
{
    auto state = std::make_shared<CustomSinkState>();
    auto sink = std::make_shared<CustomSink>(state);
    auto logger = make_sync_logger("custom_sink_concurrency", {sink});

    constexpr int kLogThreads = 4;
    constexpr int kLogsPerThread = 25;
    constexpr int kFlushes = 20;
    std::atomic<bool> go{false};
    std::vector<std::thread> workers;

    for (int tid = 0; tid < kLogThreads; ++tid)
    {
        workers.emplace_back([&, tid]() {
            while (!go.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
            for (int i = 0; i < kLogsPerThread; ++i)
            {
                logger->log(lcz::LogLevel::value::INFO, "l{}-{}", tid, i);
            }
        });
    }
    workers.emplace_back([&]() {
        while (!go.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        for (int i = 0; i < kFlushes; ++i)
        {
            (void)logger->flush();
        }
    });

    go.store(true, std::memory_order_release);
    for (auto &worker : workers)
    {
        worker.join();
    }

    EXPECT_EQ(kLogThreads * kLogsPerThread,
              state->log_calls.load(std::memory_order_relaxed));
    EXPECT_EQ(kFlushes, state->flush_calls.load(std::memory_order_relaxed));
    // 单个 Logger 的 sink I/O 锁保证同一 Sink 实例上的 log/flush 不并发。
    EXPECT_EQ(1, state->max_active.load(std::memory_order_relaxed));
}
