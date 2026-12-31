// =============================================================================
// test_concurrency_stress.cc — 有界并发压力测试
// -----------------------------------------------------------------------------
// 总测什么：
//   §1 多生产者经 AsyncLooper 提交唯一编号记录，在慢消费者/背压下不丢、不重、
//      不损坏，并按每个生产者的接受顺序交付。
//   §2 ASYNC_UNSAFE 满缓冲并发 Push 返回 BufferFull，拒绝与接受分别计数；
//      被拒绝的记录不会出现在回调中。
//   §3 并发 stop() 与 push()：阻塞的生产者被唤醒返回 Stopped，已接受记录在
//      stop() 返回前全部完成回调（Shutdown Drain），之后的 push 返回 Stopped。
//   §4 AsyncLogger 并发提交/并发 flush + 确定性 Sink 写失败/flush 失败：
//      接受记录全部到达 Sink，错误按策略上报，错误不终止后续记录。
//   §5 LoggerManager 并发 access：根替换、快照读取、宏日志、注册/重命名/查重。
//
// 记录格式固定 32 字节：magic、producer、seq、payload、checksum。
// 环境变量（均有上限，默认值适合普通 ctest 短跑）：
//   LCZ_STRESS_PRODUCERS   默认 4，范围 [1, 16]
//   LCZ_STRESS_RECORDS     每个生产者记录数，默认 2000，范围 [100, 200000]
//   LCZ_STRESS_ITERATIONS  LoggerManager 迭代次数，默认 1000，范围 [100, 200000]
//   LCZ_STRESS_DURATION_MS 生产者侧定时上界（毫秒），默认 1000，范围 [100, 30000]
// =============================================================================

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "log_system/lcz_log.h"

namespace {

using namespace std::chrono_literals;

constexpr size_t kRecordBytes = 32;
constexpr uint32_t kRecordMagic = 0x4c435a52u;  // "LCZR"（小端字段值）

void store_le32(char* out, uint32_t value)
{
    for (size_t i = 0; i < 4; ++i)
        out[i] = static_cast<char>((value >> (8 * i)) & 0xffu);
}

void store_le64(char* out, uint64_t value)
{
    for (size_t i = 0; i < 8; ++i)
        out[i] = static_cast<char>((value >> (8 * i)) & 0xffu);
}

uint32_t load_le32(const char* in)
{
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i)
        value |= static_cast<uint32_t>(static_cast<unsigned char>(in[i])) << (8 * i);
    return value;
}

uint64_t load_le64(const char* in)
{
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i)
        value |= static_cast<uint64_t>(static_cast<unsigned char>(in[i])) << (8 * i);
    return value;
}

uint64_t record_checksum(uint32_t producer, uint64_t seq, uint64_t payload)
{
    uint64_t hash = 1469598103934665603ULL;
    auto mix = [&](uint8_t byte) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    };
    for (size_t i = 0; i < 4; ++i)
        mix(static_cast<uint8_t>((producer >> (8 * i)) & 0xffu));
    for (size_t i = 0; i < 8; ++i)
        mix(static_cast<uint8_t>((seq >> (8 * i)) & 0xffu));
    for (size_t i = 0; i < 8; ++i)
        mix(static_cast<uint8_t>((payload >> (8 * i)) & 0xffu));
    return hash;
}

std::array<char, kRecordBytes> make_record(uint32_t producer, uint64_t seq)
{
    std::array<char, kRecordBytes> record{};
    const uint64_t payload =
        ((static_cast<uint64_t>(producer) + 1ULL) * 0x9e3779b97f4a7c15ULL) ^
        (seq * 0xbf58476d1ce4e5b9ULL);
    const uint64_t checksum = record_checksum(producer, seq, payload);
    store_le32(record.data(), kRecordMagic);
    store_le32(record.data() + 4, producer);
    store_le64(record.data() + 8, seq);
    store_le64(record.data() + 16, payload);
    store_le64(record.data() + 24, checksum);
    return record;
}

struct DecodedRecord
{
    uint32_t producer{0};
    uint64_t seq{0};
};

