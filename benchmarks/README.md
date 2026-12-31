# 基准测试

本目录包含两类可选基准：

- `bench_queue.cc`（目标 `lcz_bench_queue`）：对比当前 `AsyncLooper` 双缓冲队列与
  隔离的 per-thread SPSC 原型，并测量吞吐、producer/端到端尾延迟、背压、容量/
  内存、生命周期与 shutdown drain。SPSC 原型（`spsc_queue_prototype.hpp`，仅存在
  于 `benchmarks/`，不进入公开头文件、不安装）仅用于基准对比；生产队列仍是
  双缓冲，原型未接入 `AsyncLooper`、Logger 或公开 API。
- `bench_stages.cc`（目标 `lcz_bench_stages`，可选）：Google Benchmark 阶段基准，
  分别测量级别过滤、消息格式化、`Logmsg` 构造、生产者侧队列提交与端到端日志，
  并报告分配次数/字节；需要环境中可发现 Google Benchmark 包。

两类基准都通过 `-DLCZ_LOG_SYSTEM_BUILD_BENCHMARKS=ON` 开启，不进入普通构建或
公开 API。

## 构建队列对比基准

```bash
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release \
  -DLCZ_LOG_SYSTEM_BUILD_TESTS=OFF \
  -DLCZ_LOG_SYSTEM_BUILD_BENCHMARKS=ON \
  -DCMAKE_PREFIX_PATH=/path/to/fmt/prefix
cmake --build build-bench --target lcz_bench_queue -j"$(nproc)"

./build-bench/bin/lcz_bench_queue --design baseline \
  --producers 4 --record-size 512 --records 50000 \
  --workload minimal --latency 1
```

可用参数：

- `--design baseline|spsc`
- `--producers N`（SPSC 原型最多 16 个生产者队列）
- `--record-size BYTES`（最小 16）
- `--records N`（每个生产者的记录数）
- `--workload minimal|sink|slow`
- `--capacity-bytes BYTES`（总容量预算，默认 8 MiB）
- `--consumer-delay-us US`（`slow` workload 每条记录的忙等延迟，默认 20us）
- `--latency 0|1`（是否记录 producer 提交延迟和端到端延迟）
- `--pin 0|1`（默认 1：主/消费线程绑到可用 CPU 列表的第一个 CPU，生产者按
  `1 + tid % (cpu_count - 1)` 分配；可用 `taskset` 限制可用 CPU）
- `--spsc-idle poll|sleep`、`--spsc-idle-sleep-us US`（原型空闲策略）
- `--spsc-quantum N`（原型每个队列每轮最多消费的记录数，默认 32）
- `--sink-path PATH`（`sink` workload 的临时文件路径，结束会删除）

## workload 与指标

- `minimal`：回调为空操作，测量队列本身。
- `sink`：回调调用真实 `lcz::FileSink::log` 写入本地临时文件（结束 `flush()`），
  测量带真实输出 I/O 的场景。
- `slow`：回调每条记录忙等 `--consumer-delay-us`，用于触发背压。
- 记录在计时循环外预构造，避免把 Logger 格式化开销算进队列；延迟记录的前 16 字节
  写入提交时间戳与序号，两套实现接受同一条记录表示。

输出为 `key=value` 行，包含：

- 通过/失败：`validation`（`accepted == expected`、`rejected == 0`、
  `consumed == accepted`、Sink 无错误且 `flush()` 成功）；不通过返回码 2。
- 吞吐与阶段：`throughput_records_per_sec`、`producer_phase_ms`、
  `shutdown_drain_ms`、`total_wall_ms`。
- producer 延迟：`producer_p50/p95/p99/p999/max_ns`（只包住时间戳写入与 enqueue/
  `push`）；`e2e_p50/p95/p99/p999/max_ns`（从提交前时间戳到回调完成，包含排队与
  消费时间）。
- 背压：`producer_blocked_ms` / `producer_blocked_pct` 是 producer 线程在提交循环
  内的墙钟时间减线程 CPU 时间（`wall - CLOCK_THREAD_CPUTIME_ID`）。它包含等待
  背压的时间，也包含被调度器抢占的时间；当 producer 线程数超过分配的 CPU 数时
  后者会占一部分（`--pin 0` 时会更多）。
- 容量/内存：baseline 报告两个 `Buffer` 的能力上限与初始容量；SPSC 报告实际
  分配的槽位存储、每队列对象大小（`sizeof(SpscRingQueue)`）、槽位数和槽跨度。
  总容量预算默认相同：baseline 每个 `Buffer` 用预算一半；SPSC 每个生产者队列用
  `预算 / 生产者数`。
- 生命周期：`producer_register_sum_us`、`producer_finish_sum_us`、
  `queue_reclaim_sum_us`、`reclaimed_queues`。
