/*
日志落地模块
1. 抽象日志落地基类与错误结果
2. 派生子类
   1. 控制台落地
   2. 固定文件落地
   3. 按大小滚动文件落地
   4. 按时间滚动文件落地
   5. JSON Lines 落地
3. 使用工厂模式进行创建与表示分离

接口约定：
- log() 一次接收一条已经格式化好的记录，返回 SinkResult；实现不应抛异常。
- flush() 将 Sink 已缓冲的数据推进到输出目标；默认无操作成功。普通 flush()
  不承诺 fsync、崩溃持久性或稳定存储语义。
- 单个 Logger 会串行调用同一 Sink 实例的 log()/flush()；内置 Sink 内部自带
  互斥锁，因此可以被多个 Logger 安全共享。自定义 Sink 若被多个 Logger 共享，
  需要自行保证 log()/flush() 的线程安全。
*/
#pragma once
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <utility>
#include <json/json.h>
#include "utility.hpp"
#include <unistd.h> // for fileno, fsync
#include <fcntl.h>

namespace lcz
{
    enum class SinkErrorCode
    {
        None = 0,
        OpenFailed,
        WriteFailed,
        FlushFailed,
        RotationFailed,
        NotOpen,
        InvalidArgument,
        Exception
    };

    struct SinkResult
    {
        SinkErrorCode code{SinkErrorCode::None};
        int system_error{0};
        std::string message;

        bool ok() const noexcept { return code == SinkErrorCode::None; }
        explicit operator bool() const noexcept { return ok(); }

        static SinkResult success() { return {}; }

        static SinkResult failure(SinkErrorCode error_code, std::string error_message,
                                  int system_error_value = 0)
        {
            SinkResult result;
            result.code = error_code;
            result.system_error = system_error_value;
            result.message = std::move(error_message);
            return result;
        }
    };

    // 日志落地基类
    class LogSink
    {
    public:
        using ptr = std::shared_ptr<LogSink>;
        virtual ~LogSink() = default;

        // 写入一条已格式化记录。实现不应抛异常；失败通过返回值上报。
        virtual SinkResult log(std::string_view data, size_t len) = 0;

        // 刷新该 Sink 的缓冲输出。默认实现为无操作成功。
        virtual SinkResult flush() { return SinkResult::success(); }
    };

    namespace sink_detail
    {
        inline bool valid_record_length(std::string_view data, size_t len) noexcept
        {
            return len <= data.size() &&
                   len <= static_cast<size_t>(std::numeric_limits<std::streamsize>::max());
        }

        inline std::string error_message(const std::string &prefix, const std::string &path,
                                         int error_number)
        {
            std::string message = prefix + ": " + path;
            if (error_number != 0)
            {
                message += " (";
                message += std::strerror(error_number);
                message += ")";
            }
            return message;
        }

        inline size_t existing_file_size(const std::string &path) noexcept
        {
            struct stat st
            {
            };
            if (::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
            {
                return static_cast<size_t>(st.st_size);
            }
            return 0;
        }

        inline std::string make_roll_filename(const std::string &basename, time_t t,
                                              unsigned long long seq)
        {
            struct tm tt
            {
            };
            localtime_r(&t, &tt);
            char buf[256];
            std::snprintf(buf, sizeof(buf), "%s%04d%02d%02d_%02d%02d%02d_%llu.log",
                          basename.c_str(),
                          tt.tm_year + 1900, tt.tm_mon + 1, tt.tm_mday,
                          tt.tm_hour, tt.tm_min, tt.tm_sec, seq);
            return std::string(buf);
        }
    }  // namespace sink_detail

    // 控制台落地
    class StdoutSink : public LogSink
    {
    public:
        using ptr = std::shared_ptr<StdoutSink>;
        StdoutSink() = default;

        SinkResult log(std::string_view data, size_t len) override
        {
            if (!sink_detail::valid_record_length(data, len))
            {
                return SinkResult::failure(SinkErrorCode::InvalidArgument,
                                           "invalid stdout record length");
            }
            if (len == 0)
            {
                return SinkResult::success();
            }

            std::lock_guard<std::mutex> lock(_mtx);
            errno = 0;
            std::cout.write(data.data(), static_cast<std::streamsize>(len));
            if (!std::cout.good())
            {
                const int error_number = errno;
                std::cout.clear();
                return SinkResult::failure(SinkErrorCode::WriteFailed,
                                           "stdout write failed", error_number);
            }
            errno = 0;
            std::cout.flush();
            if (!std::cout.good())
            {
                const int error_number = errno;
                std::cout.clear();
                return SinkResult::failure(SinkErrorCode::FlushFailed,
                                           "stdout flush failed", error_number);
            }
            return SinkResult::success();
        }