bool decode_record(std::string_view data, DecodedRecord& out)
{
    if (data.size() != kRecordBytes)
        return false;
    if (load_le32(data.data()) != kRecordMagic)
        return false;
    out.producer = load_le32(data.data() + 4);
    out.seq = load_le64(data.data() + 8);
    const uint64_t payload = load_le64(data.data() + 16);
    const uint64_t checksum = load_le64(data.data() + 24);
    if (checksum != record_checksum(out.producer, out.seq, payload))
        return false;
    const uint64_t expected_payload =
        ((static_cast<uint64_t>(out.producer) + 1ULL) * 0x9e3779b97f4a7c15ULL) ^
        (out.seq * 0xbf58476d1ce4e5b9ULL);
    return payload == expected_payload;
}

size_t env_size(const char* name, size_t fallback, size_t min_value, size_t max_value)
{
    const char* raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0')
        return fallback;
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0')
        return fallback;
    if (parsed < min_value)
        return min_value;
    if (parsed > max_value)
        return max_value;
    return static_cast<size_t>(parsed);
}

struct StressConfig
{
    size_t producers;
    size_t records;
    size_t iterations;
    size_t duration_ms;
};

StressConfig load_config()
{
    return {
        env_size("LCZ_STRESS_PRODUCERS", 4, 1, 16),
        env_size("LCZ_STRESS_RECORDS", 2000, 100, 200000),
        env_size("LCZ_STRESS_ITERATIONS", 1000, 100, 200000),
        env_size("LCZ_STRESS_DURATION_MS", 1000, 100, 30000),
    };
}

// 仅消费者线程写入；测试在所有生产者/消费者线程结束后再校验。
class DeliveryTracker
{
public:
    DeliveryTracker(size_t producers, size_t max_seq)
        : _producers(producers),
          _max_seq(max_seq),
          _delivered(producers * max_seq, 0),
          _last_seq(producers, 0),
          _has_last(producers, 0)
    {
    }

    void consume(std::string_view record)
    {
        DecodedRecord decoded;
        if (!decode_record(record, decoded) || decoded.producer >= _producers ||
            decoded.seq >= _max_seq) {
            ++malformed;
            return;
        }
        const size_t index = static_cast<size_t>(decoded.producer) * _max_seq +
                             static_cast<size_t>(decoded.seq);
        if (_delivered[index] != 0) {
            ++duplicates;
            return;
        }
        if (_has_last[decoded.producer] != 0 &&
            decoded.seq <= _last_seq[decoded.producer]) {
            ++order_errors;
        }
        _delivered[index] = 1;
        _last_seq[decoded.producer] = decoded.seq;
        _has_last[decoded.producer] = 1;
        ++delivered_count;
    }

    bool was_delivered(size_t producer, uint64_t seq) const
    {
        if (producer >= _producers || seq >= _max_seq)
            return false;
        return _delivered[producer * _max_seq + static_cast<size_t>(seq)] != 0;
    }

    size_t producers() const { return _producers; }
    size_t max_seq() const { return _max_seq; }

    uint64_t delivered_count{0};
    uint64_t malformed{0};
    uint64_t duplicates{0};
    uint64_t order_errors{0};

private:
    size_t _producers;
    size_t _max_seq;
    std::vector<uint8_t> _delivered;
    std::vector<uint64_t> _last_seq;
    std::vector<uint8_t> _has_last;
};

struct ProducerOutcome
{
    uint32_t producer{0};
    std::vector<uint8_t> accepted;
    uint64_t accepted_count{0};
    uint64_t rejected_stopped{0};
    uint64_t rejected_full{0};
    uint64_t rejected_other{0};
    uint64_t attempts{0};

    void mark_accepted(uint64_t seq)
    {
        if (seq < accepted.size())
            accepted[static_cast<size_t>(seq)] = 1;
        ++accepted_count;
    }
};

std::string verify_delivery(const DeliveryTracker& tracker,
                            const std::vector<ProducerOutcome>& outcomes)
{
    std::ostringstream errors;
    if (tracker.malformed != 0)
        errors << " malformed=" << tracker.malformed;
    if (tracker.duplicates != 0)
        errors << " duplicates=" << tracker.duplicates;
    if (tracker.order_errors != 0)
        errors << " order_errors=" << tracker.order_errors;

    uint64_t expected_total = 0;
    if (outcomes.size() != tracker.producers()) {
        errors << " outcome_producers=" << outcomes.size()
               << " tracker_producers=" << tracker.producers();
        return errors.str();
    }
    for (size_t p = 0; p < outcomes.size(); ++p) {
        const ProducerOutcome& outcome = outcomes[p];
        if (outcome.accepted.size() != tracker.max_seq()) {
            errors << " producer" << p << "_accepted_size=" << outcome.accepted.size()
                   << " expected=" << tracker.max_seq();
            continue;
        }
        for (size_t seq = 0; seq < outcome.accepted.size(); ++seq) {
            const bool accepted = outcome.accepted[seq] != 0;
            if (accepted)
                ++expected_total;
            if (accepted != tracker.was_delivered(p, seq)) {
                errors << " mismatch(producer=" << p << ",seq=" << seq
                       << ",accepted=" << accepted
                       << ",delivered=" << tracker.was_delivered(p, seq) << ")";
                return errors.str();
            }
        }
    }
    if (expected_total != tracker.delivered_count) {
        errors << " accepted_total=" << expected_total
               << " delivered_total=" << tracker.delivered_count;
    }
    return errors.str();
}

