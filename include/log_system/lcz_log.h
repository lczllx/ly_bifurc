/* 日志系统统一入口：引入全部组件并提供 LCZ_* 日志宏。 */
#pragma once
#include "utility.hpp"
#include "level.hpp"
#include "message.hpp"
#include "Logformat.hpp"
#include "sink.hpp"
#include "Logger.hpp"
#include "buffer.hpp"
#include "looper.hpp"

namespace lcz {

inline Logger::ptr getLogger(const std::string&name = "root_logger") {
    Logger::ptr logger = LoggerManager::getInstance().getLogger(name.c_str());
    if (logger == nullptr) {
        logger = LoggerManager::getInstance().rootLogger();
    }
    return logger;
}

// 返回快照：rootLogger() 在 LoggerManager 锁内读取，避免与运行时替换竞争。
inline Logger::ptr getrootLogger() {
    return LoggerManager::getInstance().rootLogger();
}

}  // namespace lcz

// 级别检查放在宏里：被关闭的级别不求值实参，也不调用 Logger 的 printf 兼容入口。
// Logger 旧接口的 fmt 形参仍是 const std::string&，字面量可能在参数传递时构造；
// 新代码可直接使用 logger->log(level, "{}", ...) 的类型化 fmt 接口。
// 每次日志操作只取一次根日志器快照，避免 shouldLog 与写入落到不同实例上。
#define LCZ_DEBUG(fmt, ...)                                                     \
    do {                                                                        \
        lcz::Logger::ptr lcz_logger = lcz::getrootLogger();                     \
        if (lcz_logger && lcz_logger->shouldLog(lcz::LogLevel::value::DEBUG))   \
            lcz_logger->Debug(__FILE__, static_cast<size_t>(__LINE__),          \
                              fmt, ##__VA_ARGS__);                              \
    } while (0)
#define LCZ_INFO(fmt, ...)                                                      \
    do {                                                                        \
        lcz::Logger::ptr lcz_logger = lcz::getrootLogger();                     \
        if (lcz_logger && lcz_logger->shouldLog(lcz::LogLevel::value::INFO))    \
            lcz_logger->Info(__FILE__, static_cast<size_t>(__LINE__),           \
                             fmt, ##__VA_ARGS__);                               \
    } while (0)
#define LCZ_WARN(fmt, ...)                                                      \
    do {                                                                        \
        lcz::Logger::ptr lcz_logger = lcz::getrootLogger();                     \
        if (lcz_logger && lcz_logger->shouldLog(lcz::LogLevel::value::WARN))    \
            lcz_logger->Warn(__FILE__, static_cast<size_t>(__LINE__),           \
                             fmt, ##__VA_ARGS__);                               \
    } while (0)
#define LCZ_ERROR(fmt, ...)                                                     \
    do {                                                                        \
        lcz::Logger::ptr lcz_logger = lcz::getrootLogger();                     \
        if (lcz_logger && lcz_logger->shouldLog(lcz::LogLevel::value::ERROR))   \
            lcz_logger->Error(__FILE__, static_cast<size_t>(__LINE__),          \
                              fmt, ##__VA_ARGS__);                              \
    } while (0)
#define LCZ_FATAL(fmt, ...)                                                     \
    do {                                                                        \
        lcz::Logger::ptr lcz_logger = lcz::getrootLogger();                     \
        if (lcz_logger && lcz_logger->shouldLog(lcz::LogLevel::value::FATAL))   \
            lcz_logger->Fatal(__FILE__, static_cast<size_t>(__LINE__),          \
                              fmt, ##__VA_ARGS__);                              \
    } while (0)
