// =============================================================================
// test_async_looper.cc — AsyncLooper 锁外回调、生命周期与 Push 契约
// -----------------------------------------------------------------------------
// 总测什么：
//   §1 回调/sink I/O 在生产者互斥锁外执行：回调或 sink 阻塞时生产者仍可 push。
//   §2 stop() 等待进行中的回调，幂等、并发安全，停止后 push 返回 Stopped。
//   §3 Stop/Push 并发：阻塞的生产者被唤醒并返回 Stopped；Accepted 消息全部被
//      回调消费，不丢、不重、不破坏消息内容。
//   §4 析构等价于 stop：排空所有已接收消息并 join。
//   §5 超大消息 / 非法长度 / 空消息 / ASYNC_UNSAFE 满缓冲的返回状态。
// =============================================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <future>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "log_system/looper.hpp"
#include "log_system/Logger.hpp"

namespace {

using namespace std::chrono_literals;
using lcz::AsyncLooper;
using lcz::AsyncType;
using lcz::Buffer;
using lcz::PushResult;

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
        // 使用 system_clock 的 wait_until：GCC 的 steady_clock 条件变量等待在
        // TSan 下会被误报为 double lock。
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

void append_buffer(const Buffer &buf, std::mutex &mtx, std::string &out)
{
    std::string_view sv = buf.begin();
    std::lock_guard<std::mutex> lock(mtx);
    if (!sv.empty())
        out.append(sv.data(), sv.size());
}

}  // namespace

// -----------------------------------------------------------------------------
// §1 回调在锁外执行
// -----------------------------------------------------------------------------

TEST(AsyncLooperTest, CallbackRunsOutsideProducerMutex)
{
    CallbackGate gate;
    std::atomic<bool> gate_once{false};
    std::mutex out_mtx;
    std::string output;

    AsyncLooper looper([&](Buffer &buf) {
        if (!gate_once.exchange(true))
            gate.arrive_and_wait();
        append_buffer(buf, out_mtx, output);
    });

    EXPECT_EQ(PushResult::Accepted, looper.push("first"));
    EXPECT_TRUE(gate.wait_arrived(5000ms));

    // 旧实现回调持锁：这里 push 会阻塞；修复后应立即 Accepted
    auto push_future = std::async(std::launch::async, [&]() {
        return looper.push("second");
    });
    auto status = push_future.wait_for(2000ms);
    EXPECT_EQ(std::future_status::ready, status);
    if (status == std::future_status::ready) {
        EXPECT_EQ(PushResult::Accepted, push_future.get());
    }

    gate.release();
    looper.stop();
    if (status != std::future_status::ready) {
        EXPECT_EQ(PushResult::Accepted, push_future.get());
    }

    std::lock_guard<std::mutex> lock(out_mtx);
    EXPECT_EQ("firstsecond", output);
}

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

TEST(AsyncLooperTest, AsyncLoggerSinkIoDoesNotBlockProducer)
{
    CallbackGate gate;
    auto sink = std::make_shared<GatedSink>(gate);
    auto logger = std::make_shared<lcz::AsyncLogger>(
        "sink_gate_logger",
        std::make_shared<lcz::Formatter>("%m"),
        lcz::LogLevel::value::DEBUG,
        std::vector<lcz::LogSink::ptr>{sink},
        AsyncType::ASYNC_SAFE);

    logger->Info("test_async_looper.cc", 1, "first");
    EXPECT_TRUE(gate.wait_arrived(5000ms));

    auto info_future = std::async(std::launch::async, [&]() {
        logger->Info("test_async_looper.cc", 2, "second");
    });
    auto status = info_future.wait_for(2000ms);
    EXPECT_EQ(std::future_status::ready, status);

    gate.release();
    if (status == std::future_status::ready) {
        info_future.get();
    } else {
        info_future.wait();
    }
    logger.reset();  // 析构排空第二条日志并等待 sink 完成

    EXPECT_EQ("firstsecond", sink->output());
}

// -----------------------------------------------------------------------------
// §2 Stop 语义
// -----------------------------------------------------------------------------

