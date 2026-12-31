// =============================================================================
// test_logger_frontend.cc — 日志前端：类型化 fmt API、统一路径与所有权
// -----------------------------------------------------------------------------
// 总测什么：
//   §1 类型化 log() 的零/单/多参数格式化与常见类型。
//   §2 运行时格式错误不抛异常、不提交消息；编译期格式串由 fmt::format_string 检查。
//   §3 被过滤级别不编码参数、不调用 formatter。
//   §4 五个级别与旧 printf 入口走同一条前端路径，输出/元数据一致。
//   §5 Logmsg 的移动/拷贝与默认初始化。
//   §6 异步日志器在调用返回后仍拥有参数与 payload（栈/堆/string_view）。
//   §7 Formatter 直接追加路径与 ostream 路径输出一致。
//   §8 旧 printf 方法与 LCZ_* 宏兼容性、宏调用点位置信息。
// =============================================================================

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "log_system/lcz_log.h"

namespace {

using namespace std::chrono_literals;

class CaptureSink : public lcz::LogSink {
public:
    lcz::SinkResult log(std::string_view data, size_t len) override
    {
        std::lock_guard<std::mutex> lock(_mtx);
        if (len > 0)
            _data.append(data.data(), len);
        _calls.fetch_add(1, std::memory_order_relaxed);
        return {};
    }

    std::string output() const
    {
        std::lock_guard<std::mutex> lock(_mtx);
        return _data;
    }

    size_t calls() const { return _calls.load(std::memory_order_relaxed); }

private:
    mutable std::mutex _mtx;
    std::string _data;
    std::atomic<size_t> _calls{0};
};

lcz::Logger::ptr make_sync_logger(const std::string &name,
                                  lcz::LogLevel::value level,
                                  const lcz::LogSink::ptr &sink,
                                  const std::string &pattern = "%m")
{
    return std::make_shared<lcz::SyncLogger>(
        name,
        std::make_shared<lcz::Formatter>(pattern),
        level,
        std::vector<lcz::LogSink::ptr>{sink});
}

class RootRestoreGuard {
public:
    RootRestoreGuard() : _saved(lcz::getrootLogger()) {}
    ~RootRestoreGuard()
    {
        if (_saved)
            lcz::LoggerManager::getInstance().initRootLogger(_saved);
    }

private:
    lcz::Logger::ptr _saved;
};

struct ProbeArg {
    static inline std::atomic<int> copies{0};
    static inline std::atomic<int> formats{0};

    explicit ProbeArg(int v = 0) : value(v) {}
    ProbeArg(const ProbeArg &other) : value(other.value)
    {
        copies.fetch_add(1, std::memory_order_relaxed);
    }
    ProbeArg(ProbeArg &&other) noexcept : value(other.value) {}
    ProbeArg &operator=(const ProbeArg &) = default;
    ProbeArg &operator=(ProbeArg &&) = default;

    int value;
};

class CallbackGate {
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
        // TSan 下 steady_clock 条件变量等待会被误报，统一用 system_clock。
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

class GatedSink : public lcz::LogSink {
public:
    explicit GatedSink(CallbackGate &gate) : _gate(gate) {}

    lcz::SinkResult log(std::string_view data, size_t len) override
    {
        if (!_once.exchange(true))
            _gate.arrive_and_wait();
        std::lock_guard<std::mutex> lock(_mtx);
        if (len > 0)
            _out.append(data.data(), len);
        return {};
    }

    std::string output() const
    {
        std::lock_guard<std::mutex> lock(_mtx);
        return _out;
    }

private:
    CallbackGate &_gate;
    std::atomic<bool> _once{false};
    mutable std::mutex _mtx;
    std::string _out;
};

std::string format_local_time(time_t value, const char *fmt)
{
    struct tm t;
    localtime_r(&value, &t);
    char buf[64] = {0};
    strftime(buf, sizeof(buf), fmt, &t);
    return std::string(buf);
}

}  // namespace

template <>
struct fmt::formatter<ProbeArg, char>
{
    constexpr auto parse(format_parse_context &ctx) -> decltype(ctx.begin())
    {
        auto it = ctx.begin();
        auto end = ctx.end();
        if (it != end && *it != '}')
            throw format_error("invalid format for ProbeArg");
        return it;
    }