        SinkResult flush() override
        {
            std::lock_guard<std::mutex> lock(_mtx);
            errno = 0;
            std::cout.flush();
            if (!std::cout.good())
            {
                const int error_number = errno;
                std::cout.clear();
                return SinkResult::failure(SinkErrorCode::FlushFailed,
                                           "stdout flush failed", error_number);
            }
            return SinkResult::success();
        }

    private:
        std::mutex _mtx;
    };

    // 固定文件落地
    class FileSink : public LogSink
    {
    public:
        using ptr = std::shared_ptr<FileSink>;

        // 构造时传入文件名并打开文件（追加模式）；打开失败不终止进程，
        // 通过 isOpen()/openError() 以及后续 log()/flush() 的返回值上报。
        explicit FileSink(std::string pathname)
            : _pathname(std::move(pathname))
        {
            utility::File::createDirectory(utility::File::path(_pathname));
            errno = 0;
            _ofs.open(_pathname, std::ios::binary | std::ios::app);
            if (!_ofs.is_open())
            {
                const int error_number = errno;
                _open_error = SinkResult::failure(
                    SinkErrorCode::OpenFailed,
                    sink_detail::error_message("failed to open FileSink", _pathname, error_number),
                    error_number);
            }
        }

        SinkResult log(std::string_view data, size_t len) override
        {
            if (!sink_detail::valid_record_length(data, len))
            {
                return SinkResult::failure(SinkErrorCode::InvalidArgument,
                                           "invalid file sink record length");
            }
            std::lock_guard<std::mutex> lock(_mtx);
            if (!_ofs.is_open())
            {
                return closed_result_locked();
            }
            if (len == 0)
            {
                return SinkResult::success();
            }
            return write_raw_locked(data.data(), len);
        }

        SinkResult flush() override
        {
            std::lock_guard<std::mutex> lock(_mtx);
            if (!_ofs.is_open())
            {
                return closed_result_locked();
            }
            return flush_locked();
        }

        bool isOpen() const
        {
            std::lock_guard<std::mutex> lock(_mtx);
            return _ofs.is_open();
        }

        SinkResult openError() const { return _open_error; }

        const std::string &path() const noexcept { return _pathname; }

    protected:
        // 供 JsonLinesSink 等派生类写入一条已经构造好的完整输出。
        SinkResult writeRaw(std::string_view data)
        {
            std::lock_guard<std::mutex> lock(_mtx);
            if (!_ofs.is_open())
            {
                return closed_result_locked();
            }
            if (data.empty())
            {
                return SinkResult::success();
            }
            return write_raw_locked(data.data(), data.size());
        }

    private:
        SinkResult closed_result_locked() const
        {
            if (!_open_error.ok())
            {
                return _open_error;
            }
            return SinkResult::failure(SinkErrorCode::NotOpen,
                                       "FileSink is not open: " + _pathname);
        }

        SinkResult write_raw_locked(const char *data, size_t len)
        {
            errno = 0;
            _ofs.write(data, static_cast<std::streamsize>(len));
            const int error_number = errno;
            if (!_ofs.good())
            {
                _ofs.clear();
                return SinkResult::failure(
                    SinkErrorCode::WriteFailed,
                    sink_detail::error_message("file write failed", _pathname, error_number),
                    error_number);
            }
            return SinkResult::success();
        }

        SinkResult flush_locked()
        {
            errno = 0;
            _ofs.flush();
            const int error_number = errno;
            if (!_ofs.good())
            {
                _ofs.clear();
                return SinkResult::failure(
                    SinkErrorCode::FlushFailed,
                    sink_detail::error_message("file flush failed", _pathname, error_number),
                    error_number);
            }
            return SinkResult::success();
        }

    private:
        std::string _pathname; // 文件路径名
        std::ofstream _ofs;
        SinkResult _open_error;
        mutable std::mutex _mtx;
    };

    // JSON Lines 落地：每条记录输出一个合法 JSON 对象并紧跟换行。
    // 当前 Sink 契约只提供已格式化记录字节，因此 schema 仅包含：
    //   {"message":"<formatted record>"}
    // 不虚构 thread id、trace id 等记录边界之外不存在的字段。
    class JsonLinesSink : public FileSink
    {
    public:
        using ptr = std::shared_ptr<JsonLinesSink>;

        explicit JsonLinesSink(std::string pathname)
            : FileSink(std::move(pathname))
        {
        }