TEST(AsyncLooperTest, StopWaitsForInFlightCallbackAndIsIdempotent)
{
    CallbackGate gate;
    std::atomic<bool> gate_once{false};
    AsyncLooper looper([&](Buffer &) {
        if (!gate_once.exchange(true))
            gate.arrive_and_wait();
    });

    EXPECT_EQ(PushResult::Accepted, looper.push("wake"));
    EXPECT_TRUE(gate.wait_arrived(5000ms));

    std::atomic<bool> stop_called{false};
    std::atomic<bool> stop_returned{false};
    std::thread stopper([&]() {
        stop_called = true;
        looper.stop();
        stop_returned = true;
    });

    for (int i = 0; i < 1000 && !stop_called.load(); ++i)
        std::this_thread::yield();
    std::this_thread::sleep_for(100ms);
    EXPECT_FALSE(stop_returned.load());

    gate.release();
    stopper.join();
    EXPECT_TRUE(stop_returned.load());

    looper.stop();  // 重复调用为 no-op
    EXPECT_EQ(PushResult::Stopped, looper.push("after-stop"));
}

TEST(AsyncLooperTest, ConcurrentStopCallersAllWaitForDrain)
{
    CallbackGate gate;
    std::atomic<bool> gate_once{false};
    AsyncLooper looper([&](Buffer &) {
        if (!gate_once.exchange(true))
            gate.arrive_and_wait();
    });

    EXPECT_EQ(PushResult::Accepted, looper.push("wake"));
    EXPECT_TRUE(gate.wait_arrived(5000ms));

    constexpr int kStoppers = 4;
    std::atomic<int> finished{0};
    std::vector<std::thread> stoppers;
    stoppers.reserve(kStoppers);
    for (int i = 0; i < kStoppers; ++i) {
        stoppers.emplace_back([&]() {
            looper.stop();
            finished.fetch_add(1);
        });
    }

    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(0, finished.load());

    gate.release();
    for (auto &t : stoppers)
        t.join();
    EXPECT_EQ(kStoppers, finished.load());
    EXPECT_EQ(PushResult::Stopped, looper.push("after-stop"));
}

TEST(AsyncLooperTest, StopRejectsBlockedAndSubsequentPush)
{
    CallbackGate gate;
    std::atomic<bool> gate_once{false};
    AsyncLooper looper(
        [&](Buffer &) {
            if (!gate_once.exchange(true))
                gate.arrive_and_wait();
        },
        AsyncType::ASYNC_SAFE, 8);

    EXPECT_EQ(PushResult::Accepted, looper.push("AAAA"));
    EXPECT_TRUE(gate.wait_arrived(5000ms));

    // 消费缓冲已有 AAAA，生产缓冲可再接收 8 字节
    EXPECT_EQ(PushResult::Accepted, looper.push("BBBBBBBB"));

    std::mutex result_mtx;
    std::condition_variable result_cv;
    bool pushed = false;
    PushResult result = PushResult::Accepted;
    std::atomic<bool> producer_started{false};
    std::thread producer([&]() {
        producer_started = true;
        PushResult r = looper.push("CCCC");  // 生产缓冲已满，应阻塞
        std::lock_guard<std::mutex> lock(result_mtx);
        result = r;
        pushed = true;
        result_cv.notify_all();
    });

    for (int i = 0; i < 1000 && !producer_started.load(); ++i)
        std::this_thread::yield();
    // 给 producer 时间进入阻塞等待；随后 stop 必须唤醒并拒绝它
    std::this_thread::sleep_for(100ms);

    std::thread stopper([&]() { looper.stop(); });

    {
        std::unique_lock<std::mutex> lock(result_mtx);
        EXPECT_TRUE(result_cv.wait_until(lock, std::chrono::system_clock::now() + 2000ms,
                                         [&]() { return pushed; }));
        if (pushed) {
            EXPECT_EQ(PushResult::Stopped, result);
        }
    }

    gate.release();
    producer.join();
    stopper.join();
    EXPECT_EQ(PushResult::Stopped, looper.push("after-stop"));
}

// -----------------------------------------------------------------------------
// §3 Stop/Push 并发下 Accepted 消息全部被消费
// -----------------------------------------------------------------------------