    template <typename FormatContext>
    auto format(const ProbeArg &arg, FormatContext &ctx) const
        -> decltype(ctx.out())
    {
        ProbeArg::formats.fetch_add(1, std::memory_order_relaxed);
        return fmt::format_to(ctx.out(), "probe({})", arg.value);
    }
};

// -----------------------------------------------------------------------------
// §1 类型化 log() 的格式化形状
// -----------------------------------------------------------------------------

TEST(LoggerFrontendTest, TypedLogFormatsZeroOneAndMultipleArguments)
{
    auto sink = std::make_shared<CaptureSink>();
    auto logger = make_sync_logger("frontend_basic", lcz::LogLevel::value::DEBUG, sink);

    logger->log(lcz::LogLevel::Info, "zero");
    logger->log(lcz::LogLevel::Info, "one={}", 42);
    std::string user = "alice";
    double cost = 12.5;
    logger->log(lcz::LogLevel::Info, "user={} cost={}", user, cost);

    EXPECT_EQ("zeroone=42user=alice cost=12.5", sink->output());
    EXPECT_EQ(3u, sink->calls());
}

TEST(LoggerFrontendTest, TypedLogFormatsCommonTypes)
{
    auto sink = std::make_shared<CaptureSink>();
    auto logger = make_sync_logger("frontend_types", lcz::LogLevel::value::DEBUG, sink);

    std::string str = "str";
    std::string_view view = "view";
    const char *cstr = "cstr";
    char buf[] = "arr";
    const char *null_str = nullptr;

    logger->log(lcz::LogLevel::Info,
                "{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
                str, view, cstr, buf, -7, 42u, 3.14159, 3.5f, true, 'x',
                lcz::LogLevel::value::WARN, 3.14159, null_str);

    EXPECT_EQ("str|view|cstr|arr|-7|42|3.14159|3.5|true|x|WARN|3.14159|(null)",
              sink->output());
}

TEST(LoggerFrontendTest, LogLevelAliasesKeepEnumValues)
{
    EXPECT_EQ(lcz::LogLevel::value::UNKNOW, lcz::LogLevel::Unknown);
    EXPECT_EQ(lcz::LogLevel::value::DEBUG, lcz::LogLevel::Debug);
    EXPECT_EQ(lcz::LogLevel::value::INFO, lcz::LogLevel::Info);
    EXPECT_EQ(lcz::LogLevel::value::WARN, lcz::LogLevel::Warn);
    EXPECT_EQ(lcz::LogLevel::value::ERROR, lcz::LogLevel::Error);
    EXPECT_EQ(lcz::LogLevel::value::FATAL, lcz::LogLevel::Fatal);
    EXPECT_EQ(lcz::LogLevel::value::OFF, lcz::LogLevel::Off);
}

// -----------------------------------------------------------------------------
// §2 格式错误处理
// -----------------------------------------------------------------------------

TEST(LoggerFrontendTest, RuntimeFormatMismatchDoesNotThrowOrSubmit)
{
    auto sink = std::make_shared<CaptureSink>();
    auto logger = make_sync_logger("frontend_mismatch", lcz::LogLevel::value::DEBUG, sink);

    const size_t before = sink->calls();
    EXPECT_NO_THROW(logger->log(lcz::LogLevel::Info, fmt::runtime("{} {}"), "only-one"));
    EXPECT_NO_THROW(logger->log(lcz::LogLevel::Info, fmt::runtime("{"), "bad"));
    EXPECT_NO_THROW(logger->log(lcz::LogLevel::Info, fmt::runtime("{:d}"), "not-int"));
    EXPECT_EQ(before, sink->calls());

    logger->log(lcz::LogLevel::Info, fmt::runtime("valid={}"), 9);
    EXPECT_EQ("valid=9", sink->output());
}

// -----------------------------------------------------------------------------
// §3 过滤后不编码、不格式化
// -----------------------------------------------------------------------------

TEST(LoggerFrontendTest, FilteredLevelSkipsEncodingAndFormatting)
{
    ProbeArg::copies.store(0);
    ProbeArg::formats.store(0);

    auto sink = std::make_shared<CaptureSink>();
    auto logger = make_sync_logger("frontend_filter", lcz::LogLevel::value::WARN, sink);
    ProbeArg probe{7};

    logger->log(lcz::LogLevel::Info, "probe={}", probe);
    logger->Info("filtered_file.cc", 10, "filtered printf %d", 123);

    EXPECT_EQ(0, ProbeArg::copies.load());
    EXPECT_EQ(0, ProbeArg::formats.load());
    EXPECT_EQ(0u, sink->calls());
    EXPECT_TRUE(sink->output().empty());

    logger->setLevel(lcz::LogLevel::value::INFO);
    logger->log(lcz::LogLevel::Info, "probe={}", probe);

    EXPECT_EQ(1, ProbeArg::copies.load());
    EXPECT_EQ(1, ProbeArg::formats.load());
    EXPECT_EQ("probe=probe(7)", sink->output());
}

// -----------------------------------------------------------------------------
// §4 五级别统一路径与元数据
// -----------------------------------------------------------------------------

TEST(LoggerFrontendTest, AllFiveLevelsShareSamePathAndMetadata)
{
    auto sink = std::make_shared<CaptureSink>();
    auto logger = make_sync_logger("frontend_levels", lcz::LogLevel::value::DEBUG, sink,
                                   "[%p][%c]%T%m%n");

    logger->log(lcz::LogLevel::Debug, "value={}", 42);
    logger->log(lcz::LogLevel::Info, "value={}", 42);
    logger->log(lcz::LogLevel::Warn, "value={}", 42);
    logger->log(lcz::LogLevel::Error, "value={}", 42);
    logger->log(lcz::LogLevel::Fatal, "value={}", 42);

    logger->Debug("legacy", 1, "value=%d", 42);
    logger->Info("legacy", 1, "value=%d", 42);
    logger->Warn("legacy", 1, "value=%d", 42);
    logger->Error("legacy", 1, "value=%d", 42);
    logger->Fatal("legacy", 1, "value=%d", 42);

    const std::string expected_typed =
        "[DEBUG][frontend_levels]\tvalue=42\n"
        "[INFO][frontend_levels]\tvalue=42\n"
        "[WARN][frontend_levels]\tvalue=42\n"
        "[ERROR][frontend_levels]\tvalue=42\n"
        "[FATAL][frontend_levels]\tvalue=42\n";
    EXPECT_EQ(expected_typed + expected_typed, sink->output());
    EXPECT_EQ(10u, sink->calls());
}

TEST(LoggerFrontendTest, PreservesTimestampFileLineThreadAndLoggerMetadata)
{
    auto sink = std::make_shared<CaptureSink>();
    auto logger = make_sync_logger("meta_logger", lcz::LogLevel::value::DEBUG, sink,
                                   "[%d{%Y-%m-%d %H:%M:%S}][%t][%c][%f:%l][%p]%T%m%n");

    const time_t before = std::time(nullptr);
    logger->logAt(lcz::LogLevel::Warn, "typed_file.cc", 321, "typed={}", 7);
    logger->Info("legacy_file.cc", 654, "legacy=%d", 8);
    const time_t after = std::time(nullptr);

    std::ostringstream tid_stream;
    tid_stream << std::this_thread::get_id();
    const std::string tid = tid_stream.str();
    const std::string before_str = format_local_time(before, "%Y-%m-%d %H:%M:%S");
    const std::string after_str = format_local_time(after, "%Y-%m-%d %H:%M:%S");

    const std::string out = sink->output();
    const std::string tail_typed = "[" + tid + "][meta_logger][typed_file.cc:321][WARN]\ttyped=7\n";
    const std::string tail_legacy = "[" + tid + "][meta_logger][legacy_file.cc:654][INFO]\tlegacy=8\n";
    const std::string expected_before = "[" + before_str + "]" + tail_typed + "[" + before_str + "]" + tail_legacy;
    const std::string expected_after = "[" + after_str + "]" + tail_typed + "[" + after_str + "]" + tail_legacy;
    const std::string expected_mixed =
        "[" + before_str + "]" + tail_typed + "[" + after_str + "]" + tail_legacy;
    EXPECT_TRUE(out == expected_before || out == expected_after || out == expected_mixed)
        << "actual=" << out;
}

TEST(LoggerFrontendTest, MacroKeepsCallSiteFileLineAndLoggerMetadata)
{
    RootRestoreGuard restore;
    auto sink = std::make_shared<CaptureSink>();
    auto logger = make_sync_logger("macro_meta", lcz::LogLevel::value::DEBUG, sink,
                                   "[%c][%f:%l][%p]%m");
    lcz::LoggerManager::getInstance().replaceRootLogger(logger);

    const int expected_line = __LINE__ + 1;
    LCZ_INFO("macro-line=%d", expected_line);

    const std::string expected =
        "[macro_meta][" + std::string(__FILE__) + ":" +
        std::to_string(expected_line) + "][INFO]macro-line=" +
        std::to_string(expected_line);
    EXPECT_EQ(expected, sink->output());
}

// -----------------------------------------------------------------------------
// §5 Logmsg 移动/拷贝
// -----------------------------------------------------------------------------

TEST(LoggerFrontendTest, LogmsgMoveAndCopyPreserveFields)
{
    static_assert(std::is_nothrow_move_constructible_v<lcz::Logmsg>);
    static_assert(std::is_nothrow_move_assignable_v<lcz::Logmsg>);
    static_assert(std::is_copy_constructible_v<lcz::Logmsg>);
    static_assert(std::is_copy_assignable_v<lcz::Logmsg>);

    lcz::Logmsg original(lcz::LogLevel::value::WARN, "file.cc", 42,
                         "logger_name", "payload");
    const std::thread::id tid = std::this_thread::get_id();
    EXPECT_NE(0, original._time);
    EXPECT_EQ(lcz::LogLevel::value::WARN, original._level);
    EXPECT_EQ("file.cc", original._file);
    EXPECT_EQ(42u, original._line);
    EXPECT_EQ(tid, original._tid);
    EXPECT_EQ("logger_name", original._logger);
    EXPECT_EQ("payload", original._payload);

    lcz::Logmsg moved(std::move(original));
    EXPECT_EQ(lcz::LogLevel::value::WARN, moved._level);
    EXPECT_EQ("file.cc", moved._file);
    EXPECT_EQ(42u, moved._line);
    EXPECT_EQ(tid, moved._tid);
    EXPECT_EQ("logger_name", moved._logger);
    EXPECT_EQ("payload", moved._payload);

    lcz::Logmsg copied(moved);
    EXPECT_EQ(moved._time, copied._time);
    EXPECT_EQ(moved._level, copied._level);
    EXPECT_EQ(moved._file, copied._file);
    EXPECT_EQ(moved._line, copied._line);
    EXPECT_EQ(moved._tid, copied._tid);
    EXPECT_EQ(moved._logger, copied._logger);
    EXPECT_EQ(moved._payload, copied._payload);

    copied._payload.assign("copy-only");
    EXPECT_EQ("payload", moved._payload);

    lcz::Logmsg assigned;
    assigned = copied;
    EXPECT_EQ("copy-only", assigned._payload);

    lcz::Logmsg move_assigned;
    move_assigned = std::move(copied);
    EXPECT_EQ("copy-only", move_assigned._payload);

    lcz::Logmsg default_msg;
    EXPECT_EQ(0, default_msg._time);
    EXPECT_EQ(lcz::LogLevel::value::UNKNOW, default_msg._level);
    EXPECT_TRUE(default_msg._file.empty());
    EXPECT_EQ(0u, default_msg._line);
    EXPECT_TRUE(default_msg._logger.empty());
    EXPECT_TRUE(default_msg._payload.empty());
}

// -----------------------------------------------------------------------------
// §6 异步所有权
// -----------------------------------------------------------------------------

TEST(LoggerFrontendTest, AsyncLoggerOwnsArgumentsAfterCallReturns)
{
    CallbackGate gate;
    auto sink = std::make_shared<GatedSink>(gate);
    auto logger = std::make_shared<lcz::AsyncLogger>(
        "async_owner",
        std::make_shared<lcz::Formatter>("%m"),
        lcz::LogLevel::value::DEBUG,
        std::vector<lcz::LogSink::ptr>{sink},
        lcz::AsyncType::ASYNC_SAFE);

    std::string dynamic = "dynamic-payload";
    char stack_buf[32];
    std::strcpy(stack_buf, "stack-payload");
    std::string_view view = dynamic;

    logger->log(lcz::LogLevel::Info, "msg={} buf={} view={}", dynamic, stack_buf, view);
    ASSERT_TRUE(gate.wait_arrived(5000ms));

    dynamic.assign("MUTATED");
    std::memset(stack_buf, 'X', sizeof(stack_buf) - 1);
    stack_buf[sizeof(stack_buf) - 1] = '\0';
    view = std::string_view{};
    gate.release();

    char legacy_arg[32];
    std::strcpy(legacy_arg, "legacy-stack");
    logger->Info("test_logger_frontend.cc", 1, "legacy=%s", legacy_arg);
    std::memset(legacy_arg, 'Y', sizeof(legacy_arg) - 1);
    legacy_arg[sizeof(legacy_arg) - 1] = '\0';

    logger.reset();  // 析构排空并等待消费完成
    EXPECT_EQ("msg=dynamic-payload buf=stack-payload view=dynamic-payloadlegacy=legacy-stack",
              sink->output());
}

TEST(LoggerFrontendTest, AsyncLoggerPreservesEmbeddedNulAndBinaryPayload)
{
    auto sink = std::make_shared<CaptureSink>();
    auto logger = std::make_shared<lcz::AsyncLogger>(
        "async_binary",
        std::make_shared<lcz::Formatter>("%m"),
        lcz::LogLevel::value::DEBUG,
        std::vector<lcz::LogSink::ptr>{sink},
        lcz::AsyncType::ASYNC_SAFE);

    const std::string payload("head\0tail\x7f", 10);
    logger->log(lcz::LogLevel::Info, "{}", std::string_view(payload));
    logger.reset();

    EXPECT_EQ(1u, sink->calls());
    EXPECT_EQ(payload, sink->output());
}

// -----------------------------------------------------------------------------
// §7 Formatter 两条路径一致
// -----------------------------------------------------------------------------

TEST(LoggerFrontendTest, FormatterDirectAppendMatchesOstream)
{
    lcz::Logmsg msg(lcz::LogLevel::value::WARN, "dir/file.cc", 123,
                    "fmt_logger", "hello % world");
    msg._time = 1700000000;

    const std::vector<std::string> patterns = {
        "[%d{%Y-%m-%d %H:%M:%S}][%t][%c][%f:%l][%p]%T%m%n",
        "[%m]",
        "%p %f:%l %m%%literal",
        "%d{%s}|%t|%c|%f|%l|%p|%T|%m|%n",
        "%q%m",
        "%m trailing",
        "100%% %m!",
    };

    for (const auto &pattern : patterns) {
        lcz::Formatter formatter(pattern);
        std::ostringstream os;
        formatter.format(os, msg);
        EXPECT_EQ(os.str(), formatter.format(msg)) << "pattern=" << pattern;
    }
}

// -----------------------------------------------------------------------------
// §8 旧 printf 方法与宏兼容
// -----------------------------------------------------------------------------

TEST(LoggerFrontendTest, LegacyPrintfMethodsAndMacrosRemainCompatible)
{
    auto sink = std::make_shared<CaptureSink>();
    auto logger = make_sync_logger("legacy_compat", lcz::LogLevel::value::DEBUG, sink);

    logger->Debug("f", 1, "d=%d s=%s f=%.2f char=%c %% u=%u",
                  -5, "abc", 3.14159, 'Z', 42u);
    logger->Info("f", 2, "i=%lld", 1234567890123LL);
    logger->Warn("f", 3, "w=%x", 255u);
    const std::string err = "err";
    logger->Error("f", 4, "e=%s", err.c_str());
    logger->Fatal("f", 5, "fatal=%d", 9);

    EXPECT_EQ("d=-5 s=abc f=3.14 char=Z % u=42i=1234567890123w=ffe=errfatal=9",
              sink->output());
    EXPECT_EQ(5u, sink->calls());

    RootRestoreGuard restore;
    auto macro_sink = std::make_shared<CaptureSink>();
    auto macro_logger = make_sync_logger("legacy_macro", lcz::LogLevel::value::DEBUG,
                                         macro_sink);
    lcz::LoggerManager::getInstance().replaceRootLogger(macro_logger);

    LCZ_DEBUG("macro-debug=%d", 1);
    LCZ_INFO("macro info");
    LCZ_WARN("macro-warn=%s", "w");
    LCZ_ERROR("macro-error=%.1f", 2.5);
    LCZ_FATAL("macro-fatal=%c", 'F');

    EXPECT_EQ("macro-debug=1macro infomacro-warn=wmacro-error=2.5macro-fatal=F",
              macro_sink->output());
    EXPECT_EQ(5u, macro_sink->calls());
}
