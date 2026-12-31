/*
Google Benchmark stage benchmarks for lcz_log_system.

This suite covers the frontend/queue stages separately:
  - level filtering (shouldLog check and filtered message path)
  - message formatting (reused buffer and freshly allocated string)
  - Logmsg construction
  - queue submission (producer side AsyncLooper::push)
  - end-to-end logging (sync full path and async round-trip)

Queue throughput/tail latency, backpressure, memory/capacity and shutdown drain
are measured by the existing lcz_bench_queue tool (bench_queue.cc). Google
Benchmark reports aggregate time/throughput and optional allocation counters;
use lcz_bench_queue when p50/p95/p99 or producer-vs-end-to-end distributions
are needed.
*/
#include <benchmark/benchmark.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "log_system/lcz_log.h"

// Allocation counters are only active inside a tracked benchmark operation;
// all other allocations (Google Benchmark internals, setup, GoogleTest, etc.)
// bypass the counters. The replacement allocator simply forwards to malloc/free.
namespace {
thread_local bool g_track_allocations = false;
thread_local uint64_t g_tracked_alloc_calls = 0;
thread_local uint64_t g_tracked_alloc_bytes = 0;

struct AllocStats
{
    uint64_t calls{0};
    uint64_t bytes{0};
};

class AllocScope
{
public:
    AllocScope()
    {
        g_tracked_alloc_calls = 0;
        g_tracked_alloc_bytes = 0;
        g_track_allocations = true;
    }

    ~AllocScope() { g_track_allocations = false; }

    AllocScope(const AllocScope&) = delete;
    AllocScope& operator=(const AllocScope&) = delete;

