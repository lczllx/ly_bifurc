/*
异步工作器
1.双缓冲区
2.互斥锁
3.条件变量
4.回调函数 针对缓冲区中数据的处理接口-外界传入一个函数，告诉异步工作器如何处理

生命周期：
- Running: push 可接收消息
- Stopping: 停止接收新消息；消费者继续排空已接收数据
- Stopped: 消费者已退出，所有已接收数据均已交给回调
*/
#pragma once
#include<functional>
#include <condition_variable>
#include <memory>
#include<mutex>
#include<atomic>
#include<thread>
#include "buffer.hpp"

namespace lcz
{
     enum class AsyncType//异步工作类型
    {
      ASYNC_SAFE,//安全状态，缓冲区达到硬容量上限时阻塞生产者，避免资源耗尽
      ASYNC_UNSAFE//非阻塞，缓冲区达到硬容量上限时直接拒绝
    };

    enum class PushResult
    {
        Accepted,
        Stopped,
        MessageTooLarge,
        BufferFull,
        InvalidArgument
    };

    using Functor = std::function<void (Buffer &)>;//无返回值，传入buffer引用对象

    class AsyncLooper
    {
        public:
        using ptr = std::shared_ptr<AsyncLooper>;

        AsyncLooper(const Functor &func,
                    AsyncType type = lcz::AsyncType::ASYNC_SAFE,
                    size_t max_buffer_size = MAX_BUFFER_SIZE)
            : _callback(func),
              _looper_type(type),
              _pro_buf(max_buffer_size),
              _con_buf(max_buffer_size),
              _state(LifecycleState::Running),
              _thread([this]() { threadentry(); })
        {}

        ~AsyncLooper() { stop(); }

        // Push 返回值与停止状态在同一把锁下线性化；返回 Accepted 的消息一定会被回调消费。
        PushResult push(std::string_view data, size_t len)
        {
            std::unique_lock<std::mutex> lock(_mutex);

            if (_state != LifecycleState::Running)
            {
                return PushResult::Stopped;
            }
            if (len > data.size())
            {
                return PushResult::InvalidArgument;
            }
            if (len == 0)
            {
                return PushResult::Accepted;
            }
            if (len > _pro_buf.max_capacity())
            {
                return PushResult::MessageTooLarge;
            }

            if (_looper_type == AsyncType::ASYNC_SAFE)
            {
                // 唤醒后必须重新检查状态：停止时不能在已停止的 looper 上继续入队。
                _cond_pro.wait(lock, [this, len]() {
                    return _state != LifecycleState::Running || _pro_buf.can_append(len);
                });
                if (_state != LifecycleState::Running)
                {
                    return PushResult::Stopped;
                }
            }
            else if (!_pro_buf.can_append(len))
            {
                return PushResult::BufferFull;
            }

            BufferPushResult result = _pro_buf.push(data, len);
            if (result == BufferPushResult::MessageTooLarge)
            {
                return PushResult::MessageTooLarge;
            }
            if (result != BufferPushResult::Accepted)
            {
                return PushResult::InvalidArgument;
            }
            ++_accepted_seq;
            _cond_con.notify_one();
            return PushResult::Accepted;
        }

        PushResult push(std::string_view data)
        {
            return push(data, data.size());
        }

        // 队列 Drain：等待调用时刻之前所有返回 Accepted 的消息完成回调处理。
        // 不等待调用之后新 push 的消息，也不代表 Sink 已执行 flush；可与 push()/stop() 并发调用。
        void drain()
        {
            std::unique_lock<std::mutex> lock(_mutex);
            const size_t boundary = _accepted_seq;
            _cond_drain.wait(lock, [this, boundary]() {
                return _delivered_seq >= boundary;
            });
        }

        // 幂等：并发/重复调用会等待同一次停止完成；返回时消费者已排空所有已接收消息。
        void stop()
        {
            std::call_once(_stop_once, [this]() {
                {
                    std::unique_lock<std::mutex> lock(_mutex);
                    if (_state == LifecycleState::Running)
                    {
                        _state = LifecycleState::Stopping;
                    }
                    _cond_pro.notify_all();
                    _cond_con.notify_all();
                    _cond_drain.notify_all();
                }
                _thread.request_stop();
                if (_thread.joinable())
                {
                    _thread.join();
                }
                std::unique_lock<std::mutex> lock(_mutex);
                _state = LifecycleState::Stopped;
                _cond_drain.notify_all();
            });
        }

       private:
        enum class LifecycleState
        {
            Running,
            Stopping,
            Stopped
        };

       // 消费线程：只在互斥锁内等待与交换缓冲区，回调与 Sink I/O 在锁外执行。
       void threadentry()
       {
           for (;;)
           {
               size_t batch_end_seq = 0;
               {
                   std::unique_lock<std::mutex> lock(_mutex);
                   _cond_con.wait(lock, [this]() {
                       return _state != LifecycleState::Running || !_pro_buf.empty();
                   });

                   if (_pro_buf.empty())
                   {
                       if (_state != LifecycleState::Running)
                       {
                           _delivered_seq = _accepted_seq;
                           _cond_drain.notify_all();
                           break;
                       }
                       continue;
                   }

                   // 交换后：_pro_buf 是空闲缓冲（已 reset），_con_buf 是本批数据。
                   // 消费者独占 _con_buf，生产者在锁内独占 _pro_buf。
                   _pro_buf.swap(_con_buf);
                   batch_end_seq = _accepted_seq;

                   // 生产者现在可以使用交换后得到的空闲缓冲区。
                   _cond_pro.notify_all();
               }

               _callback(_con_buf);

               // 回调完成后再清空；下一次交换在锁内发生，保证该缓冲不会被生产者提前复用。
               _con_buf.reset();
               {
                   std::unique_lock<std::mutex> lock(_mutex);
                   if (batch_end_seq > _delivered_seq)
                   {
                       _delivered_seq = batch_end_seq;
                   }
                   _cond_drain.notify_all();
               }
           }
       }
       private:
       Functor _callback;//具体对缓冲区数据进行处理的回调函数，由异步工作器使用者传入


        private:
        AsyncType _looper_type;
        Buffer _pro_buf;//生产缓冲区
        Buffer _con_buf;//消费缓冲区
        std::mutex _mutex;//互斥锁
        std::condition_variable _cond_pro;//生产者等待队列条件变量
        std::condition_variable _cond_con;//消费者等待队列条件变量
        std::condition_variable _cond_drain;//队列 Drain 等待条件变量
        LifecycleState _state;//生命周期状态，由 _mutex 保护
        size_t _accepted_seq{0}; // 已接受消息序号（_mutex 保护）
        size_t _delivered_seq{0}; // 已完成回调消息序号（_mutex 保护）
        std::once_flag _stop_once;
        std::jthread _thread;//异步工作器对应的工作线程
    };
}
