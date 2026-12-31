add_executable(lcz_bench_queue bench_queue.cc)
target_link_libraries(lcz_bench_queue PRIVATE lcz_log_system)
lcz_apply_sanitizers(lcz_bench_queue)

# Google Benchmark 阶段基准是可选目标：找不到 benchmark 包时仍保留 M4 的
# 自定义队列基准，不让基准依赖影响普通构建。
find_package(benchmark CONFIG QUIET)
if(TARGET benchmark::benchmark AND TARGET benchmark::benchmark_main)
    add_executable(lcz_bench_stages bench_stages.cc)
    target_link_libraries(lcz_bench_stages PRIVATE lcz_log_system benchmark::benchmark_main)
    lcz_apply_sanitizers(lcz_bench_stages)
else()
    message(STATUS
        "Google Benchmark not found; skipping lcz_bench_stages "
        "(install benchmark and pass its prefix in CMAKE_PREFIX_PATH)")
endif()