    AllocStats finish()
    {
        g_track_allocations = false;
        return {g_tracked_alloc_calls, g_tracked_alloc_bytes};
    }
};
}  // namespace

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void* operator new(std::size_t size)
{
    if (g_track_allocations) {
        ++g_tracked_alloc_calls;
        g_tracked_alloc_bytes += size;
    }
    void* ptr = std::malloc(size == 0 ? 1 : size);
    if (ptr == nullptr)
        throw std::bad_alloc();
    return ptr;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void operator delete(void* ptr) noexcept
{
    std::free(ptr);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void operator delete[](void* ptr) noexcept
{
    std::free(ptr);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void operator delete(void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void operator delete[](void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

namespace {

using lcz::LogLevel;

void report_allocations(benchmark::State& state, const AllocStats& stats)
{
    const double iterations = static_cast<double>(state.iterations());
    state.counters["alloc_calls_per_op"] = static_cast<double>(stats.calls) / iterations;
    state.counters["alloc_bytes_per_op"] = static_cast<double>(stats.bytes) / iterations;
}

class NullSink : public lcz::LogSink
{
public:
    lcz::SinkResult log(std::string_view, size_t) override
    {
        return lcz::SinkResult::success();
    }
};

class CountingSink : public lcz::LogSink
{
public:
    lcz::SinkResult log(std::string_view data, size_t len) override
    {
        if (len > data.size())
            return lcz::SinkResult::failure(lcz::SinkErrorCode::InvalidArgument,
                                            "invalid counting sink length");
        calls.fetch_add(1, std::memory_order_release);
        return lcz::SinkResult::success();
    }

    std::atomic<uint64_t> calls{0};
};

constexpr size_t kPayloadBytes = 64;

std::string make_payload()
{
    return std::string(kPayloadBytes, 'x');
}

}  // namespace

// -----------------------------------------------------------------------------
// Level filtering
// -----------------------------------------------------------------------------

static void BM_LevelFiltering_ShouldLog(benchmark::State& state)
{
    auto sink = std::make_shared<NullSink>();
    lcz::SyncLogger logger("bench_filter", std::make_shared<lcz::Formatter>("%m"),
                           LogLevel::value::INFO, {sink});

    const LogLevel::value level = static_cast<LogLevel::value>(state.range(0));
    for (auto _ : state) {
        bool enabled = logger.shouldLog(level);
        benchmark::DoNotOptimize(enabled);
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_LevelFiltering_ShouldLog)
    ->ArgName("level")
    ->Arg(static_cast<int64_t>(LogLevel::value::DEBUG))
    ->Arg(static_cast<int64_t>(LogLevel::value::INFO))
    ->Arg(static_cast<int64_t>(LogLevel::value::ERROR))
    ->Name("LevelFiltering/ShouldLog");

static void BM_LevelFiltering_FilteredMessage(benchmark::State& state)
{
    auto sink = std::make_shared<NullSink>();
    lcz::SyncLogger logger("bench_filtered_message",
                           std::make_shared<lcz::Formatter>("%m"),
                           LogLevel::value::INFO, {sink});
    const std::string payload = make_payload();
    AllocScope alloc;
    for (auto _ : state) {
        // DEBUG < INFO: filtering returns before encoding/formatting/sink call.
        logger.log(LogLevel::value::DEBUG, "payload={} size={}", payload, payload.size());
    }
    const AllocStats stats = alloc.finish();
    state.SetItemsProcessed(state.iterations());
    report_allocations(state, stats);
}
BENCHMARK(BM_LevelFiltering_FilteredMessage)
    ->Name("LevelFiltering/FilteredMessage");

// -----------------------------------------------------------------------------
// Message formatting
// -----------------------------------------------------------------------------

class FormattingFixture : public benchmark::Fixture
{
public:
    void SetUp(const benchmark::State&) override
    {
        formatter = std::make_shared<lcz::Formatter>();
        msg = std::make_unique<lcz::Logmsg>(
            LogLevel::value::INFO,
            "bench_stages.cc",
            42,
            "bench_logger",
            make_payload());
    }

    std::shared_ptr<lcz::Formatter> formatter;
    std::unique_ptr<lcz::Logmsg> msg;
};

BENCHMARK_DEFINE_F(FormattingFixture, ReuseBuffer)(benchmark::State& state)
{
    std::string out;
    out.reserve(512);
    AllocScope alloc;
    for (auto _ : state) {
        out.clear();
        formatter->formatTo(out, *msg);
        benchmark::DoNotOptimize(out.size());
    }
    const AllocStats stats = alloc.finish();
    state.SetItemsProcessed(state.iterations());
    state.SetBytesProcessed(state.iterations() *
                            static_cast<int64_t>(out.size()));
    report_allocations(state, stats);
}
BENCHMARK_REGISTER_F(FormattingFixture, ReuseBuffer)
    ->Name("MessageFormatting/ReuseBuffer");

BENCHMARK_DEFINE_F(FormattingFixture, FreshString)(benchmark::State& state)
{
    AllocScope alloc;
    for (auto _ : state) {
        std::string out = formatter->format(*msg);
        benchmark::DoNotOptimize(out);
    }
    const AllocStats stats = alloc.finish();
    state.SetItemsProcessed(state.iterations());
    report_allocations(state, stats);
}
BENCHMARK_REGISTER_F(FormattingFixture, FreshString)
    ->Name("MessageFormatting/FreshString");

// -----------------------------------------------------------------------------
// Logmsg construction
// -----------------------------------------------------------------------------

static void BM_LogmsgConstruction(benchmark::State& state)
{
    const std::string logger_name = "bench_logger";
    const std::string payload = make_payload();
    AllocScope alloc;
    for (auto _ : state) {
        lcz::Logmsg msg(LogLevel::value::INFO, "bench_stages.cc", 42,
                        logger_name, payload);
        benchmark::DoNotOptimize(msg._payload.size());
    }
    const AllocStats stats = alloc.finish();
    state.SetItemsProcessed(state.iterations());
    report_allocations(state, stats);
}
BENCHMARK(BM_LogmsgConstruction)->Name("LogmsgConstruction");

// -----------------------------------------------------------------------------
// Queue submission (producer side)
// -----------------------------------------------------------------------------

class QueueSubmissionFixture : public benchmark::Fixture
{
public:
    void SetUp(const benchmark::State&) override
    {
        consumed.store(0, std::memory_order_relaxed);
        record.assign(kPayloadBytes, 'q');
        looper = std::make_unique<lcz::AsyncLooper>(
            [this](lcz::Buffer& buf) {
                buf.for_each_record([this](std::string_view) {
                    consumed.fetch_add(1, std::memory_order_relaxed);
                });
            },
            lcz::AsyncType::ASYNC_SAFE);
    }

    void TearDown(const benchmark::State&) override
    {
        if (looper)
            looper->stop();
    }

    std::unique_ptr<lcz::AsyncLooper> looper;
    std::string record;
    std::atomic<uint64_t> consumed{0};
};

BENCHMARK_DEFINE_F(QueueSubmissionFixture, SubmitProducerSide)(benchmark::State& state)
{
    uint64_t accepted = 0;
    uint64_t rejected = 0;
    AllocScope alloc;
    for (auto _ : state) {
        lcz::PushResult result = looper->push(record);
        if (result == lcz::PushResult::Accepted)
            ++accepted;
        else
            ++rejected;
        benchmark::DoNotOptimize(result);
    }
    const AllocStats stats = alloc.finish();
    state.SetItemsProcessed(static_cast<int64_t>(accepted));
    state.SetBytesProcessed(static_cast<int64_t>(accepted * record.size()));
    state.counters["accepted"] = static_cast<double>(accepted);
    state.counters["rejected"] = static_cast<double>(rejected);
    state.counters["accepted_per_sec"] =
        benchmark::Counter(static_cast<double>(accepted), benchmark::Counter::kIsRate);
    report_allocations(state, stats);
}
BENCHMARK_REGISTER_F(QueueSubmissionFixture, SubmitProducerSide)
    ->Name("QueueSubmission/ProducerSide");

static void BM_QueueSubmission_AsyncLoggerProducer(benchmark::State& state)
{
    auto sink = std::make_shared<NullSink>();
    auto logger = std::make_shared<lcz::AsyncLogger>(
        "bench_async_producer",
        std::make_shared<lcz::Formatter>("%m"),
        LogLevel::value::INFO,
        std::vector<lcz::LogSink::ptr>{sink},
        lcz::AsyncType::ASYNC_SAFE);
    const std::string payload = make_payload();
    AllocScope alloc;
    for (auto _ : state) {
        logger->log(LogLevel::value::INFO, "{}", payload);
    }
    const AllocStats stats = alloc.finish();
    logger.reset();  // stop/drain outside the measured loop
    state.SetItemsProcessed(state.iterations());
    report_allocations(state, stats);
}
BENCHMARK(BM_QueueSubmission_AsyncLoggerProducer)
    ->Name("QueueSubmission/AsyncLoggerProducer");

// -----------------------------------------------------------------------------
// End-to-end logging
// -----------------------------------------------------------------------------

class SyncEndToEndFixture : public benchmark::Fixture
{
public:
    void SetUp(const benchmark::State&) override
    {
        sink = std::make_shared<NullSink>();
        logger = std::make_shared<lcz::SyncLogger>(
            "bench_sync_e2e",
            std::make_shared<lcz::Formatter>("%m"),
            LogLevel::value::INFO,
            std::vector<lcz::LogSink::ptr>{sink});
        payload = make_payload();
    }

    std::shared_ptr<lcz::LogSink> sink;
    std::shared_ptr<lcz::Logger> logger;
    std::string payload;
};

BENCHMARK_DEFINE_F(SyncEndToEndFixture, SyncLogging)(benchmark::State& state)
{
    AllocScope alloc;
    for (auto _ : state) {
        logger->log(LogLevel::value::INFO, "{}", payload);
    }
    const AllocStats stats = alloc.finish();
    state.SetItemsProcessed(state.iterations());
    report_allocations(state, stats);
}
BENCHMARK_REGISTER_F(SyncEndToEndFixture, SyncLogging)
    ->Name("EndToEndLogging/SyncLogger");

class AsyncRoundTripFixture : public benchmark::Fixture
{
public:
    void SetUp(const benchmark::State&) override
    {
        sink = std::make_shared<CountingSink>();
        logger = std::make_shared<lcz::AsyncLogger>(
            "bench_async_roundtrip",
            std::make_shared<lcz::Formatter>("%m"),
            LogLevel::value::INFO,
            std::vector<lcz::LogSink::ptr>{sink},
            lcz::AsyncType::ASYNC_SAFE);
        payload = make_payload();
    }

    std::shared_ptr<CountingSink> sink;
    std::shared_ptr<lcz::Logger> logger;
    std::string payload;
};

BENCHMARK_DEFINE_F(AsyncRoundTripFixture, RoundTrip)(benchmark::State& state)
{
    uint64_t submitted = 0;
    const uint64_t baseline = sink->calls.load(std::memory_order_acquire);
    for (auto _ : state) {
        logger->log(LogLevel::value::INFO, "{}", payload);
        ++submitted;
        const uint64_t target = baseline + submitted;
        while (sink->calls.load(std::memory_order_acquire) < target)
            std::this_thread::yield();
    }
    state.SetItemsProcessed(static_cast<int64_t>(submitted));
    state.counters["delivered"] =
        static_cast<double>(sink->calls.load(std::memory_order_acquire) - baseline);
}
BENCHMARK_REGISTER_F(AsyncRoundTripFixture, RoundTrip)
    ->Name("EndToEndLogging/AsyncLoggerRoundTrip");
