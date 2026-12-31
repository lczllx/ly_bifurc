/*
M4 queue benchmark: current AsyncLooper double-buffer baseline vs an isolated
per-thread SPSC prototype.

Records are pre-built before the timed producer loop; the benchmark measures
submission/callback/queue behavior, not Logger formatting. Two realistic
consumer workloads are included: FileSink output and a deliberately slow
consumer that exercises backpressure. The SPSC prototype is benchmark-only and
lives in benchmarks/spsc_queue_prototype.hpp; no production header includes it.
*/
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <vector>

#include "log_system/looper.hpp"
#include "log_system/sink.hpp"
#include "spsc_queue_prototype.hpp"

namespace
{
    constexpr size_t kHeaderBytes = 16;

    inline uint64_t now_ns()
    {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    inline uint64_t thread_cpu_ns()
    {
        timespec ts{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
               static_cast<uint64_t>(ts.tv_nsec);
    }

    std::vector<int> available_cpus()
    {
        std::vector<int> cpus;
        cpu_set_t set;
        CPU_ZERO(&set);
        if (sched_getaffinity(0, sizeof(set), &set) != 0)
        {
            return cpus;
        }
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
        {
            if (CPU_ISSET(cpu, &set))
            {
                cpus.push_back(cpu);
            }
        }
        return cpus;
    }

    bool pin_current_thread(int cpu)
    {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
    }

    inline uint64_t read_submit_ts(std::string_view record)
    {
        uint64_t ts = 0;
        if (record.size() >= sizeof(ts))
        {
            std::memcpy(&ts, record.data(), sizeof(ts));
        }
        return ts;
    }

    enum class Workload
    {
        Minimal,
        Sink,
        Slow
    };

    struct ConsumerState
    {
        Workload workload{Workload::Minimal};
        lcz::FileSink *sink{nullptr};
        uint64_t delay_ns{0};
        bool latency{true};

        uint64_t consumed{0};
        uint64_t sink_errors{0};
        uint64_t sink_bytes{0};
        std::string first_sink_error;
        std::vector<uint64_t> e2e_samples;
        std::array<uint64_t, 16> e2e_max_by_producer{};
        std::array<uint64_t, 16> consumed_by_producer{};

        inline void busy_wait(uint64_t duration_ns)
        {
            const uint64_t begin = now_ns();
            while (now_ns() - begin < duration_ns)
            {
            }
        }

        inline void process(std::string_view record)
        {
            const uint64_t submit_ts = latency ? read_submit_ts(record) : 0;

            if (workload == Workload::Sink)
            {
                if (sink != nullptr)
                {
                    const lcz::SinkResult result = sink->log(record, record.size());
                    if (!result.ok())
                    {
                        if (sink_errors == 0)
                        {
                            first_sink_error = result.message;
                        }
                        ++sink_errors;
                    }
                    else
                    {
                        sink_bytes += record.size();
                    }
                }
                else
                {
                    ++sink_errors;
                }
            }
            else if (workload == Workload::Slow)
            {
                if (delay_ns > 0)
                {
                    busy_wait(delay_ns);
                }
            }

            ++consumed;
            const size_t producer_id =
                record.size() > kHeaderBytes
                    ? static_cast<size_t>(
                          static_cast<unsigned char>(record[kHeaderBytes]) - 'a') %
                          16
                    : 0;
            ++consumed_by_producer[producer_id];
            if (latency)
            {
                const uint64_t done = now_ns();
                const uint64_t sample = done >= submit_ts ? done - submit_ts : 0;
                e2e_samples.push_back(sample);
                if (sample > e2e_max_by_producer[producer_id])
                {
                    e2e_max_by_producer[producer_id] = sample;
                }
            }
        }
    };

    struct ProducerResult
    {
        uint64_t accepted{0};
        uint64_t rejected{0};
        uint64_t register_ns{0};
        uint64_t finish_ns{0};
        uint64_t push_loop_wall_ns{0};
        uint64_t push_loop_cpu_ns{0};
        uint64_t non_cpu_ns{0};
        uint64_t spsc_allocated_bytes{0};
        uint64_t spsc_slot_count{0};
        uint64_t spsc_slot_stride{0};
        uint64_t spsc_object_bytes{0};
        std::vector<uint64_t> latency_samples;
    };

    template <typename PushFn, typename SetupFn, typename FinishFn>
    void run_push_loop(size_t tid,
                       size_t record_size,
                       size_t records_per_producer,
                       bool latency,
                       std::atomic<size_t> &ready,
                       std::atomic<bool> &start,
                       ProducerResult &result,
                       PushFn &&push_fn,
                       SetupFn &&setup_fn,
                       FinishFn &&finish_fn)
    {
        std::string record(record_size, static_cast<char>('a' + (tid % 26)));
        if (latency)
        {
            result.latency_samples.reserve(records_per_producer);
        }

        setup_fn();
        ready.fetch_add(1, std::memory_order_release);
        while (!start.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }

        const uint64_t cpu_begin = thread_cpu_ns();
        const uint64_t wall_begin = now_ns();
        uint64_t seq = 0;
        for (size_t i = 0; i < records_per_producer; ++i)
        {
            uint64_t t0 = 0;
            if (latency)
            {
                t0 = now_ns();
                std::memcpy(record.data(), &t0, sizeof(t0));
                std::memcpy(record.data() + sizeof(t0), &seq, sizeof(seq));
            }

            const bool accepted = push_fn(record);

            if (latency)
            {
                const uint64_t t1 = now_ns();
                result.latency_samples.push_back(t1 >= t0 ? t1 - t0 : 0);
            }
            if (accepted)
            {
                ++result.accepted;
            }
            else
            {
                ++result.rejected;
            }
            ++seq;
        }
        const uint64_t wall_end = now_ns();
        const uint64_t cpu_end = thread_cpu_ns();

        result.push_loop_wall_ns = wall_end >= wall_begin ? wall_end - wall_begin : 0;
        result.push_loop_cpu_ns = cpu_end >= cpu_begin ? cpu_end - cpu_begin : 0;
        result.non_cpu_ns = result.push_loop_wall_ns > result.push_loop_cpu_ns
                                ? result.push_loop_wall_ns - result.push_loop_cpu_ns
                                : 0;

        finish_fn();
    }

    struct Options
    {
        std::string design{"baseline"};
        size_t producers{4};
        size_t record_size{512};
        size_t records_per_producer{100000};
        std::string workload{"minimal"};
        size_t capacity_bytes{8ULL * 1024 * 1024};
        size_t consumer_delay_us{20};
        bool latency{true};
        bool pin{true};
        std::string spsc_idle{"poll"};
        size_t spsc_idle_sleep_us{100};
        size_t spsc_quantum{32};
        std::string sink_path;
    };

    void print_usage(const char *argv0)
    {
        std::fprintf(
            stderr,
            "Usage: %s [--design baseline|spsc] [--producers N] [--record-size BYTES]\n"
            "          [--records N] [--workload minimal|sink|slow]\n"
            "          [--capacity-bytes BYTES] [--consumer-delay-us US]\n"
            "          [--latency 0|1] [--pin 0|1]\n"
            "          [--spsc-idle poll|sleep] [--spsc-idle-sleep-us US]\n"
            "          [--spsc-quantum N]\n"
            "          [--sink-path PATH]\n",
            argv0);
    }

    bool parse_size(const char *text, size_t &value)
    {
        char *end = nullptr;
        errno = 0;
        const unsigned long long parsed = std::strtoull(text, &end, 10);
        if (errno != 0 || end == text || *end != '\0')
        {
            return false;
        }
        value = static_cast<size_t>(parsed);
        return true;
    }

    bool parse_options(int argc, char **argv, Options &options)
    {
        for (int i = 1; i < argc; ++i)
        {
            const std::string arg = argv[i];
            auto need_value = [&](const char *name) -> const char * {
                if (i + 1 >= argc)
                {
                    std::fprintf(stderr, "missing value for %s\n", name);
                    return nullptr;
                }
                return argv[++i];
            };

            if (arg == "--design")
            {
                const char *v = need_value("--design");
                if (!v) return false;
                options.design = v;
            }
            else if (arg == "--producers")
            {
                const char *v = need_value("--producers");
                if (!v || !parse_size(v, options.producers)) return false;
            }
            else if (arg == "--record-size")
            {
                const char *v = need_value("--record-size");
                if (!v || !parse_size(v, options.record_size)) return false;
            }
            else if (arg == "--records")
            {
                const char *v = need_value("--records");
                if (!v || !parse_size(v, options.records_per_producer)) return false;
            }
            else if (arg == "--workload")
            {
                const char *v = need_value("--workload");
                if (!v) return false;
                options.workload = v;
            }
            else if (arg == "--capacity-bytes")
            {
                const char *v = need_value("--capacity-bytes");
                if (!v || !parse_size(v, options.capacity_bytes)) return false;
            }
            else if (arg == "--consumer-delay-us")
            {
                const char *v = need_value("--consumer-delay-us");
                if (!v || !parse_size(v, options.consumer_delay_us)) return false;
            }
            else if (arg == "--latency")
            {
                const char *v = need_value("--latency");
                if (!v) return false;
                size_t flag = 0;
                if (!parse_size(v, flag)) return false;
                options.latency = flag != 0;
            }
            else if (arg == "--pin")
            {
                const char *v = need_value("--pin");
                if (!v) return false;
                size_t flag = 0;
                if (!parse_size(v, flag)) return false;
                options.pin = flag != 0;
            }
            else if (arg == "--spsc-idle")
            {
                const char *v = need_value("--spsc-idle");
                if (!v) return false;
                options.spsc_idle = v;
            }
            else if (arg == "--spsc-idle-sleep-us")
            {
                const char *v = need_value("--spsc-idle-sleep-us");
                if (!v || !parse_size(v, options.spsc_idle_sleep_us)) return false;
            }
            else if (arg == "--spsc-quantum")
            {
                const char *v = need_value("--spsc-quantum");
                if (!v || !parse_size(v, options.spsc_quantum)) return false;
            }
            else if (arg == "--sink-path")
            {
                const char *v = need_value("--sink-path");
                if (!v) return false;
                options.sink_path = v;
            }
            else if (arg == "--help" || arg == "-h")
            {
                print_usage(argv[0]);
                std::exit(0);
            }
            else
            {
                std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
                return false;
            }
        }
        return true;
    }

    uint64_t percentile(const std::vector<uint64_t> &sorted, double p)
    {
        if (sorted.empty())
        {
            return 0;
        }
        size_t index = static_cast<size_t>(std::ceil((p / 100.0) *
                                                     static_cast<double>(sorted.size())));
        if (index > 0)
        {
            --index;
        }
        if (index >= sorted.size())
        {
            index = sorted.size() - 1;
        }
        return sorted[index];
    }

    void print_u64(const char *key, uint64_t value)
    {
        std::printf("%s=%llu\n", key, static_cast<unsigned long long>(value));
    }

    void print_double(const char *key, double value)
    {
        std::printf("%s=%.3f\n", key, value);
    }
}

int main(int argc, char **argv)
{
    Options options;
    if (!parse_options(argc, argv, options))
    {
        print_usage(argv[0]);
        return 2;
    }

    Workload workload;
    if (options.workload == "minimal")
    {
        workload = Workload::Minimal;
    }
    else if (options.workload == "sink")
    {
        workload = Workload::Sink;
    }
    else if (options.workload == "slow")
    {
        workload = Workload::Slow;
    }
    else
    {
        std::fprintf(stderr, "invalid workload: %s\n", options.workload.c_str());
        return 2;
    }

    const bool is_baseline = options.design == "baseline";
    const bool is_spsc = options.design == "spsc";
    if (!is_baseline && !is_spsc)
    {
        std::fprintf(stderr, "invalid design: %s\n", options.design.c_str());
        return 2;
    }
    if (options.producers == 0 || options.records_per_producer == 0)
    {
        std::fprintf(stderr, "producers and records must be positive\n");
        return 2;
    }
    if (options.record_size < kHeaderBytes)
    {
        std::fprintf(stderr, "record-size must be at least %zu bytes\n", kHeaderBytes);
        return 2;
    }
    if (is_spsc && options.producers > 16)
    {
        std::fprintf(stderr, "spsc prototype supports at most 16 producer queues\n");
        return 2;
    }
    if (options.spsc_idle != "poll" && options.spsc_idle != "sleep")
    {
        std::fprintf(stderr, "invalid spsc-idle: %s\n", options.spsc_idle.c_str());
        return 2;
    }
    if (options.spsc_idle_sleep_us == 0)
    {
        std::fprintf(stderr, "spsc-idle-sleep-us must be positive\n");
        return 2;
    }
    if (options.spsc_quantum == 0)
    {
        std::fprintf(stderr, "spsc-quantum must be positive\n");
        return 2;
    }

    const size_t baseline_buffer_bytes = options.capacity_bytes / 2;
    const size_t spsc_per_queue_bytes = options.capacity_bytes / options.producers;
    if (is_baseline && baseline_buffer_bytes < options.record_size)
    {
        std::fprintf(stderr, "capacity-bytes is too small for the baseline buffers\n");
        return 2;
    }
    if (is_spsc)
    {
        const size_t stride = ((4 + options.record_size) + 7) & ~size_t(7);
        if (spsc_per_queue_bytes / stride < 2)
        {
            std::fprintf(stderr, "capacity-bytes is too small for %zu SPSC queues\n",
                         options.producers);
            return 2;
        }
    }

    const uint64_t expected_records =
        static_cast<uint64_t>(options.producers) *
        static_cast<uint64_t>(options.records_per_producer);

    const std::vector<int> cpus =
        options.pin ? available_cpus() : std::vector<int>{};
    const bool affinity_active = options.pin && !cpus.empty();
    int consumer_cpu = -1;
    if (affinity_active)
    {
        // Pin the main thread first so both queue backends' consumer threads
        // inherit the consumer CPU; producers are pinned explicitly below.
        consumer_cpu = cpus.front();
        if (!pin_current_thread(consumer_cpu))
        {
            std::fprintf(stderr, "warning: failed to pin main/consumer thread\n");
        }
    }
    auto pin_producer = [&](size_t tid) {
        if (!affinity_active || cpus.size() <= 1)
        {
            return;
        }
        const size_t producer_cpu_index = 1 + (tid % (cpus.size() - 1));
        if (!pin_current_thread(cpus[producer_cpu_index]))
        {
            std::fprintf(stderr, "warning: failed to pin producer %zu\n", tid);
        }
    };

    ConsumerState consumer;
    consumer.workload = workload;
    consumer.delay_ns = static_cast<uint64_t>(options.consumer_delay_us) * 1000ULL;
    consumer.latency = options.latency;
    if (options.latency)
    {
        consumer.e2e_samples.reserve(static_cast<size_t>(expected_records));
    }

    std::unique_ptr<lcz::FileSink> sink;
    std::string sink_path;
    bool sink_flush_ok = true;
    if (workload == Workload::Sink)
    {
        sink_path = options.sink_path.empty()
                        ? "/tmp/lcz_queue_bench_sink_" + std::to_string(getpid()) + ".log"
                        : options.sink_path;
        std::error_code ec;
        std::filesystem::remove(sink_path, ec);
        sink = std::make_unique<lcz::FileSink>(sink_path);
        if (!sink->isOpen())
        {
            std::fprintf(stderr, "cannot open sink path %s: %s\n", sink_path.c_str(),
                         sink->openError().message.c_str());
            return 2;
        }
        consumer.sink = sink.get();
    }

    std::atomic<size_t> ready{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> producers;
    std::vector<ProducerResult> results(options.producers);

    uint64_t t_begin = 0;
    uint64_t t_submit = 0;
    uint64_t t_end = 0;
    uint64_t shutdown_drain_ns = 0;
    uint64_t consumer_cpu_ns = 0;
    uint64_t queue_reclaim_ns = 0;
    size_t reclaimed_queues = 0;

    if (is_baseline)
    {
        auto callback = [&](lcz::Buffer &buffer) {
            const uint64_t cpu_begin = thread_cpu_ns();
            if (buffer.record_count() != 0)
            {
                buffer.for_each_record(
                    [&](std::string_view record) { consumer.process(record); });
            }
            else if (buffer.abletoreadlen() != 0)
            {
                consumer.process(buffer.begin());
            }
            consumer_cpu_ns += thread_cpu_ns() - cpu_begin;
        };

        lcz::AsyncLooper looper(callback, lcz::AsyncType::ASYNC_SAFE,
                                baseline_buffer_bytes);

        producers.reserve(options.producers);
        for (size_t tid = 0; tid < options.producers; ++tid)
        {
            producers.emplace_back([&, tid]() {
                pin_producer(tid);
                run_push_loop(
                    tid, options.record_size, options.records_per_producer,
                    options.latency, ready, start, results[tid],
                    [&](std::string_view record) {
                        return looper.push(record) == lcz::PushResult::Accepted;
                    },
                    []() {},
                    []() {});
            });
        }

        while (ready.load(std::memory_order_acquire) < options.producers)
        {
            std::this_thread::yield();
        }
        t_begin = now_ns();
        start.store(true, std::memory_order_release);
        for (auto &thread : producers)
        {
            thread.join();
        }
        t_submit = now_ns();

        const uint64_t drain_begin = now_ns();
        looper.stop();
        const uint64_t drain_end = now_ns();
        shutdown_drain_ns = drain_end - drain_begin;
        t_end = drain_end;
    }
    else
    {
        auto spsc_consumer = [&](std::string_view record) {
            consumer.process(record);
        };
        using QueueSet = lcz_bench::SpscQueueSet<decltype(spsc_consumer)>;
        using Handle = QueueSet::ProducerHandle;

        QueueSet queues(options.record_size, spsc_per_queue_bytes, spsc_consumer,
                        options.spsc_idle == "sleep",
                        static_cast<uint64_t>(options.spsc_idle_sleep_us),
                        options.spsc_quantum);

        producers.reserve(options.producers);
        for (size_t tid = 0; tid < options.producers; ++tid)
        {
            producers.emplace_back([&, tid]() {
                pin_producer(tid);
                std::unique_ptr<Handle> handle;
                run_push_loop(
                    tid, options.record_size, options.records_per_producer,
                    options.latency, ready, start, results[tid],
                    [&](std::string_view record) {
                        return handle->push(record) ==
                               lcz_bench::SpscRingQueue::PushStatus::Accepted;
                    },
                    [&]() {
                        const uint64_t reg_begin = now_ns();
                        handle = std::make_unique<Handle>(queues.register_producer());
                        results[tid].register_ns = now_ns() - reg_begin;
                        const auto *q = handle->queue();
                        results[tid].spsc_allocated_bytes = q->allocated_bytes();
                        results[tid].spsc_slot_count = q->slot_count();
                        results[tid].spsc_slot_stride = q->slot_stride();
                        results[tid].spsc_object_bytes = sizeof(lcz_bench::SpscRingQueue);
                    },
                    [&]() {
                        const uint64_t finish_begin = now_ns();
                        handle->finish();
                        results[tid].finish_ns = now_ns() - finish_begin;
                    });
            });
        }

        while (ready.load(std::memory_order_acquire) < options.producers)
        {
            std::this_thread::yield();
        }
        queues.start();
        t_begin = now_ns();
        start.store(true, std::memory_order_release);
        for (auto &thread : producers)
        {
            thread.join();
        }
        t_submit = now_ns();

        const uint64_t drain_begin = now_ns();
        queues.drain_and_stop();
        const uint64_t drain_end = now_ns();
        shutdown_drain_ns = drain_end - drain_begin;
        t_end = drain_end;

        consumer_cpu_ns = queues.consumer_cpu_ns();
        queue_reclaim_ns = queues.queue_reclaim_ns();
        reclaimed_queues = queues.reclaimed_queues();
    }

    if (sink)
    {
        const lcz::SinkResult flush_result = sink->flush();
        sink_flush_ok = flush_result.ok();
        if (!sink_flush_ok)
        {
            ++consumer.sink_errors;
        }
        sink.reset();
        std::error_code ec;
        std::filesystem::remove(sink_path, ec);
    }

    uint64_t accepted = 0;
    uint64_t rejected = 0;
    uint64_t register_sum_ns = 0;
    uint64_t register_max_ns = 0;
    uint64_t finish_sum_ns = 0;
    uint64_t producer_wall_sum_ns = 0;
    uint64_t producer_cpu_sum_ns = 0;
    uint64_t producer_blocked_sum_ns = 0;
    uint64_t spsc_allocated_sum = 0;
    uint64_t spsc_object_sum = 0;
    uint64_t spsc_slot_count = 0;
    uint64_t spsc_slot_stride = 0;
    std::vector<uint64_t> producer_samples;

    if (options.latency)
    {
        size_t total_samples = 0;
        for (const auto &r : results)
        {
            total_samples += r.latency_samples.size();
        }
        producer_samples.reserve(total_samples);
    }

    for (const auto &r : results)
    {
        accepted += r.accepted;
        rejected += r.rejected;
        register_sum_ns += r.register_ns;
        register_max_ns = std::max(register_max_ns, r.register_ns);
        finish_sum_ns += r.finish_ns;
        producer_wall_sum_ns += r.push_loop_wall_ns;
        producer_cpu_sum_ns += r.push_loop_cpu_ns;
        producer_blocked_sum_ns += r.non_cpu_ns;
        if (is_spsc)
        {
            spsc_allocated_sum += r.spsc_allocated_bytes;
            spsc_object_sum += r.spsc_object_bytes;
            spsc_slot_count = r.spsc_slot_count;
            spsc_slot_stride = r.spsc_slot_stride;
        }
        if (options.latency)
        {
            producer_samples.insert(producer_samples.end(),
                                    r.latency_samples.begin(),
                                    r.latency_samples.end());
        }
    }

    std::sort(producer_samples.begin(), producer_samples.end());
    std::sort(consumer.e2e_samples.begin(), consumer.e2e_samples.end());

    const bool validation_pass =
        accepted == expected_records &&
        rejected == 0 &&
        consumer.consumed == accepted &&
        consumer.sink_errors == 0 &&
        sink_flush_ok;

    const uint64_t total_wall_ns = t_end >= t_begin ? t_end - t_begin : 0;
    const uint64_t producer_phase_ns = t_submit >= t_begin ? t_submit - t_begin : 0;
    const double total_seconds =
        total_wall_ns > 0 ? static_cast<double>(total_wall_ns) / 1e9 : 0.0;
    const double producer_phase_seconds =
        producer_phase_ns > 0 ? static_cast<double>(producer_phase_ns) / 1e9 : 0.0;
    const double throughput = total_seconds > 0
                                  ? static_cast<double>(consumer.consumed) / total_seconds
                                  : 0.0;
    const double producer_phase_throughput =
        producer_phase_seconds > 0
            ? static_cast<double>(accepted) / producer_phase_seconds
            : 0.0;
    const double throughput_mib =
        total_seconds > 0
            ? static_cast<double>(consumer.consumed) *
                  static_cast<double>(options.record_size) /
                  (1024.0 * 1024.0) / total_seconds
            : 0.0;
    const double blocked_pct =
        producer_wall_sum_ns > 0
            ? static_cast<double>(producer_blocked_sum_ns) /
                  static_cast<double>(producer_wall_sum_ns) * 100.0
            : 0.0;
    const double consumer_cpu_util =
        total_wall_ns > 0
            ? static_cast<double>(consumer_cpu_ns) /
                  static_cast<double>(total_wall_ns) * 100.0
            : 0.0;

    std::printf("validation=%s\n", validation_pass ? "PASS" : "FAIL");
    std::printf("design=%s\n", options.design.c_str());
    std::printf("workload=%s\n", options.workload.c_str());
    print_u64("producers", options.producers);
    print_u64("record_size", options.record_size);
    print_u64("records_per_producer", options.records_per_producer);
    print_u64("expected_records", expected_records);
    print_u64("accepted_records", accepted);
    print_u64("rejected_records", rejected);
    print_u64("consumed_records", consumer.consumed);
    print_u64("latency_enabled", options.latency ? 1 : 0);
    print_u64("producer_samples", producer_samples.size());
    print_u64("e2e_samples", consumer.e2e_samples.size());
    print_u64("total_capacity_budget_bytes", options.capacity_bytes);
    print_u64("baseline_buffer_capacity_bytes",
              is_baseline ? baseline_buffer_bytes : 0);
    print_u64("baseline_total_buffer_capacity_bytes",
              is_baseline ? 2 * baseline_buffer_bytes : 0);
    print_u64("baseline_initial_buffer_capacity_bytes",
              is_baseline
                  ? 2 * std::min(lcz::DEFAULT_BUFFER_SIZE, baseline_buffer_bytes)
                  : 0);
    print_u64("spsc_per_queue_capacity_bytes",
              is_spsc ? spsc_per_queue_bytes : 0);
    print_u64("spsc_allocated_storage_bytes", spsc_allocated_sum);
    print_u64("spsc_object_overhead_bytes", spsc_object_sum);
    print_u64("spsc_slot_count_per_queue", spsc_slot_count);
    print_u64("spsc_slot_stride_bytes", spsc_slot_stride);
    print_u64("queue_capacity_total_bytes",
              is_baseline ? 2 * baseline_buffer_bytes : spsc_allocated_sum);
    print_u64("queue_capacity_per_producer_bytes",
              is_baseline ? baseline_buffer_bytes : spsc_per_queue_bytes);
    print_u64("producer_register_sum_us", register_sum_ns / 1000ULL);
    print_u64("producer_register_max_us", register_max_ns / 1000ULL);
    print_u64("producer_finish_sum_us", finish_sum_ns / 1000ULL);
    print_u64("queue_reclaim_sum_us", queue_reclaim_ns / 1000ULL);
    print_u64("reclaimed_queues", reclaimed_queues);
    print_double("producer_phase_ms",
                 static_cast<double>(producer_phase_ns) / 1e6);
    print_double("producer_wall_sum_ms",
                 static_cast<double>(producer_wall_sum_ns) / 1e6);
    print_double("producer_cpu_sum_ms",
                 static_cast<double>(producer_cpu_sum_ns) / 1e6);
    print_double("producer_blocked_ms",
                 static_cast<double>(producer_blocked_sum_ns) / 1e6);
    print_double("producer_blocked_pct", blocked_pct);
    print_double("shutdown_drain_ms",
                 static_cast<double>(shutdown_drain_ns) / 1e6);
    print_double("total_wall_ms", static_cast<double>(total_wall_ns) / 1e6);
    print_double("throughput_records_per_sec", throughput);
    print_double("throughput_mib_per_sec", throughput_mib);
    print_double("producer_phase_throughput_records_per_sec",
                 producer_phase_throughput);
    print_u64("producer_p50_ns", percentile(producer_samples, 50.0));
    print_u64("producer_p95_ns", percentile(producer_samples, 95.0));
    print_u64("producer_p99_ns", percentile(producer_samples, 99.0));
    print_u64("producer_p999_ns", percentile(producer_samples, 99.9));
    print_u64("producer_max_ns",
              producer_samples.empty() ? 0 : producer_samples.back());
    print_u64("e2e_p50_ns", percentile(consumer.e2e_samples, 50.0));
    print_u64("e2e_p95_ns", percentile(consumer.e2e_samples, 95.0));
    print_u64("e2e_p99_ns", percentile(consumer.e2e_samples, 99.0));
    print_u64("e2e_p999_ns", percentile(consumer.e2e_samples, 99.9));
    print_u64("e2e_max_ns",
              consumer.e2e_samples.empty() ? 0 : consumer.e2e_samples.back());
    print_double("consumer_cpu_ms", static_cast<double>(consumer_cpu_ns) / 1e6);
    print_double("consumer_cpu_utilization_pct", consumer_cpu_util);
    print_u64("affinity_pinned", affinity_active ? 1 : 0);
    print_u64("available_cpus", cpus.size());
    if (affinity_active)
    {
        print_u64("consumer_cpu", static_cast<uint64_t>(consumer_cpu));
    }
    uint64_t fairness_max_e2e = 0;
    uint64_t fairness_min_max_e2e = UINT64_MAX;
    uint64_t consumed_min = UINT64_MAX;
    uint64_t consumed_max = 0;
    for (size_t tid = 0; tid < options.producers; ++tid)
    {
        fairness_max_e2e = std::max(fairness_max_e2e,
                                    consumer.e2e_max_by_producer[tid]);
        fairness_min_max_e2e =
            std::min(fairness_min_max_e2e,
                     consumer.e2e_max_by_producer[tid]);
        consumed_min = std::min(consumed_min,
                                consumer.consumed_by_producer[tid]);
        consumed_max = std::max(consumed_max,
                                consumer.consumed_by_producer[tid]);
    }
    std::printf("spsc_idle=%s\n", options.spsc_idle.c_str());
    print_u64("spsc_idle_sleep_us", options.spsc_idle_sleep_us);
    print_u64("spsc_quantum", options.spsc_quantum);
    print_u64("consumer_max_e2e_spread_ns",
              fairness_max_e2e >= fairness_min_max_e2e
                  ? fairness_max_e2e - fairness_min_max_e2e
                  : 0);
    print_u64("consumer_consumed_min_per_producer",
              consumed_min == UINT64_MAX ? 0 : consumed_min);
    print_u64("consumer_consumed_max_per_producer", consumed_max);
    print_u64("sink_errors", consumer.sink_errors);
    print_u64("sink_flush_ok", sink_flush_ok ? 1 : 0);
    if (!consumer.first_sink_error.empty())
    {
        std::printf("first_sink_error=%s\n", consumer.first_sink_error.c_str());
    }
    std::printf("compiler_version=%s\n", __VERSION__);
    print_u64("hardware_threads",
              static_cast<uint64_t>(std::thread::hardware_concurrency()));

    return validation_pass ? 0 : 2;
}
