/*
日志等级类
1.定义日志等级枚举
2.提供日志等级转字符串接口
*/
#pragma once

#include<iostream>
#include<fmt/format.h>

namespace lcz
{
    class LogLevel
   {
    public:
        enum value
        {
            UNKNOW=0,
            DEBUG ,//调试等级
            INFO,//提示等级
            WARN,//警告等级
            ERROR,//错误等级
            FATAL,//严重错误等级
            OFF//关闭等级
        };
        // 供类型化日志接口使用的便捷别名，枚举值保持不变。
        static constexpr value Unknown = UNKNOW;
        static constexpr value Debug = DEBUG;
        static constexpr value Info = INFO;
        static constexpr value Warn = WARN;
        static constexpr value Error = ERROR;
        static constexpr value Fatal = FATAL;
        static constexpr value Off = OFF;

        static const char *toString(LogLevel::value level)
        {
            switch(level)
            {

                case LogLevel::value::DEBUG: return "DEBUG";
                case LogLevel::value::INFO: return "INFO";
                case LogLevel::value::WARN: return "WARN";
                case LogLevel::value::ERROR: return "ERROR";
                case LogLevel::value::FATAL: return "FATAL";
                case LogLevel::value::OFF: return "OFF";
                case LogLevel::value::UNKNOW: return "UNKNOW";
            }
            return "UNKNOW";
        }

    };
}

namespace fmt
{
    template <>
    struct formatter<lcz::LogLevel::value, char>
    {
        constexpr auto parse(format_parse_context &ctx) -> decltype(ctx.begin())
        {
            auto it = ctx.begin();
            auto end = ctx.end();
            if (it != end && *it != '}')
                throw format_error("invalid format for lcz::LogLevel::value");
            return it;
        }

        template <typename FormatContext>
        auto format(lcz::LogLevel::value level, FormatContext &ctx) const
            -> decltype(ctx.out())
        {
            const char *name = lcz::LogLevel::toString(level);
            return fmt::format_to(ctx.out(), "{}", name ? name : "UNKNOW");
        }
    };
}
