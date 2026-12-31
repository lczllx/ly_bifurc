/*
Benchmark-only per-thread SPSC queue prototype.

This header is intentionally isolated under benchmarks/ and is not installed or
included by the public log_system headers. One SpscRingQueue has exactly one
producer thread and one consumer thread. SpscQueueSet gives every producer its
own queue, owns queues while records are in flight, and lets a single consumer
thread round-robin across registered queues.
*/
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace lcz_bench
{
    inline uint64_t prototype_thread_cpu_ns()
    {
        timespec ts{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
               static_cast<uint64_t>(ts.tv_nsec);
    }

    // Single-producer/single-consumer bounded slot ring.
    // The producer owns _tail and _tail_index; the consumer owns _head and
    // _head_index. Each slot stores a 4-byte record length followed by bytes;
    // the record bytes stay contiguous so the consumer callback receives a
    // zero-copy string_view just like the double-buffer baseline does.
    class alignas(64) SpscRingQueue
    {
    public:
        static constexpr size_t kHeaderBytes = sizeof(uint32_t);

        enum class PushStatus
        {
            Accepted,
            RejectedTooLarge
        };

        SpscRingQueue(size_t max_record_size, size_t capacity_bytes)
            : _max_record_size(max_record_size),
              _slot_stride(align_up(kHeaderBytes + max_record_size)),
              _slot_count(capacity_bytes / _slot_stride)
        {
            if (max_record_size > 0xFFFFFFFFULL - kHeaderBytes)
            {
                throw std::invalid_argument("SpscRingQueue: max_record_size too large");
            }
            if (_slot_count < 2)
            {
                throw std::invalid_argument("SpscRingQueue: capacity too small for two slots");
            }
            const size_t total = _slot_count * _slot_stride;
            _storage.reset(new unsigned char[total]);
        }

        SpscRingQueue(const SpscRingQueue &) = delete;
        SpscRingQueue &operator=(const SpscRingQueue &) = delete;

        PushStatus push(std::string_view record)
        {
            if (record.size() > _max_record_size)
            {
                return PushStatus::RejectedTooLarge;
            }

            const uint64_t tail = _tail.load(std::memory_order_relaxed);
            const uint64_t head = _head.load(std::memory_order_acquire);
            if (tail - head >= _slot_count)
            {
                wait_for_space(tail);
            }

            unsigned char *slot = slot_ptr(_tail_index);
            const uint32_t len = static_cast<uint32_t>(record.size());
            std::memcpy(slot, &len, sizeof(len));
            if (len > 0)
            {
                std::memcpy(slot + kHeaderBytes, record.data(), len);
            }

            ++_tail_index;
            if (_tail_index == _slot_count)
            {
                _tail_index = 0;
            }
            _tail.store(tail + 1, std::memory_order_release);
            return PushStatus::Accepted;
        }

        template <typename Fn>
        size_t consume_batch(size_t max_records, Fn &&fn)
        {
            const uint64_t head = _head.load(std::memory_order_relaxed);
            const uint64_t tail = _tail.load(std::memory_order_acquire);
            const uint64_t available = tail > head ? tail - head : 0;
            size_t count = available < max_records
                               ? static_cast<size_t>(available)
                               : max_records;
            uint64_t next_head = head;

            for (size_t i = 0; i < count; ++i)
            {
                unsigned char *slot = slot_ptr(_head_index);
                uint32_t len = 0;
                std::memcpy(&len, slot, sizeof(len));
                fn(std::string_view(reinterpret_cast<const char *>(slot + kHeaderBytes), len));
                ++_head_index;
                if (_head_index == _slot_count)
                {
                    _head_index = 0;
                }
                ++next_head;
            }

            if (count > 0)
            {
                _head.store(next_head, std::memory_order_release);
                // The waiting flag is checked under the same mutex the
                // producer uses while arming its wait, so a batch that frees
                // space cannot miss a producer that is about to sleep.
                std::lock_guard<std::mutex> lock(_space_mutex);
                if (_producer_waiting.load(std::memory_order_relaxed))
                {
                    _space_cv.notify_all();
                }
            }
            return count;
        }

        bool empty() const
        {
            return _head.load(std::memory_order_acquire) ==
                   _tail.load(std::memory_order_acquire);
        }

        void mark_done()
        {
            _done.store(true, std::memory_order_release);
        }

        bool done() const
        {
            return _done.load(std::memory_order_acquire);
        }

        size_t max_record_size() const { return _max_record_size; }
        size_t slot_stride() const { return _slot_stride; }
        size_t slot_count() const { return _slot_count; }
        size_t allocated_bytes() const { return _slot_count * _slot_stride; }

    private:
        static size_t align_up(size_t n)
        {
            constexpr size_t alignment = 8;
            return (n + alignment - 1) & ~(alignment - 1);
        }

        unsigned char *slot_ptr(size_t index)
        {
            return _storage.get() + index * _slot_stride;
        }

        void wait_for_space(uint64_t tail)
        {
            std::unique_lock<std::mutex> lock(_space_mutex);
            auto has_space = [this, tail]() {
                return (tail - _head.load(std::memory_order_acquire)) < _slot_count;
            };
            if (has_space())
            {
                return;
            }
            _producer_waiting.store(true, std::memory_order_relaxed);
            // A bounded timeout is a liveness backstop; the consumer notifies
            // under the same mutex after publishing freed slots.
            while (!has_space())
            {
                _space_cv.wait_for(lock, std::chrono::milliseconds(1));
            }
            _producer_waiting.store(false, std::memory_order_relaxed);
        }

        const size_t _max_record_size;
        const size_t _slot_stride;
        const size_t _slot_count;
        std::unique_ptr<unsigned char[]> _storage;

        alignas(64) std::atomic<uint64_t> _head{0};
        alignas(64) std::atomic<uint64_t> _tail{0};
        alignas(64) std::atomic<bool> _done{false};
        alignas(64) std::atomic<bool> _producer_waiting{false};

        // Written only by the owning side of each index (no atomic needed).
        size_t _head_index{0};
        size_t _tail_index{0};

        std::mutex _space_mutex;
        std::condition_variable _space_cv;
    };

    // Registry/lifecycle harness for per-thread SPSC queues. The set owns every
    // registered queue until the consumer has observed producer completion and
    // drained the queue, so a producer thread can exit without destroying
    // storage the consumer is still reading.
    template <typename Consumer>
    class SpscQueueSet
    {
    public:
        static constexpr size_t kMaxQueues = 16;

        class ProducerHandle
        {
        public:
            ProducerHandle() = default;
            ProducerHandle(ProducerHandle &&other) noexcept
                : _queue(other._queue)
            {
                other._queue = nullptr;
            }
            ProducerHandle &operator=(ProducerHandle &&other) noexcept
            {
                if (this != &other)
                {
                    finish();
                    _queue = other._queue;
                    other._queue = nullptr;
                }
                return *this;
            }
            ProducerHandle(const ProducerHandle &) = delete;
            ProducerHandle &operator=(const ProducerHandle &) = delete;

            ~ProducerHandle()
            {
                finish();
            }

            SpscRingQueue::PushStatus push(std::string_view record)
            {
                return _queue ? _queue->push(record)
                              : SpscRingQueue::PushStatus::RejectedTooLarge;
            }

            SpscRingQueue *queue() const { return _queue; }

            void finish()
            {
                if (_queue)
                {
                    _queue->mark_done();
                    _queue = nullptr;
                }
            }

        private:
            friend class SpscQueueSet;
            explicit ProducerHandle(SpscRingQueue *queue)
                : _queue(queue)
            {
            }

            SpscRingQueue *_queue{nullptr};
        };

        SpscQueueSet(size_t max_record_size,
                     size_t per_queue_capacity_bytes,
                     Consumer consumer,
                     bool idle_sleep = false,
                     uint64_t idle_sleep_us = 100,
                     size_t quantum = 32)
            : _max_record_size(max_record_size),
              _per_queue_capacity_bytes(per_queue_capacity_bytes),
              _consumer(std::move(consumer)),
              _idle_sleep(idle_sleep),
              _idle_sleep_us(idle_sleep_us),
              _quantum(quantum == 0 ? 1 : quantum)
        {
        }

        SpscQueueSet(const SpscQueueSet &) = delete;
        SpscQueueSet &operator=(const SpscQueueSet &) = delete;

        ~SpscQueueSet()
        {
            drain_and_stop();
            // Normal operation reclaims every queue in the consumer loop.
            // Clean up leftovers if construction/startup failed early.
            for (auto &slot : _slots)
            {
                SpscRingQueue *q = slot.exchange(nullptr, std::memory_order_acq_rel);
                delete q;
            }
        }

        ProducerHandle register_producer()
        {
            auto queue = std::make_unique<SpscRingQueue>(
                _max_record_size, _per_queue_capacity_bytes);
            SpscRingQueue *ptr = queue.get();

            std::lock_guard<std::mutex> lock(_registration_mutex);
            for (auto &slot : _slots)
            {
                SpscRingQueue *expected = nullptr;
                if (slot.load(std::memory_order_relaxed) == nullptr &&
                    slot.compare_exchange_strong(expected, ptr,
                                                 std::memory_order_release))
                {
                    queue.release();
                    _registered.fetch_add(1, std::memory_order_acq_rel);
                    return ProducerHandle(ptr);
                }
            }
            throw std::runtime_error("SpscQueueSet: registration table full");
        }

        void start()
        {
            std::lock_guard<std::mutex> lock(_lifecycle_mutex);
            if (_thread.joinable())
            {
                return;
            }
            _thread = std::thread([this]() { consumer_loop(); });
            while (!_consumer_ready.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
        }

        // Contract: call after every registered producer has called finish()
        // (or its ProducerHandle has been destroyed). Drains all remaining
        // records, reclaims producer queues, and joins the consumer thread.
        void drain_and_stop()
        {
            std::lock_guard<std::mutex> lock(_lifecycle_mutex);
            if (!_thread.joinable())
            {
                for (auto &slot : _slots)
                {
                    SpscRingQueue *q = slot.exchange(nullptr, std::memory_order_acq_rel);
                    delete q;
                }
                _registered.store(0, std::memory_order_release);
                return;
            }
            _stopping.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(_idle_mutex);
            }
            _idle_cv.notify_all();
            _thread.join();
        }

        uint64_t consumer_cpu_ns() const
        {
            return _consumer_cpu_ns.load(std::memory_order_acquire);
        }

        uint64_t queue_reclaim_ns() const
        {
            return _reclaim_ns.load(std::memory_order_acquire);
        }

        size_t reclaimed_queues() const
        {
            return _reclaimed_queues.load(std::memory_order_acquire);
        }

    private:
        void consumer_loop()
        {
            _consumer_ready.store(true, std::memory_order_release);
            const uint64_t cpu_begin = prototype_thread_cpu_ns();
            size_t next_start = 0;
            size_t idle_rounds = 0;

            for (;;)
            {
                bool progressed = false;
                for (size_t offset = 0; offset < kMaxQueues; ++offset)
                {
                    size_t index = next_start + offset;
                    if (index >= kMaxQueues)
                    {
                        index -= kMaxQueues;
                    }

                    SpscRingQueue *queue =
                        _slots[index].load(std::memory_order_acquire);
                    if (!queue)
                    {
                        continue;
                    }

                    const size_t consumed = queue->consume_batch(
                        _quantum, [this](std::string_view record) { _consumer(record); });
                    if (consumed > 0)
                    {
                        progressed = true;
                    }

                    if (queue->done() && queue->empty())
                    {
                        SpscRingQueue *expected = queue;
                        if (_slots[index].compare_exchange_strong(
                                expected, nullptr, std::memory_order_acq_rel))
                        {
                            const auto t0 = std::chrono::steady_clock::now();
                            delete queue;
                            const auto t1 = std::chrono::steady_clock::now();
                            _reclaim_ns.fetch_add(
                                static_cast<uint64_t>(
                                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        t1 - t0)
                                        .count()),
                                std::memory_order_relaxed);
                            _reclaimed_queues.fetch_add(1, std::memory_order_release);
                            _registered.fetch_sub(1, std::memory_order_acq_rel);
                        }
                    }
                }

                next_start = (next_start + 1) % kMaxQueues;
                if (progressed)
                {
                    idle_rounds = 0;
                    continue;
                }
                if (_stopping.load(std::memory_order_acquire) &&
                    _registered.load(std::memory_order_acquire) == 0)
                {
                    break;
                }

                // Polling/yield wake strategy: no per-record producer signal
                // and no cross-producer shared atomic in the push path. The
                // trade-off is consumer CPU usage when queues are momentarily
                // empty, captured by consumer_cpu_ns(). The optional sleep
                // mode trades wake-up latency for lower idle CPU by using a
                // bounded timed wait after a short yield phase.
                if (_idle_sleep && idle_rounds >= 64)
                {
                    std::unique_lock<std::mutex> lock(_idle_mutex);
                    _idle_cv.wait_for(
                        lock, std::chrono::microseconds(_idle_sleep_us),
                        [this]() {
                            return _stopping.load(std::memory_order_acquire);
                        });
                    idle_rounds = 0;
                }
                else
                {
                    ++idle_rounds;
                    std::this_thread::yield();
                }
            }

            _consumer_cpu_ns.store(
                prototype_thread_cpu_ns() - cpu_begin,
                std::memory_order_release);
        }

        const size_t _max_record_size;
        const size_t _per_queue_capacity_bytes;
        Consumer _consumer;
        const bool _idle_sleep;
        const uint64_t _idle_sleep_us;
        const size_t _quantum;

        std::array<std::atomic<SpscRingQueue *>, kMaxQueues> _slots{};
        std::atomic<size_t> _registered{0};
        std::atomic<bool> _stopping{false};
        std::mutex _registration_mutex;
        std::mutex _lifecycle_mutex;
        std::mutex _idle_mutex;
        std::condition_variable _idle_cv;
        std::thread _thread;

        std::atomic<bool> _consumer_ready{false};
        std::atomic<uint64_t> _consumer_cpu_ns{0};
        std::atomic<uint64_t> _reclaim_ns{0};
        std::atomic<size_t> _reclaimed_queues{0};
    };
}