- 公平性：每个生产者的 `consumer_consumed_min/max_per_producer` 与
  `consumer_max_e2e_spread_ns`。

## Google Benchmark 阶段基准

`lcz_bench_stages` 只在 `benchmarks/CMakeLists.txt` 的
`find_package(benchmark CONFIG QUIET)` 同时找到 `benchmark::benchmark` 与
`benchmark::benchmark_main` 时创建；找不到时会打印提示并跳过，`lcz_bench_queue`
仍可正常构建。安装兼容当前工具链/运行库的 Google Benchmark 后，把它的前缀加入
`CMAKE_PREFIX_PATH`（或显式传 `-Dbenchmark_DIR=/path/to/lib/cmake/benchmark`）：

```bash
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release \
  -DLCZ_LOG_SYSTEM_BUILD_TESTS=OFF \
  -DLCZ_LOG_SYSTEM_BUILD_BENCHMARKS=ON \
  -DCMAKE_PREFIX_PATH="/path/to/fmt/prefix;/path/to/benchmark/prefix"
cmake --build build-bench --target lcz_bench_stages -j"$(nproc)"

./build-bench/bin/lcz_bench_stages \
  --benchmark_min_time=0.1s --benchmark_format=console
```

阶段与指标：

- `LevelFiltering/ShouldLog`：不同负载级别下 `shouldLog()` 的调用点检查成本
  （`--benchmark_filter` 可筛选单个阶段）。
- `LevelFiltering/FilteredMessage`：被过滤消息路径（不编码、不格式化、不调用
  Sink）。
- `MessageFormatting/ReuseBuffer`：`Formatter::formatTo()` 复用已有 `std::string`
  的格式化成本；`MessageFormatting/FreshString`：`Formatter::format()` 返回新
  字符串的成本。
- `LogmsgConstruction`：构造 `Logmsg` 的成本。
- `QueueSubmission/ProducerSide`：直接调用 `AsyncLooper::push()` 的生产者侧成本，
  报告 `accepted`、`rejected`、`accepted_per_sec`。
- `QueueSubmission/AsyncLoggerProducer`：经 `AsyncLogger::log()` 的生产者侧成本
  （包含格式化和入队，不包含消费端完成等待）。
- `EndToEndLogging/SyncLogger`：同步日志完整路径；`EndToEndLogging/AsyncLoggerRoundTrip`
  逐条提交并等待 Sink 计数确认一次异步往返（`delivered` 为完成的条数）。

`alloc_calls_per_op` 与 `alloc_bytes_per_op` 是线程局部的分配计数：本基准在
可执行文件内替换全局 `operator new`/`delete`（转发到 `malloc`/`free`），只在被测
操作作用域内计数，setup、析构、Google Benchmark 自身及非被测线程不计入。这些
数字用于阶段间相对比较，不是通用内存分析器。队列尾延迟/背压/内存与 shutdown
drain 的分布指标由 `lcz_bench_queue` 提供。

## 性能回归使用策略

- 共享或 noisy 的 CI/runner 上不设置硬性能阈值；基准输出只作为信息记录，用于
  观察明显回归趋势。
- 基准自身的正确性/参数校验（例如队列基准的 `validation`）应通过；短时间冒烟
  运行可作为快速检查。
- 只有在受控、可重复的 runner 上（固定硬件、编译器、构建类型、CPU 绑定与
  workload，并有稳定性证据/可比基线）才使用硬阈值；比较需考虑噪声容差或同一次
  运行内的配对基线。
- 回归观察至少覆盖吞吐、producer 与端到端尾延迟、分配行为、背压阻塞比例、
  容量/内存和 shutdown drain 时间；保持规则小而可维护，不引入额外监控平台。

## 说明

- 本机为 4 vCPU（2 socket × 2 core，NUMA node0=CPU0-1，node1=CPU2-3），
  `--pin 1` 时消费线程独占 CPU0，生产者使用 CPU1-3；生产者数超过 3 时会有
  CPU 共享，因此 `producer_blocked_pct` 会混入调度等待。
- `spsc` 的轮询空闲策略（`--spsc-idle poll`）在队列暂时为空时会让消费线程持续
  占用 CPU；`--spsc-idle sleep` 在短暂 yield 后改用带超时的 condvar 等待，用来
  观察延迟/CPU 取舍。
- 原型仅用于基准对比，未接入 `AsyncLooper`、Logger 或公开 API。M4 的结论是
  生产队列继续使用双缓冲：在上述本地测量中 SPSC 的 minimal/高竞争吞吐最高约快
  7.8 倍，但 `FileSink` workload 吞吐持平，且 SPSC 的端到端/producer p99、慢
  消费者 p99、生命周期/内存开销与固定容量更不利；因此只保留为 `--design spsc`
  的对比选项。
