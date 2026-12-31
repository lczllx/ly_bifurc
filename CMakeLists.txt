cmake_minimum_required(VERSION 3.16)

# 是否作为顶层项目独立构建；被宿主工程作为子目录引入时只提供头文件库，
# 不重复 project()/全局 C++ 标准/输出目录，避免覆盖宿主的全局配置。
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(LCZ_LOG_SYSTEM_TOP_LEVEL ON)
else()
    set(LCZ_LOG_SYSTEM_TOP_LEVEL OFF)
endif()

if(LCZ_LOG_SYSTEM_TOP_LEVEL)
    project(lcz_log_system VERSION 1.0.0 LANGUAGES CXX)

    option(LCZ_LOG_SYSTEM_BUILD_TESTS "Build unit tests (requires GoogleTest)" OFF)
    option(LCZ_LOG_SYSTEM_BUILD_BENCHMARKS "Build queue benchmarks" OFF)

    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)

    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

    add_compile_options(
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall>
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wextra>
    )

    if(NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    endif()
endif()

find_package(Threads REQUIRED)

# {fmt}: 优先使用宿主/系统提供的包；没有时回退到固定版本源码构建。
if(NOT TARGET fmt::fmt-header-only)
    find_package(fmt CONFIG QUIET)
endif()
if(NOT TARGET fmt::fmt-header-only)
    include(FetchContent)
    set(FMT_DOC OFF CACHE BOOL "" FORCE)
    set(FMT_TEST OFF CACHE BOOL "" FORCE)
    set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(fmt
        URL https://github.com/fmtlib/fmt/archive/refs/tags/12.2.0.tar.gz
        URL_HASH SHA256=8b852bb5aa6e7d8564f9e81394055395dd1d1936d38dfd3a17792a02bebd7af0
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(fmt)
endif()
if(NOT TARGET fmt::fmt-header-only)
    message(FATAL_ERROR "fmt::fmt-header-only target is required (install {fmt} or allow FetchContent)")
endif()

# JsonCpp: JSON Lines Sink 使用正式 JSON 库，优先使用已有安装，缺失时回退固定版本源码。
if(NOT TARGET JsonCpp::JsonCpp)
    find_package(jsoncpp CONFIG QUIET)
endif()
if(NOT TARGET JsonCpp::JsonCpp)
    include(FetchContent)
    set(JSONCPP_WITH_TESTS OFF CACHE BOOL "" FORCE)
    set(JSONCPP_WITH_POST_BUILD_UNITTEST OFF CACHE BOOL "" FORCE)
    set(JSONCPP_WITH_EXAMPLE OFF CACHE BOOL "" FORCE)
    set(JSONCPP_WITH_PKGCONFIG_SUPPORT OFF CACHE BOOL "" FORCE)
    set(JSONCPP_WITH_CMAKE_PACKAGE OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
    set(BUILD_OBJECT_LIBS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(jsoncpp
        URL https://github.com/open-source-parsers/jsoncpp/archive/refs/tags/1.9.6.tar.gz
        URL_HASH SHA256=f93b6dd7ce796b13d02c108bc9f79812245a82e577581c4c9aabe57075c90ea2
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(jsoncpp)
    if(NOT TARGET JsonCpp::JsonCpp)
        if(TARGET jsoncpp_static)
            add_library(JsonCpp::JsonCpp ALIAS jsoncpp_static)
        elseif(TARGET jsoncpp_lib)
            add_library(JsonCpp::JsonCpp ALIAS jsoncpp_lib)
        endif()
    endif()
endif()
if(NOT TARGET JsonCpp::JsonCpp)
    message(FATAL_ERROR "JsonCpp::JsonCpp target is required (install jsoncpp or allow FetchContent)")
endif()

# 头文件库：头文件使用 C++20（string_view / span / jthread）。
add_library(lcz_log_system INTERFACE)
add_library(lcz::log_system ALIAS lcz_log_system)
set_target_properties(lcz_log_system PROPERTIES EXPORT_NAME log_system)

target_include_directories(lcz_log_system
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_features(lcz_log_system INTERFACE cxx_std_20)
# 构建树内直接复用 fmt 目标；安装后的依赖由 package config 追加，避免把
# FetchContent 的 fmt 目标误算进 lcz_log_system 的导出集合。
target_link_libraries(lcz_log_system INTERFACE
    Threads::Threads
    $<BUILD_INTERFACE:fmt::fmt-header-only>
    $<BUILD_INTERFACE:JsonCpp::JsonCpp>
)

if(LCZ_LOG_SYSTEM_TOP_LEVEL)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

    if(LCZ_LOG_SYSTEM_BUILD_TESTS)
        enable_testing()
        add_subdirectory(tests)
    endif()

    if(LCZ_LOG_SYSTEM_BUILD_BENCHMARKS)
        add_subdirectory(benchmarks)
    endif()

    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    install(TARGETS lcz_log_system
        EXPORT lcz_log_systemTargets
    )

    install(DIRECTORY include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        FILES_MATCHING
        PATTERN "*.hpp"
        PATTERN "*.h"
    )

    install(EXPORT lcz_log_systemTargets
        FILE lcz_log_systemTargets.cmake
        NAMESPACE lcz::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lcz_log_system
    )

    configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/lcz_log_systemConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/lcz_log_systemConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lcz_log_system
    )

    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/lcz_log_systemConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
    )

    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/lcz_log_systemConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/lcz_log_systemConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lcz_log_system
    )
endif()
