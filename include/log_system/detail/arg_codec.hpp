/*
日志参数编码边界（内部实现）
1. 在级别过滤之后把参数转换为自包含的拥有式表示（字符串拷贝/移动，标量按值保存）。
2. 当前仍在前端立即用 fmt 格式化；边界保留类型标签，便于以后把格式化推迟到后端。
3. 不支持的类型在编译期给出明确 static_assert，而不是悄悄退化成字符串或悬空引用。
*/
#pragma once
#include <charconv>
#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <fmt/format.h>
#include <fmt/std.h>

namespace lcz
{
    namespace detail
    {
        enum class ArgKind
        {
            Boolean,
            Character,
            SignedInteger,
            UnsignedInteger,
            FloatingPoint,
            String,
            Enum,
            Pointer,
            Other
        };

        template <typename T>
        inline constexpr bool is_log_string_like_v =
            std::is_same_v<T, std::string> ||
            std::is_same_v<T, std::string_view> ||
            std::is_same_v<T, const char*> ||
            std::is_same_v<T, char*>;

        template <typename T>
        constexpr ArgKind classify_arg() noexcept
        {
            if constexpr (is_log_string_like_v<T>) return ArgKind::String;
            else if constexpr (std::is_same_v<T, bool>) return ArgKind::Boolean;
            else if constexpr (std::is_same_v<T, char>) return ArgKind::Character;
            else if constexpr (std::is_integral_v<T> && std::is_signed_v<T>) return ArgKind::SignedInteger;
            else if constexpr (std::is_integral_v<T>) return ArgKind::UnsignedInteger;
            else if constexpr (std::is_floating_point_v<T>) return ArgKind::FloatingPoint;
            else if constexpr (std::is_enum_v<T>) return ArgKind::Enum;
            else if constexpr (std::is_pointer_v<T>) return ArgKind::Pointer;
            else return ArgKind::Other;
        }

        // 每个参数拥有自己的值：字符串类参数统一存 std::string，其他类型按 decay 后类型按值/移动保存。
        template <typename T>
        class EncodedArg
        {
        public:
            using decayed_type = std::decay_t<T>;
            static constexpr bool is_string = is_log_string_like_v<decayed_type>;
            using value_type = std::conditional_t<is_string, std::string, decayed_type>;
            static constexpr ArgKind kind = classify_arg<decayed_type>();

            static_assert(is_string || fmt::is_formattable<decayed_type, char>::value,
                          "lcz::Logger: unsupported log argument type; provide a fmt::formatter "
                          "specialization or log a string/number");

            template <typename U>
            explicit EncodedArg(U&& input)
                : _value(store(std::forward<U>(input)))
            {}

            EncodedArg(const EncodedArg&) = default;
            EncodedArg(EncodedArg&&) = default;
            EncodedArg& operator=(const EncodedArg&) = default;
            EncodedArg& operator=(EncodedArg&&) = default;

            value_type& format_value() noexcept { return _value; }
            const value_type& format_value() const noexcept { return _value; }

            size_t estimated_size() const noexcept
            {
                if constexpr (is_string)
                {
                    return _value.size();
                }
                else if constexpr (std::is_same_v<decayed_type, bool>)
                {
                    return 5;
                }
                else if constexpr (std::is_same_v<decayed_type, char>)
                {
                    return 1;
                }
                else if constexpr (std::is_integral_v<decayed_type>)
                {
                    char buf[32];
                    auto result = std::to_chars(buf, buf + sizeof(buf), _value);
                    return static_cast<size_t>(result.ptr - buf);
                }
                else if constexpr (std::is_enum_v<decayed_type>)
                {
                    return 20;
                }
                else if constexpr (std::is_floating_point_v<decayed_type>)
                {
                    return 24;
                }
                else if constexpr (std::is_pointer_v<decayed_type>)
                {
                    return 18;
                }
                else
                {
                    return 16;
                }
            }

        private:
            template <typename U>
            static value_type store(U&& input)
            {
                if constexpr (!is_string)
                {
                    return value_type(std::forward<U>(input));
                }
                else
                {
                    using input_type = std::decay_t<U>;
                    if constexpr (std::is_same_v<input_type, std::string>)
                    {
                        if constexpr (std::is_rvalue_reference_v<U&&>)
                        {
                            return std::move(input);
                        }
                        else
                        {
                            return input;
                        }
                    }
                    else if constexpr (std::is_same_v<input_type, std::string_view>)
                    {
                        return std::string(input);
                    }
                    else if constexpr (std::is_same_v<input_type, const char*> ||
                                       std::is_same_v<input_type, char*>)
                    {
                        if constexpr (std::is_array_v<std::remove_reference_t<U>>)
                        {
                            return std::string(input);
                        }
                        else
                        {
                            const char *ptr = input;
                            return ptr ? std::string(ptr) : std::string("(null)");
                        }
                    }
                    else
                    {
                        static_assert(is_string, "unsupported string argument type");
                        return {};
                    }
                }
            }

            value_type _value;
        };

        template <typename... Args>
        class EncodedArgs
        {
        public:
            using tuple_type = std::tuple<EncodedArg<std::decay_t<Args>>...>;

            explicit EncodedArgs(Args&&... args)
                : _values(encode_one<Args>(std::forward<Args>(args))...)
            {}

            EncodedArgs(const EncodedArgs&) = default;
            EncodedArgs(EncodedArgs&&) = default;
            EncodedArgs& operator=(const EncodedArgs&) = default;
            EncodedArgs& operator=(EncodedArgs&&) = default;

            tuple_type& values() noexcept { return _values; }
            const tuple_type& values() const noexcept { return _values; }

        private:
            template <typename T>
            static auto encode_one(T&& arg)
            {
                using encoded_type = EncodedArg<std::decay_t<T>>;
                static_assert(encoded_type::is_string || std::is_constructible_v<std::decay_t<T>, T&&>,
                              "lcz::Logger: log argument must be copyable as an lvalue or movable as an rvalue");
                return encoded_type(std::forward<T>(arg));
            }

            tuple_type _values;
        };

        template <typename... Args>
        void format_encoded(std::string& out, fmt::string_view format, EncodedArgs<Args...>& encoded)
        {
            size_t estimate = out.size() + format.size();
            auto accumulate = [&](auto&... arg) {
                if constexpr (sizeof...(Args) > 0)
                {
                    ((estimate += arg.estimated_size()), ...);
                }
            };
            std::apply(accumulate, encoded.values());
            out.reserve(estimate);

            std::apply([&](auto&... arg) {
                auto args = fmt::make_format_args(arg.format_value()...);
                fmt::vformat_to(std::back_inserter(out), format, args);
            }, encoded.values());
        }
    }  // namespace detail
}  // namespace lcz