        SinkResult log(std::string_view data, size_t len) override
        {
            if (!sink_detail::valid_record_length(data, len))
            {
                return SinkResult::failure(SinkErrorCode::InvalidArgument,
                                           "invalid json lines record length");
            }
            if (!isOpen())
            {
                return openError();
            }

            std::string line;
            try
            {
                Json::Value root(Json::objectValue);
                if (len == 0)
                {
                    root["message"] = std::string();
                }
                else
                {
                    root["message"] = std::string(data.data(), len);
                }

                Json::StreamWriterBuilder builder;
                builder["indentation"] = "";
                builder["emitUTF8"] = true;
                line = Json::writeString(builder, root);
                // JsonCpp 紧凑输出不带换行；这里统一保证每条记录恰好一个换行。
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
                {
                    line.pop_back();
                }
                line.push_back('\n');
            }
            catch (const std::exception &e)
            {
                return SinkResult::failure(
                    SinkErrorCode::WriteFailed,
                    std::string("json lines serialization failed: ") + e.what());
            }
            catch (...)
            {
                return SinkResult::failure(
                    SinkErrorCode::WriteFailed,
                    "json lines serialization failed: unknown exception");
            }

            return writeRaw(line);
        }
    };

    // 滚动文件落地（按大小滚动）
    class RollfileSink : public LogSink
    {
    public:
        using ptr = std::shared_ptr<RollfileSink>;

        // 构造时传入 basename 与上限；initial_pathname 为空时按 basename 生成新文件名，
        // 非空时打开指定现有文件续写（后续滚动仍按 basename 生成新文件名）。
        // 打开时从现有文件读取初始大小，不假设文件为空。
        explicit RollfileSink(std::string basename, size_t max_size,
                              std::string initial_pathname = {})
            : _basename(std::move(basename)),
              _max_size(max_size)
        {
            if (_max_size == 0)
            {
                _open_error = SinkResult::failure(SinkErrorCode::InvalidArgument,
                                                  "RollfileSink max_size must be > 0");
                return;
            }

            _pathname = initial_pathname.empty() ? createfilename() : std::move(initial_pathname);
            utility::File::createDirectory(utility::File::path(_pathname));
            errno = 0;
            _ofs.open(_pathname, std::ios::binary | std::ios::app);
            if (!_ofs.is_open())
            {
                const int error_number = errno;
                _open_error = SinkResult::failure(
                    SinkErrorCode::OpenFailed,
                    sink_detail::error_message("failed to open RollfileSink", _pathname,
                                               error_number),
                    error_number);
                return;
            }
            _cur_size = sink_detail::existing_file_size(_pathname);
        }

        SinkResult log(std::string_view data, size_t len) override
        {
            if (!sink_detail::valid_record_length(data, len))
            {
                return SinkResult::failure(SinkErrorCode::InvalidArgument,
                                           "invalid rollfile sink record length");
            }

            std::lock_guard<std::mutex> lock(_mtx);
            if (!_ofs.is_open())
            {
                return closed_result_locked();
            }
            if (len == 0)
            {
                return SinkResult::success();
            }

            const bool oversized = len > _max_size;
            bool need_rotation = false;
            if (oversized)
            {
                // 单条记录超过上限：不拆分、不截断；当前文件非空时先滚到新文件，
                // 再把整条记录写入空文件，该文件允许超过上限，下一条记录会再次滚动。
                need_rotation = _cur_size > 0;
            }
            else
            {
                // 恰好等于上限允许写入；只有严格超过时才在写入前滚动。
                need_rotation = _cur_size > _max_size || len > _max_size - _cur_size;
            }

            if (need_rotation)
            {
                SinkResult rotate_result = rotate_locked(len);
                if (!rotate_result.ok())
                {
                    return rotate_result;
                }
            }
            return write_record_locked(data.data(), len);
        }

        SinkResult flush() override
        {
            std::lock_guard<std::mutex> lock(_mtx);
            if (!_ofs.is_open())
            {
                return closed_result_locked();
            }
            return flush_locked();
        }

        bool isOpen() const
        {
            std::lock_guard<std::mutex> lock(_mtx);
            return _ofs.is_open();
        }

        SinkResult openError() const { return _open_error; }

        std::string path() const
        {
            std::lock_guard<std::mutex> lock(_mtx);
            return _pathname;
        }

        size_t currentSize() const
        {
            std::lock_guard<std::mutex> lock(_mtx);
            return _cur_size;
        }

        size_t maxSize() const noexcept { return _max_size; }