class Gate
{
public:
    void enter_and_wait()
    {
        std::unique_lock<std::mutex> lock(_mtx);
        _entered = true;
        _cv.notify_all();
        _cv.wait(lock, [this]() { return _released; });
    }

    bool wait_entered(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(_mtx);
        // system_clock 的 wait_until，规避 GCC steady_clock 在 TSan 下的误报。
        return _cv.wait_until(lock, std::chrono::system_clock::now() + timeout,
                              [this]() { return _entered; });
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
    bool _entered{false};
    bool _released{false};
};

class CountingSink : public lcz::LogSink
{
public:
    lcz::SinkResult log(std::string_view, size_t) override
    {
        calls.fetch_add(1, std::memory_order_relaxed);
        return lcz::SinkResult::success();
    }

    std::atomic<uint64_t> calls{0};
};

class FailingRecordingSink : public lcz::LogSink
{
public:
    explicit FailingRecordingSink(DeliveryTracker& tracker) : _tracker(tracker) {}

    lcz::SinkResult log(std::string_view data, size_t len) override
    {
        std::lock_guard<std::mutex> lock(_mtx);
        ++log_calls;
        if (len > data.size()) {
            ADD_FAILURE() << "sink received invalid length " << len << " > " << data.size();
            return lcz::SinkResult::failure(lcz::SinkErrorCode::InvalidArgument,
                                            "invalid sink length");
        }
        const std::string_view record = data.substr(0, len);
        DecodedRecord decoded;
        const bool valid = decode_record(record, decoded);
        _tracker.consume(record);
        if (valid && decoded.seq % 7 == 3) {
            ++log_failures;
            return lcz::SinkResult::failure(lcz::SinkErrorCode::WriteFailed,
                                            "injected log failure");
        }
        return lcz::SinkResult::success();
    }

    lcz::SinkResult flush() override
    {
        std::lock_guard<std::mutex> lock(_mtx);
        ++flush_calls;
        if (flush_calls % 3 == 0) {
            ++flush_failures;
            return lcz::SinkResult::failure(lcz::SinkErrorCode::FlushFailed,
                                            "injected flush failure");
        }
        return lcz::SinkResult::success();
    }

    struct Snapshot
    {
        uint64_t log_calls;
        uint64_t log_failures;
        uint64_t flush_calls;
        uint64_t flush_failures;
    };

    Snapshot snapshot() const
    {
        std::lock_guard<std::mutex> lock(_mtx);
        return {log_calls, log_failures, flush_calls, flush_failures};
    }

