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

add_executable(test_log_macro test_log_macro.cc)
target_link_libraries(test_log_macro PRIVATE lcz_log_system ${GTEST_TARGET})
add_test(NAME test_log_macro COMMAND test_log_macro)