    private:
        std::string createfilename()
        {
            static std::atomic<unsigned long long> seq{0};
            const unsigned long long current =
                seq.fetch_add(1, std::memory_order_relaxed);
            return sink_detail::make_roll_filename(_basename, time(nullptr), current);
        }

        SinkResult closed_result_locked() const
        {
            if (!_open_error.ok())
            {
                return _open_error;
            }
            return SinkResult::failure(SinkErrorCode::NotOpen,
                                       "RollfileSink is not open: " + _pathname);
        }

        SinkResult flush_locked()
        {
            errno = 0;
            _ofs.flush();
            const int error_number = errno;
            if (!_ofs.good())
            {
                _ofs.clear();
                return SinkResult::failure(
                    SinkErrorCode::FlushFailed,
                    sink_detail::error_message("roll file flush failed", _pathname, error_number),
                    error_number);
            }
            return SinkResult::success();
        }

        // 失败时保持旧文件流、旧路径和旧大小不变；成功后才提交新文件。
        SinkResult rotate_locked(size_t incoming_len)
        {
            // 先刷新旧文件，避免关闭时才发现旧数据未写出而破坏状态。
            SinkResult flush_result = flush_locked();
            if (!flush_result.ok())
            {
                return flush_result;
            }

            for (int attempt = 0; attempt < 1024; ++attempt)
            {
                std::string next_path = createfilename();
                utility::File::createDirectory(utility::File::path(next_path));
                errno = 0;
                std::ofstream next(next_path, std::ios::binary | std::ios::app);
                if (!next.is_open())
                {
                    const int error_number = errno;
                    return SinkResult::failure(
                        SinkErrorCode::RotationFailed,
                        sink_detail::error_message("roll rotation open failed", next_path,
                                                   error_number),
                        error_number);
                }

                const size_t next_size = sink_detail::existing_file_size(next_path);
                const bool oversized = incoming_len > _max_size;
                const bool fits_existing =
                    !oversized && next_size <= _max_size &&
                    incoming_len <= _max_size - next_size;
                if (next_size > 0 && !fits_existing)
                {
                    // 生成的文件名恰好已被占用且放不下新记录：换下一个序号，
                    // 不覆盖也不把新记录混入原有文件。
                    next.close();
                    continue;
                }

                std::ofstream old = std::move(_ofs);
                _ofs = std::move(next);
                _pathname = std::move(next_path);
                _cur_size = next_size;
                if (old.is_open())
                {
                    old.close();
                }
                return SinkResult::success();
            }

            return SinkResult::failure(
                SinkErrorCode::RotationFailed,
                "roll rotation exhausted filename attempts for " + _basename);
        }

        SinkResult write_record_locked(const char *data, size_t len)
        {
            errno = 0;
            _ofs.write(data, static_cast<std::streamsize>(len));
            const int error_number = errno;
            if (!_ofs.good())
            {
                _ofs.clear();
                return SinkResult::failure(
                    SinkErrorCode::WriteFailed,
                    sink_detail::error_message("roll file write failed", _pathname, error_number),
                    error_number);
            }
            // 只在写入成功后更新跟踪大小，失败时保持旧值。
            if (len > std::numeric_limits<size_t>::max() - _cur_size)
            {
                _cur_size = std::numeric_limits<size_t>::max();
            }
            else
            {
                _cur_size += len;
            }
            return SinkResult::success();
        }

    private:
        // 通过基础文件名+时间戳+序号+.log来命名
        std::string _basename; // 文件基础名
        std::string _pathname; // 当前文件路径
        std::ofstream _ofs;
        size_t _max_size; // 最大文件大小
        size_t _cur_size{0}; // 当前文件大小
        SinkResult _open_error;
        mutable std::mutex _mtx;
    };

    // 滚动文件落地（按时间滚动）
    class RollbytimefileSink : public LogSink
    {
    public:
        using ptr = std::shared_ptr<RollbytimefileSink>;

        // 构造时传入文件名与滚动的秒级间隔，打开失败通过状态和返回值上报。
        explicit RollbytimefileSink(std::string basename, time_t roll_interval)
            : _basename(std::move(basename)), _roll_interval(roll_interval)
        {
            _pathname = createfilename();
            utility::File::createDirectory(utility::File::path(_pathname));
            errno = 0;
            _ofs.open(_pathname, std::ios::binary | std::ios::app);
            if (!_ofs.is_open())
            {
                const int error_number = errno;
                _open_error = SinkResult::failure(
                    SinkErrorCode::OpenFailed,
                    sink_detail::error_message("failed to open RollbytimefileSink", _pathname,
                                               error_number),
                    error_number);
                return;
            }
            _last_roll_time = time(nullptr);
        }

