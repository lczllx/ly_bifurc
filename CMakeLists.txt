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
target_link_libraries(lcz_log_system INTERFACE Threads::Threads)

if(LCZ_LOG_SYSTEM_TOP_LEVEL)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

    if(LCZ_LOG_SYSTEM_BUILD_TESTS)
        enable_testing()
        add_subdirectory(tests)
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
