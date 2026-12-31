# 单元测试 — Google Test
enable_testing()

find_package(GTest QUIET)
if(GTest_FOUND)
    message(STATUS "Using system GTest")
elseif(EXISTS /usr/src/googletest/CMakeLists.txt)
    message(STATUS "Building GTest from /usr/src/googletest")
    add_subdirectory(/usr/src/googletest ${CMAKE_BINARY_DIR}/googletest-build
        EXCLUDE_FROM_ALL)
else()
    include(FetchContent)
    FetchContent_Declare(googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG        v1.15.2
    )
    FetchContent_MakeAvailable(googletest)
endif()

if(TARGET GTest::gtest_main)
    set(GTEST_TARGET GTest::gtest_main)
else()
    set(GTEST_TARGET gtest_main)
endif()

function(add_lcz_log_test name)
    add_executable(${name} ${name}.cc)
    target_link_libraries(${name} PRIVATE lcz_log_system ${GTEST_TARGET})
    lcz_apply_sanitizers(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 30)
endfunction()

add_lcz_log_test(test_log_macro)
add_lcz_log_test(test_buffer)
add_lcz_log_test(test_async_looper)
add_lcz_log_test(test_logger_manager)
add_lcz_log_test(test_logger_frontend)
add_lcz_log_test(test_sink_layer)

# 独立的并发压力测试目标：迭代次数/时长可通过环境变量配置，默认短跑。
add_executable(lcz_log_system_stress_tests test_concurrency_stress.cc)
target_link_libraries(lcz_log_system_stress_tests PRIVATE lcz_log_system ${GTEST_TARGET})
lcz_apply_sanitizers(lcz_log_system_stress_tests)
add_test(NAME concurrency_stress COMMAND lcz_log_system_stress_tests)
set_tests_properties(concurrency_stress PROPERTIES
    TIMEOUT ${LCZ_LOG_SYSTEM_STRESS_TIMEOUT}
    LABELS "stress")