TEST(AsyncLooperTest, StopDrainsAllAcceptedMessagesWithoutLossOrDuplication)
{
    constexpr int kProducers = 4;
    constexpr int kMaxPerProducer = 5000;

    std::mutex out_mtx;
    std::string output;
    AsyncLooper looper(
        [&](Buffer &buf) { append_buffer(buf, out_mtx, output); },
        AsyncType::ASYNC_SAFE, 64);

    std::mutex accepted_mtx;
    std::vector<std::string> accepted;
    std::atomic<int> accepted_count{0};
    std::atomic<int> unexpected{0};
    std::atomic<int> started{0};

    std::vector<std::thread> producers;
    producers.reserve(kProducers);
    for (int tid = 0; tid < kProducers; ++tid) {
        producers.emplace_back([&, tid]() {
            started.fetch_add(1);
            for (int seq = 0; seq < kMaxPerProducer; ++seq) {
                char line[64];
                int n = std::snprintf(line, sizeof(line), "%d-%d\n", tid, seq);
                std::string_view sv(line, static_cast<size_t>(n));
                PushResult r = looper.push(sv);
                if (r == PushResult::Accepted) {
                    {
                        std::lock_guard<std::mutex> lock(accepted_mtx);
                        accepted.emplace_back(line, static_cast<size_t>(n - 1));
                    }
                    accepted_count.fetch_add(1);
                } else if (r == PushResult::Stopped) {
                    break;
                } else {
                    unexpected.fetch_add(1);
                    break;
                }
            }
        });
    }

    for (int i = 0; i < 1000 && started.load() < kProducers; ++i)
        std::this_thread::yield();
    for (int i = 0; i < 5000 && accepted_count.load() < 100; ++i)
        std::this_thread::yield();

    looper.stop();  // 与仍在 push 的生产者并发
    for (auto &t : producers)
        t.join();

    EXPECT_EQ(0, unexpected.load());

    std::vector<std::string> delivered;
    {
        std::lock_guard<std::mutex> lock(out_mtx);
        size_t pos = 0;
        while (pos < output.size()) {
            size_t nl = output.find('\n', pos);
            ASSERT_NE(std::string::npos, nl);
            delivered.emplace_back(output.substr(pos, nl - pos));
            pos = nl + 1;
        }
    }

    EXPECT_EQ(accepted.size(), delivered.size());
    EXPECT_EQ(accepted_count.load(), static_cast<int>(accepted.size()));

    std::vector<std::string> sorted_accepted = accepted;
    std::vector<std::string> sorted_delivered = delivered;
    std::sort(sorted_accepted.begin(), sorted_accepted.end());
    std::sort(sorted_delivered.begin(), sorted_delivered.end());
    EXPECT_EQ(sorted_accepted, sorted_delivered);
}

// -----------------------------------------------------------------------------
// §4 析构排空
// -----------------------------------------------------------------------------

TEST(AsyncLooperTest, DestructorDrainsAcceptedMessages)
{
    std::mutex out_mtx;
    std::string output;
    constexpr int kMessages = 200;

    {
        AsyncLooper looper([&](Buffer &buf) { append_buffer(buf, out_mtx, output); });
        for (int i = 0; i < kMessages; ++i) {
            EXPECT_EQ(PushResult::Accepted, looper.push("msg\n"));
        }
        // 不显式 stop：析构必须排空并 join
    }

    size_t newlines = 0;
    {
        std::lock_guard<std::mutex> lock(out_mtx);
        newlines = static_cast<size_t>(std::count(output.begin(), output.end(), '\n'));
    }
    EXPECT_EQ(static_cast<size_t>(kMessages), newlines);
}

// -----------------------------------------------------------------------------
// §5 Push 的边界返回值
// -----------------------------------------------------------------------------

TEST(AsyncLooperTest, PushRejectsInvalidAndOversizedMessages)
{
    std::mutex out_mtx;
    std::string output;
    AsyncLooper looper(
        [&](Buffer &buf) { append_buffer(buf, out_mtx, output); },
        AsyncType::ASYNC_SAFE, 16);

    std::string_view small = "abc";
    EXPECT_EQ(PushResult::InvalidArgument, looper.push(small, 4));
    EXPECT_EQ(PushResult::MessageTooLarge, looper.push(std::string(17, 'x')));
    EXPECT_EQ(PushResult::Accepted, looper.push(""));
    EXPECT_EQ(PushResult::Accepted, looper.push(std::string(16, 'y')));
    looper.stop();

    std::lock_guard<std::mutex> lock(out_mtx);
    EXPECT_EQ(std::string(16, 'y'), output);
}