    DeliveryTracker& tracker() { return _tracker; }

private:
    mutable std::mutex _mtx;
    DeliveryTracker& _tracker;
    uint64_t log_calls{0};
    uint64_t log_failures{0};
    uint64_t flush_calls{0};
    uint64_t flush_failures{0};
};

class RootRestoreGuard
{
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

lcz::Logger::ptr make_sync_logger(const std::string& name,
                                  lcz::LogLevel::value level,
                                  const lcz::LogSink::ptr& sink)
{
    return std::make_shared<lcz::SyncLogger>(
        name,
        std::make_shared<lcz::Formatter>("%m"),
        level,
        std::vector<lcz::LogSink::ptr>{sink});
}

}  // namespace

// -----------------------------------------------------------------------------
// §1 多生产者 + 背压：记录唯一、无丢失/重复/损坏、按生产者 FIFO
// -----------------------------------------------------------------------------

TEST(ConcurrencyStressTest, MultiProducerLooperNoLossDuplicationCorruption)
{
    const StressConfig cfg = load_config();
    const size_t producers = cfg.producers;
    const size_t records = cfg.records;

    DeliveryTracker tracker(producers, records);
    std::atomic<uint64_t> callback_batches{0};

    lcz::AsyncLooper looper(
        [&](lcz::Buffer& buf) {
            buf.for_each_record([&](std::string_view record) {
                tracker.consume(record);
            });
            callback_batches.fetch_add(1, std::memory_order_relaxed);
            // 慢消费者制造队列背压，迫使 ASYNC_SAFE 生产者等待缓冲区空间。
            std::this_thread::sleep_for(50us);
        },
        lcz::AsyncType::ASYNC_SAFE, 2048);

    std::vector<ProducerOutcome> outcomes(producers);
    for (size_t p = 0; p < producers; ++p) {
        outcomes[p].producer = static_cast<uint32_t>(p);
        outcomes[p].accepted.assign(records, 0);
    }

    std::latch start(producers);
    std::vector<std::thread> threads;
    threads.reserve(producers);
    for (size_t p = 0; p < producers; ++p) {
        threads.emplace_back([&, p]() {
            start.arrive_and_wait();
            for (size_t seq = 0; seq < records; ++seq) {
                const auto record = make_record(static_cast<uint32_t>(p), seq);
                const lcz::PushResult result = looper.push(
                    std::string_view(record.data(), record.size()));
                ++outcomes[p].attempts;
                switch (result) {
                    case lcz::PushResult::Accepted:
                        outcomes[p].mark_accepted(seq);
                        break;
                    case lcz::PushResult::Stopped:
                        ++outcomes[p].rejected_stopped;
                        break;
                    case lcz::PushResult::BufferFull:
                        ++outcomes[p].rejected_full;
                        break;
                    default:
                        ++outcomes[p].rejected_other;
                        break;
                }
            }
        });
    }
    for (auto& thread : threads)
        thread.join();
    looper.stop();

    uint64_t accepted = 0;
    uint64_t stopped = 0;
    uint64_t full = 0;
    uint64_t other = 0;
    for (const auto& outcome : outcomes) {
        accepted += outcome.accepted_count;
        stopped += outcome.rejected_stopped;
        full += outcome.rejected_full;
        other += outcome.rejected_other;
    }

    EXPECT_EQ(producers * records, accepted);
    EXPECT_EQ(0u, stopped);
    EXPECT_EQ(0u, full);
    EXPECT_EQ(0u, other);
    EXPECT_GT(callback_batches.load(std::memory_order_relaxed), 0u);

    const std::string delivery_error = verify_delivery(tracker, outcomes);
    EXPECT_TRUE(delivery_error.empty()) << delivery_error;
    EXPECT_EQ(producers * records, tracker.delivered_count);
}

// -----------------------------------------------------------------------------
// §2 ASYNC_UNSAFE 满缓冲：并发 Push 返回 BufferFull，拒绝单独计数
// -----------------------------------------------------------------------------

TEST(ConcurrencyStressTest, UnsafeLooperRejectsFullBufferAndAccountsRejected)
{
    const StressConfig cfg = load_config();
    const size_t producers = cfg.producers;
    const size_t records = cfg.records;
    const size_t capacity_bytes = 8 * kRecordBytes;  // 生产缓冲恰好容纳 8 条

    DeliveryTracker tracker(producers, records + 1);
    Gate gate;
    std::atomic<bool> first_callback{true};

    lcz::AsyncLooper looper(
        [&](lcz::Buffer& buf) {
            if (first_callback.exchange(false, std::memory_order_acq_rel))
                gate.enter_and_wait();
            buf.for_each_record([&](std::string_view record) {
                tracker.consume(record);
            });
        },
        lcz::AsyncType::ASYNC_UNSAFE, capacity_bytes);

    // 预热记录让消费者进入回调并阻塞在 gate 上；此时生产缓冲为空。
    const auto warm = make_record(0, 0);
    ASSERT_EQ(lcz::PushResult::Accepted,
              looper.push(std::string_view(warm.data(), warm.size())));
    ASSERT_TRUE(gate.wait_entered(5000ms));

    std::vector<ProducerOutcome> outcomes(producers);
    for (size_t p = 0; p < producers; ++p) {
        outcomes[p].producer = static_cast<uint32_t>(p);
        outcomes[p].accepted.assign(records + 1, 0);
    }
    outcomes[0].accepted[0] = 1;  // 预热记录已接受并计入 bitmap，不计入并发 attempts

    std::latch start(producers);
    std::vector<std::thread> threads;
    threads.reserve(producers);
    for (size_t p = 0; p < producers; ++p) {
        threads.emplace_back([&, p]() {
            start.arrive_and_wait();
            for (size_t seq = 1; seq <= records; ++seq) {
                const auto record = make_record(static_cast<uint32_t>(p), seq);
                const lcz::PushResult result = looper.push(
                    std::string_view(record.data(), record.size()));
                ++outcomes[p].attempts;
                switch (result) {
                    case lcz::PushResult::Accepted:
                        outcomes[p].mark_accepted(seq);
                        break;
                    case lcz::PushResult::Stopped:
                        ++outcomes[p].rejected_stopped;
                        break;
                    case lcz::PushResult::BufferFull:
                        ++outcomes[p].rejected_full;
                        break;
                    default:
                        ++outcomes[p].rejected_other;
                        break;
                }
            }
        });
    }
    for (auto& thread : threads)
        thread.join();

    // 消费线程仍阻塞在 gate 上，因此生产者缓冲只接收了 8 条，其余均被拒绝。
    uint64_t accepted = 1;  // warm
    uint64_t stopped = 0;
    uint64_t full = 0;
    uint64_t other = 0;
    for (const auto& outcome : outcomes) {
        accepted += outcome.accepted_count;
        stopped += outcome.rejected_stopped;
        full += outcome.rejected_full;
        other += outcome.rejected_other;
    }
    EXPECT_LE(accepted, 1 + capacity_bytes / kRecordBytes);
    EXPECT_EQ(producers * records, stopped + full + other + (accepted - 1));
    EXPECT_GT(full, 0u);
    EXPECT_EQ(0u, stopped);
    EXPECT_EQ(0u, other);

    gate.release();
    looper.stop();

    const std::string delivery_error = verify_delivery(tracker, outcomes);
    EXPECT_TRUE(delivery_error.empty()) << delivery_error;
    EXPECT_EQ(accepted, tracker.delivered_count);
}

// -----------------------------------------------------------------------------
// §3 并发 Stop/Push：Shutdown Drain 已接受记录，拒绝返回 Stopped
// -----------------------------------------------------------------------------

TEST(ConcurrencyStressTest, ConcurrentStopAndPushDrainsAcceptedAndAccountsStopped)
{
    const StressConfig cfg = load_config();
    const size_t producers = cfg.producers;
    const size_t records = cfg.records;
    const size_t threshold = 16;

    DeliveryTracker tracker(producers, records);
    Gate gate;
    std::atomic<bool> first_callback{true};

    lcz::AsyncLooper looper(
        [&](lcz::Buffer& buf) {
            if (first_callback.exchange(false, std::memory_order_acq_rel))
                gate.enter_and_wait();
            buf.for_each_record([&](std::string_view record) {
                tracker.consume(record);
            });
        },
        lcz::AsyncType::ASYNC_SAFE, 1024);  // 生产缓冲最多 32 条，小于单生产者 records

    std::vector<ProducerOutcome> outcomes(producers);
    for (size_t p = 0; p < producers; ++p) {
        outcomes[p].producer = static_cast<uint32_t>(p);
        outcomes[p].accepted.assign(records, 0);
    }

    std::mutex progress_mtx;
    std::condition_variable progress_cv;
    uint64_t accepted_total = 0;
    const auto producer_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(cfg.duration_ms);

    std::latch start(producers);
    std::vector<std::thread> threads;
    threads.reserve(producers);
    for (size_t p = 0; p < producers; ++p) {
        threads.emplace_back([&, p]() {
            start.arrive_and_wait();
            for (size_t seq = 0; seq < records; ++seq) {
                if (std::chrono::steady_clock::now() >= producer_deadline)
                    break;
                const auto record = make_record(static_cast<uint32_t>(p), seq);
                const lcz::PushResult result = looper.push(
                    std::string_view(record.data(), record.size()));
                ++outcomes[p].attempts;
                switch (result) {
                    case lcz::PushResult::Accepted:
                        outcomes[p].mark_accepted(seq);
                        {
                            std::lock_guard<std::mutex> lock(progress_mtx);
                            ++accepted_total;
                            if (accepted_total == threshold)
                                progress_cv.notify_all();
                        }
                        break;
                    case lcz::PushResult::Stopped:
                        ++outcomes[p].rejected_stopped;
                        return;
                    case lcz::PushResult::BufferFull:
                        ++outcomes[p].rejected_full;
                        return;
                    default:
                        ++outcomes[p].rejected_other;
                        return;
                }
            }
        });
    }

    {
        std::unique_lock<std::mutex> lock(progress_mtx);
        const bool ready = progress_cv.wait_until(
            lock, std::chrono::system_clock::now() + 15000ms,
            [&]() { return accepted_total >= threshold; });
        ASSERT_TRUE(ready);
    }
    ASSERT_TRUE(gate.wait_entered(5000ms));

    std::atomic<bool> stop_started{false};
    std::atomic<bool> stop_returned{false};
    std::thread stopper([&]() {
        stop_started.store(true, std::memory_order_release);
        looper.stop();
        stop_returned.store(true, std::memory_order_release);
    });
    while (!stop_started.load(std::memory_order_acquire))
        std::this_thread::yield();
    std::this_thread::sleep_for(20ms);
    EXPECT_FALSE(stop_returned.load(std::memory_order_acquire));

    gate.release();
    stopper.join();
    for (auto& thread : threads)
        thread.join();

    EXPECT_TRUE(stop_returned.load(std::memory_order_acquire));
    EXPECT_EQ(lcz::PushResult::Stopped, looper.push("after-stop"));

    uint64_t accepted = 0;
    uint64_t stopped = 0;
    uint64_t full = 0;
    uint64_t other = 0;
    for (const auto& outcome : outcomes) {
        accepted += outcome.accepted_count;
        stopped += outcome.rejected_stopped;
        full += outcome.rejected_full;
        other += outcome.rejected_other;
        EXPECT_EQ(outcome.attempts, outcome.accepted_count +
                                        outcome.rejected_stopped +
                                        outcome.rejected_full +
                                        outcome.rejected_other);
    }
    EXPECT_GE(accepted, threshold);
    EXPECT_GT(stopped, 0u);
    EXPECT_EQ(0u, full);
    EXPECT_EQ(0u, other);

    const std::string delivery_error = verify_delivery(tracker, outcomes);
    EXPECT_TRUE(delivery_error.empty()) << delivery_error;
    EXPECT_EQ(accepted, tracker.delivered_count);
}

// -----------------------------------------------------------------------------
// §4 AsyncLogger 并发提交/flush 与 Sink 失败上报
// -----------------------------------------------------------------------------

TEST(ConcurrencyStressTest, AsyncLoggerFlushAndSinkFailureAccountsEveryRecord)
{
    const StressConfig cfg = load_config();
    const size_t producers = cfg.producers;
    const size_t records = cfg.records;

    DeliveryTracker tracker(producers, records);
    auto sink = std::make_shared<FailingRecordingSink>(tracker);
    auto logger = std::make_shared<lcz::AsyncLogger>(
        "stress_sink_flush_logger",
        std::make_shared<lcz::Formatter>("%m"),
        lcz::LogLevel::value::INFO,
        std::vector<lcz::LogSink::ptr>{sink},
        lcz::AsyncType::ASYNC_SAFE);

    std::atomic<uint64_t> reported_log_errors{0};
    std::atomic<uint64_t> reported_flush_errors{0};
    std::atomic<uint64_t> reported_other{0};
    std::atomic<uint64_t> reported_ok{0};
    logger->setErrorHandler([&](std::string_view operation, const lcz::SinkResult& result) {
        if (result.ok()) {
            reported_ok.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (operation == "log")
            reported_log_errors.fetch_add(1, std::memory_order_relaxed);
        else if (operation == "flush")
            reported_flush_errors.fetch_add(1, std::memory_order_relaxed);
        else
            reported_other.fetch_add(1, std::memory_order_relaxed);
    });

    std::vector<ProducerOutcome> outcomes(producers);
    for (size_t p = 0; p < producers; ++p) {
        outcomes[p].producer = static_cast<uint32_t>(p);
        outcomes[p].accepted.assign(records, 1);
        outcomes[p].accepted_count = records;
    }

    std::latch start(producers + 1);
    std::atomic<bool> stop_flusher{false};
    std::thread flusher([&]() {
        start.arrive_and_wait();
        while (!stop_flusher.load(std::memory_order_relaxed)) {
            (void)logger->flush();
            std::this_thread::sleep_for(100us);
        }
    });

    std::vector<std::thread> threads;
    threads.reserve(producers);
    for (size_t p = 0; p < producers; ++p) {
        threads.emplace_back([&, p]() {
            start.arrive_and_wait();
            for (size_t seq = 0; seq < records; ++seq) {
                const auto record = make_record(static_cast<uint32_t>(p), seq);
                logger->log(lcz::LogLevel::value::INFO, "{}",
                            std::string_view(record.data(), record.size()));
            }
        });
    }
    for (auto& thread : threads)
        thread.join();
    stop_flusher.store(true, std::memory_order_relaxed);
    flusher.join();

    const lcz::SinkResult final_result = logger->flush();
    if (!final_result.ok()) {
        EXPECT_EQ(lcz::SinkErrorCode::FlushFailed, final_result.code)
            << final_result.message;
    }
    logger.reset();

    const FailingRecordingSink::Snapshot snapshot = sink->snapshot();
    const uint64_t failing_per_producer =
        records / 7 + ((records % 7) > 3 ? 1u : 0u);
    const uint64_t expected_log_failures = producers * failing_per_producer;

    EXPECT_EQ(producers * records, snapshot.log_calls);
    EXPECT_EQ(expected_log_failures, snapshot.log_failures);
    EXPECT_GE(snapshot.flush_calls, 1u);
    EXPECT_EQ(expected_log_failures, reported_log_errors.load());
    EXPECT_EQ(snapshot.flush_failures, reported_flush_errors.load());
    EXPECT_EQ(0u, reported_other.load());
    EXPECT_EQ(0u, reported_ok.load());

    const std::string delivery_error = verify_delivery(tracker, outcomes);
    EXPECT_TRUE(delivery_error.empty()) << delivery_error;
    EXPECT_EQ(producers * records, tracker.delivered_count);
}

// -----------------------------------------------------------------------------
// §5 LoggerManager 并发访问
// -----------------------------------------------------------------------------

TEST(ConcurrencyStressTest, LoggerManagerConcurrentAccessStress)
{
    const StressConfig cfg = load_config();
    const size_t iterations = cfg.iterations;

    RootRestoreGuard restore;
    auto& manager = lcz::LoggerManager::getInstance();
    static std::atomic<uint64_t> test_serial{0};
    const std::string prefix =
        "stress_mgr_" + std::to_string(test_serial.fetch_add(1) + 1) + "_";

    auto root_sink = std::make_shared<CountingSink>();
    auto root_a = make_sync_logger(prefix + "root_a", lcz::LogLevel::value::DEBUG,
                                   root_sink);
    auto root_b = make_sync_logger(prefix + "root_b", lcz::LogLevel::value::DEBUG,
                                   root_sink);
    // 先替换为测试根日志器，避免并发开始时宏命中默认根日志器。
    manager.replaceRootLogger(root_a);

    auto ren_sink = std::make_shared<CountingSink>();
    auto rename_logger =
        make_sync_logger(prefix + "ren_a", lcz::LogLevel::value::DEBUG, ren_sink);
    manager.addLogger(rename_logger);

    const std::string level_name = prefix + "level";
    auto level_logger =
        make_sync_logger(level_name, lcz::LogLevel::value::DEBUG,
                         std::make_shared<CountingSink>());
    manager.addLogger(level_logger);

    const std::string dup_name = prefix + "dup";
    constexpr size_t kDupCandidates = 4;
    std::vector<lcz::Logger::ptr> dup_loggers;
    for (size_t i = 0; i < kDupCandidates; ++i) {
        dup_loggers.push_back(
            make_sync_logger(dup_name, lcz::LogLevel::value::DEBUG,
                             std::make_shared<CountingSink>()));
    }

    std::atomic<uint64_t> invalid{0};
    std::atomic<uint64_t> reader_ops{0};
    std::atomic<uint64_t> rename_ops{0};
    std::atomic<uint64_t> rename_ok{0};
    std::atomic<uint64_t> set_level_calls{0};
    std::atomic<uint64_t> set_level_ok{0};
    std::atomic<uint64_t> add_calls{0};

    const size_t macro_threads = 2;
    const size_t dup_threads = 4;
    const size_t total_threads = 1 /*writer*/ + 2 /*macro*/ + 1 /*reader*/ +
                                 1 /*renamer*/ + dup_threads;
    (void)macro_threads;
    std::latch start(total_threads);
    std::vector<std::thread> threads;
    threads.reserve(total_threads);

    // 根日志器替换线程。
    threads.emplace_back([&]() {
        start.arrive_and_wait();
        for (size_t i = 0; i < iterations; ++i)
            manager.replaceRootLogger((i % 2 == 0) ? root_b : root_a);
    });

    // 宏日志线程：每次调用只取一次根快照，替换下也必须恰好写一次。
    for (size_t t = 0; t < macro_threads; ++t) {
        threads.emplace_back([&, t]() {
            start.arrive_and_wait();
            for (size_t i = 0; i < iterations; ++i)
                LCZ_INFO("stress-macro-%zu-%zu", t, i);
        });
    }

    // 读者：并发取根快照、按名查找、级别设置、存在性检查。
    threads.emplace_back([&]() {
        start.arrive_and_wait();
        for (size_t i = 0; i < iterations; ++i) {
            auto root = manager.rootLogger();
            if (!root) {
                invalid.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const std::string name = root->getLogger();
            if (name != prefix + "root_a" && name != prefix + "root_b")
                invalid.fetch_add(1, std::memory_order_relaxed);
            auto named = manager.getLogger(name);
            if (named && named.get() != root_a.get() && named.get() != root_b.get())
                invalid.fetch_add(1, std::memory_order_relaxed);
            (void)manager.hasLogger(name);
            const lcz::LogLevel::value level =
                (i % 2 == 0) ? lcz::LogLevel::value::DEBUG : lcz::LogLevel::value::INFO;
            set_level_calls.fetch_add(1, std::memory_order_relaxed);
            if (manager.setLoggerLevel(level_name, level))
                set_level_ok.fetch_add(1, std::memory_order_relaxed);
            reader_ops.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // 重命名线程：独占两个名字，循环切换并校验注册表立即一致。
    threads.emplace_back([&, rename_logger]() {
        start.arrive_and_wait();
        std::string current = prefix + "ren_a";
        std::string other = prefix + "ren_b";
        for (size_t i = 0; i < iterations; ++i) {
            if (!manager.renameLogger(current, other)) {
                invalid.fetch_add(1, std::memory_order_relaxed);
            } else {
                auto found = manager.getLogger(other);
                if (!found || found.get() != rename_logger.get())
                    invalid.fetch_add(1, std::memory_order_relaxed);
                else
                    rename_ok.fetch_add(1, std::memory_order_relaxed);
                std::swap(current, other);
            }
            rename_ops.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // 同名并发注册：同一名字只保留先到者。
    for (size_t i = 0; i < dup_threads; ++i) {
        threads.emplace_back([&, i]() {
            start.arrive_and_wait();
            add_calls.fetch_add(1, std::memory_order_relaxed);
            if (i < dup_loggers.size())
                manager.addLogger(dup_loggers[i]);
        });
    }

    for (auto& thread : threads)
        thread.join();

    EXPECT_EQ(0u, invalid.load());
    EXPECT_EQ(2 * iterations, root_sink->calls.load());
    EXPECT_EQ(iterations, reader_ops.load());
    EXPECT_EQ(iterations, rename_ops.load());
    EXPECT_EQ(iterations, rename_ok.load());
    EXPECT_EQ(iterations, set_level_calls.load());
    EXPECT_EQ(iterations, set_level_ok.load());
    EXPECT_EQ(dup_threads, add_calls.load());

    auto final_root = manager.rootLogger();
    ASSERT_NE(nullptr, final_root);
    const std::string final_root_name = final_root->getLogger();
    EXPECT_TRUE(final_root_name == prefix + "root_a" ||
                final_root_name == prefix + "root_b");
    auto registered_root = manager.getLogger(final_root_name);
    ASSERT_NE(nullptr, registered_root);
    EXPECT_EQ(final_root.get(), registered_root.get());

    // iterations 为奇数时最终名字是 ren_b，偶数为 ren_a。
    const std::string final_rename_name =
        (iterations % 2 == 0) ? prefix + "ren_a" : prefix + "ren_b";
    const std::string old_rename_name =
        (iterations % 2 == 0) ? prefix + "ren_b" : prefix + "ren_a";
    auto renamed = manager.getLogger(final_rename_name);
    ASSERT_NE(nullptr, renamed);
    EXPECT_EQ(rename_logger.get(), renamed.get());
    EXPECT_FALSE(manager.hasLogger(old_rename_name));

    auto dup_winner = manager.getLogger(dup_name);
    ASSERT_NE(nullptr, dup_winner);
    int dup_matches = 0;
    for (const auto& candidate : dup_loggers) {
        if (candidate.get() == dup_winner.get())
            ++dup_matches;
    }
    EXPECT_EQ(1, dup_matches);
}
