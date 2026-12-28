/*实现异步日志缓冲区*/
#pragma once
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <iostream>
#include <string_view>
#include <vector>
#include "utility.hpp"

namespace lcz
{
    inline constexpr size_t DEFAULT_BUFFER_SIZE = 1 * 1024 * 1024;   // 初始缓冲区大小 1MB
    inline constexpr size_t THRESHOLD_BUFFER_SIZE = 3 * 1024 * 1024; // 缓冲区扩容阈值 3MB
    inline constexpr size_t INCREMENT_BUF_SIZE = 1 * 1024 * 1024;    // 超过阈值后每次扩容 1MB
    inline constexpr size_t MAX_BUFFER_SIZE = 4 * 1024 * 1024;       // 单个 Buffer 的硬容量上限 4MB

    enum class BufferPushResult
    {
        Accepted,
        MessageTooLarge,
        InvalidArgument
    };

    class Buffer                                // 线性缓冲区
    {
    public:
        Buffer() : Buffer(DEFAULT_BUFFER_SIZE, MAX_BUFFER_SIZE) {}

        // 指定硬容量上限，初始容量取 min(DEFAULT_BUFFER_SIZE, max_capacity)
        explicit Buffer(size_t max_capacity)
            : Buffer(std::min(DEFAULT_BUFFER_SIZE, max_capacity), max_capacity)
        {}

        Buffer(size_t initial_capacity, size_t max_capacity)
            : _buf(std::min(initial_capacity, max_capacity)),
              _write_pos(0),
              _read_pos(0),
              _max_capacity(max_capacity)
        {}

        // 向缓冲区写入数据。校验全部在修改状态前完成，失败不会留下半写状态。
        BufferPushResult push(std::string_view data, size_t len)
        {
            if (len > data.size())
            {
                return BufferPushResult::InvalidArgument;
            }
            if (len == 0)
            {
                return BufferPushResult::Accepted;
            }
            if (!can_append(len))
            {
                return BufferPushResult::MessageTooLarge;
            }

            const size_t needed = _write_pos + len; // can_append 已保证不溢出
            ensure_capacity(needed);
            std::copy_n(data.data(), len, _buf.data() + _write_pos);
            _write_pos = needed;
            return BufferPushResult::Accepted;
        }

        BufferPushResult push(std::string_view data)
        {
            return push(data, data.size());
        }

        // 是否还能追加 len 字节而不超过硬容量上限（溢出安全）
        bool can_append(size_t len) const
        {
            return _write_pos <= _max_capacity &&
                   len <= _max_capacity - _write_pos;
        }

        // 返回可读数据起始地址
        std::string_view begin() const
        {
            const size_t len = abletoreadlen();
            return len == 0 ? std::string_view{} : std::string_view(_buf.data() + _read_pos, len);
        }

        // 返回当前已分配容量下的可写长度
        size_t abletowritelen() const
        {
            return (_buf.size() - _write_pos);
        }

        // 返回可读数据的长度
        size_t abletoreadlen() const
        {
            return (_write_pos - _read_pos);
        }

        // 返回硬容量上限
        size_t max_capacity() const
        {
            return _max_capacity;
        }

        // 返回当前分配容量
        size_t capacity() const
        {
            return _buf.size();
        }

        size_t size() const
        {
            return abletoreadlen();
        }

        void movereader(size_t len)
        {
            assert(len <= abletoreadlen());
            _read_pos += len;
        }

        // 返回移动读写位置
        std::string_view readpos() const
        {
            const size_t len = abletoreadlen();
            return len == 0 ? std::string_view{} : std::string_view(_buf.data() + _read_pos, len);
        }

        std::string_view writepos() const
        {
            const size_t len = abletowritelen();
            return len == 0 ? std::string_view{} : std::string_view(_buf.data() + _write_pos, len);
        }

        // 初始化缓冲区（保留已分配容量，供复用）
        void reset()
        {
            _write_pos = 0;
            _read_pos = 0;
        }

        // 交换缓冲区
        void swap(Buffer &buf)
        {
            _buf.swap(buf._buf); // 交换的是地址
            std::swap(_read_pos, buf._read_pos);
            std::swap(_write_pos, buf._write_pos);
            std::swap(_max_capacity, buf._max_capacity);
        }

        bool empty() const
        {
            return _write_pos == _read_pos;
        }

        /*检查缓冲区是否已达硬容量上限 */
        bool full() const
        {
            return !can_append(1);
        }

    private:
        // 对空间进行动态扩容，target 不超过 _max_capacity 且不小于 needed
        void ensure_capacity(size_t needed)
        {
            if (_buf.size() >= needed)
            {
                return;
            }

            size_t target = _buf.size();
            size_t growth = (target < THRESHOLD_BUFFER_SIZE) ? target : INCREMENT_BUF_SIZE;
            if (growth > _max_capacity - target)
            {
                target = _max_capacity;
            }
            else
            {
                target += growth;
            }
            if (target < needed)
            {
                target = needed;
            }
            _buf.resize(target);
        }

    private:
        std::vector<char> _buf;
        size_t _write_pos; // 当前可读写位置
        size_t _read_pos;  // 当前可读位置
        size_t _max_capacity; // 硬容量上限（字节）
    };
}