TEST(AsyncLooperTest, UnsafeLooperReturnsBufferFullAtHardCapacity)
{
    CallbackGate gate;
    std::atomic<bool> gate_once{false};
    std::mutex out_mtx;
    std::string output;
    AsyncLooper looper(
        [&](Buffer &buf) {
            if (!gate_once.exchange(true))
                gate.arrive_and_wait();
            append_buffer(buf, out_mtx, output);
        },
        AsyncType::ASYNC_UNSAFE, 8);

    EXPECT_EQ(PushResult::Accepted, looper.push("AAAA"));
    EXPECT_TRUE(gate.wait_arrived(5000ms));
    EXPECT_EQ(PushResult::Accepted, looper.push("BBBBBBBB"));
    EXPECT_EQ(PushResult::BufferFull, looper.push("C"));

    gate.release();
    looper.stop();

    std::lock_guard<std::mutex> lock(out_mtx);
    EXPECT_EQ("AAAABBBBBBBB", output);
}

// -----------------------------------------------------------------------------
// §6 Drain 与 Push/Stop 的并发契约
// -----------------------------------------------------------------------------

TEST(AsyncLooperTest, DrainWaitsForAcceptedMessagesWhileStopRunsConcurrently)
{
    CallbackGate gate;
    std::atomic<bool> gate_once{false};
    std::mutex out_mtx;
    std::string output;
    AsyncLooper looper([&](Buffer &buf) {
        if (!gate_once.exchange(true))
            gate.arrive_and_wait();
        append_buffer(buf, out_mtx, output);
    });

    EXPECT_EQ(PushResult::Accepted, looper.push("first"));
    ASSERT_TRUE(gate.wait_arrived(5000ms));
    EXPECT_EQ(PushResult::Accepted, looper.push("second"));

    std::atomic<bool> drain_returned{false};
    std::atomic<bool> stop_returned{false};
    std::thread drainer([&]() {
        looper.drain();
        drain_returned.store(true, std::memory_order_release);
    });
    std::thread stopper([&]() {
        looper.stop();
        stop_returned.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(100ms);
    EXPECT_FALSE(drain_returned.load(std::memory_order_acquire));
    EXPECT_FALSE(stop_returned.load(std::memory_order_acquire));

    gate.release();
    drainer.join();
    stopper.join();

    EXPECT_TRUE(drain_returned.load(std::memory_order_acquire));
    EXPECT_TRUE(stop_returned.load(std::memory_order_acquire));
    std::lock_guard<std::mutex> lock(out_mtx);
    EXPECT_EQ("firstsecond", output);
}

TEST(AsyncLooperTest, DrainDoesNotWaitForMessagesAcceptedAfterCall)
{
    CallbackGate first_gate;
    CallbackGate second_gate;
    std::atomic<int> calls{0};
    std::mutex out_mtx;
    std::string output;
    AsyncLooper looper([&](Buffer &buf) {
        const int call = calls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (call == 1)
            first_gate.arrive_and_wait();
        else if (call == 2)
            second_gate.arrive_and_wait();
        append_buffer(buf, out_mtx, output);
    });

    EXPECT_EQ(PushResult::Accepted, looper.push("a"));
    ASSERT_TRUE(first_gate.wait_arrived(5000ms));

    std::atomic<bool> drain_returned{false};
    std::thread drainer([&]() {
        looper.drain();
        drain_returned.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(50ms);
    EXPECT_FALSE(drain_returned.load(std::memory_order_acquire));

    // 在 drain 调用之后被接受的记录不属于本次 drain 边界
    EXPECT_EQ(PushResult::Accepted, looper.push("b"));
    first_gate.release();

    for (int i = 0; i < 200 && !drain_returned.load(std::memory_order_acquire); ++i)
        std::this_thread::sleep_for(10ms);
    EXPECT_TRUE(drain_returned.load(std::memory_order_acquire));

    second_gate.release();
    drainer.join();
    looper.stop();
    std::lock_guard<std::mutex> lock(out_mtx);
    EXPECT_EQ("ab", output);
}
