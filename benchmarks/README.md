# Queue 基准测试

`bench_queue.cc` 用于对比当前 `AsyncLooper` 双缓冲队列与隔离的 per-thread SPSC
原型（`spsc_queue_prototype.hpp`，仅存在于 `benchmarks/`，不进入公开头文件、不安装）。
两者复用同一条记录表示、同一套消费者回调、同一容量预算和同一套计时逻辑。

## 构建与运行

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

## 说明

- 本机为 4 vCPU（2 socket × 2 core，NUMA node0=CPU0-1，node1=CPU2-3），
  `--pin 1` 时消费线程独占 CPU0，生产者使用 CPU1-3；生产者数超过 3 时会有
  CPU 共享，因此 `producer_blocked_pct` 会混入调度等待。
- `spsc` 的轮询空闲策略（`--spsc-idle poll`）在队列暂时为空时会让消费线程持续
  占用 CPU；`--spsc-idle sleep` 在短暂 yield 后改用带超时的 condvar 等待，用来
  观察延迟/CPU 取舍。
- 原型仅用于基准对比，未接入 `AsyncLooper`、Logger 或公开 API。