        SinkResult log(std::string_view data, size_t len) override
        {
            if (!sink_detail::valid_record_length(data, len))
            {
                return SinkResult::failure(SinkErrorCode::InvalidArgument,
                                           "invalid rollbytime sink record length");
            }

            std::lock_guard<std::mutex> lock(_mtx);
            if (!_ofs.is_open())
            {
                return closed_result_locked();
            }
            if (len == 0)
            {
                return SinkResult::success();
            }

            const time_t now = time(nullptr);
            if (now - _last_roll_time >= _roll_interval)
            {
                SinkResult rotate_result = rotate_locked(now);
                if (!rotate_result.ok())
                {
                    return rotate_result;
                }
            }
            return write_record_locked(data.data(), len);
        }

        SinkResult flush() override
        {
            std::lock_guard<std::mutex> lock(_mtx);
            if (!_ofs.is_open())
            {
                return closed_result_locked();
            }
            return flush_locked();
        }

        bool isOpen() const
        {
            std::lock_guard<std::mutex> lock(_mtx);
            return _ofs.is_open();
        }

        SinkResult openError() const { return _open_error; }

        std::string path() const
        {
            std::lock_guard<std::mutex> lock(_mtx);
            return _pathname;
        }

    private:
        std::string createfilename()
        {
            static std::atomic<unsigned long long> seq{0};
            const unsigned long long current =
                seq.fetch_add(1, std::memory_order_relaxed);
            return sink_detail::make_roll_filename(_basename, time(nullptr), current);
        }

        SinkResult closed_result_locked() const
        {
            if (!_open_error.ok())
            {
                return _open_error;
            }
            return SinkResult::failure(SinkErrorCode::NotOpen,
                                       "RollbytimefileSink is not open: " + _pathname);
        }

        SinkResult flush_locked()
        {
            errno = 0;
            _ofs.flush();
            const int error_number = errno;
            if (!_ofs.good())
            {
                _ofs.clear();
                return SinkResult::failure(
                    SinkErrorCode::FlushFailed,
                    sink_detail::error_message("rollbytime file flush failed", _pathname,
                                               error_number),
                    error_number);
            }
            return SinkResult::success();
        }

        // 失败时保持旧文件流和旧路径不变；成功后才提交新文件并更新时间。
        SinkResult rotate_locked(time_t now)
        {
            SinkResult flush_result = flush_locked();
            if (!flush_result.ok())
            {
                return flush_result;
            }

            std::string next_path = createfilename();
            utility::File::createDirectory(utility::File::path(next_path));
            errno = 0;
            std::ofstream next(next_path, std::ios::binary | std::ios::app);
            if (!next.is_open())
            {
                const int error_number = errno;
                return SinkResult::failure(
                    SinkErrorCode::RotationFailed,
                    sink_detail::error_message("rollbytime rotation open failed", next_path,
                                               error_number),
                    error_number);
            }

            std::ofstream old = std::move(_ofs);
            _ofs = std::move(next);
            _pathname = std::move(next_path);
            _last_roll_time = now;
            if (old.is_open())
            {
                old.close();
            }
            return SinkResult::success();
        }

        SinkResult write_record_locked(const char *data, size_t len)
        {
            errno = 0;
            _ofs.write(data, static_cast<std::streamsize>(len));
            const int error_number = errno;
            if (!_ofs.good())
            {
                _ofs.clear();
                return SinkResult::failure(
                    SinkErrorCode::WriteFailed,
                    sink_detail::error_message("rollbytime file write failed", _pathname,
                                               error_number),
                    error_number);
            }
            return SinkResult::success();
        }

    private:
        // 通过基础文件名+时间戳+序号+.log来命名
        std::string _basename; // 文件基础名
        std::string _pathname; // 当前文件路径
        std::ofstream _ofs;
        time_t _roll_interval;      // 滚动时间间隔（秒）
        time_t _last_roll_time{0};  // 上次滚动时间
        SinkResult _open_error;
        mutable std::mutex _mtx;
    };

    // 工厂模式，通过指定创建不同的落地方式
    // 由于不同的落地模式有不同的参数数量，所以需要使用可变型参数
    class SinkFactory
    {
    public:
        template <typename Sinktype, typename... Args>
        static LogSink::ptr create(Args &&...args)
        {
            return std::make_shared<Sinktype>(std::forward<Args>(args)...);
        }
    };
}
