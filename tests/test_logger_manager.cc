// =============================================================================
// test_logger_manager.cc — LoggerManager 并发与根日志器快照
// -----------------------------------------------------------------------------
// 总测什么：
//   §1 替换根日志器同时更新 _root_logger 与名称注册表，旧根被移除、同名冲突
//      时注册表仍与根指针一致。
//   §2 并发 rootLogger() 快照读取 + 根替换不会读到悬空/不一致状态。
//   §3 并发 addLogger 同名竞争只保留一个实例。
//   §4 日志宏每次调用只取一次根日志器快照：替换与日志并发时不丢消息。
// =============================================================================

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "log_system/lcz_log.h"

namespace {

class CaptureSink : public lcz::LogSink {
public:
    lcz::SinkResult log(std::string_view data, size_t len) override
    {
        std::lock_guard<std::mutex> lock(_mtx);
        if (len > 0)
            _data.append(data.data(), len);
        _calls.fetch_add(1, std::memory_order_relaxed);
        return {};
    }

    size_t calls() const { return _calls.load(std::memory_order_relaxed); }

private:
    std::mutex _mtx;
    std::string _data;
    std::atomic<size_t> _calls{0};
};

lcz::Logger::ptr make_sync_logger(const std::string &name,
                                  lcz::LogLevel::value level,
                                  const lcz::LogSink::ptr &sink)
{
    return std::make_shared<lcz::SyncLogger>(
        name,
        std::make_shared<lcz::Formatter>("%m"),
        level,
        std::vector<lcz::LogSink::ptr>{sink});
}

class RootRestoreGuard {
public:
    RootRestoreGuard() : _saved(lcz::getrootLogger()) {}
    ~RootRestoreGuard()
    {
        if (_saved)
            lcz::LoggerManager::getInstance().initRootLogger(_saved);
    }

private:
    lcz::Logger::ptr _saved;
};

}  // namespace

TEST(LoggerManagerTest, ReplaceRootLoggerUpdatesRegistryAndErasesOldRoot)
{
    RootRestoreGuard restore;
    auto &mgr = lcz::LoggerManager::getInstance();

    auto old_root = mgr.rootLogger();
    ASSERT_NE(nullptr, old_root);
    const std::string old_name = old_root->getLogger();

    auto sink = std::make_shared<CaptureSink>();
    auto first = make_sync_logger("mgr_replace_first", lcz::LogLevel::value::DEBUG, sink);

    mgr.replaceRootLogger(first);
    EXPECT_EQ(first.get(), mgr.rootLogger().get());
    EXPECT_EQ(first.get(), mgr.getLogger("mgr_replace_first").get());
    EXPECT_EQ(nullptr, mgr.getLogger(old_name));

    auto second = make_sync_logger("mgr_replace_second", lcz::LogLevel::value::INFO, sink);
    mgr.replaceRootLogger(second);
    EXPECT_EQ(second.get(), mgr.rootLogger().get());
    EXPECT_EQ(second.get(), mgr.getLogger("mgr_replace_second").get());
    EXPECT_EQ(nullptr, mgr.getLogger("mgr_replace_first"));

    // initRootLogger 走同一条路径
    mgr.initRootLogger(first);
    EXPECT_EQ(first.get(), mgr.rootLogger().get());
    EXPECT_EQ(first.get(), mgr.getLogger("mgr_replace_first").get());
    EXPECT_EQ(nullptr, mgr.getLogger("mgr_replace_second"));
}

TEST(LoggerManagerTest, RootReplacementWithSameNameKeepsRegistryConsistent)
{
    RootRestoreGuard restore;
    auto &mgr = lcz::LoggerManager::getInstance();

    auto sink = std::make_shared<CaptureSink>();
    auto existing = make_sync_logger("mgr_collision", lcz::LogLevel::value::DEBUG, sink);
    mgr.addLogger(existing);
    ASSERT_EQ(existing.get(), mgr.getLogger("mgr_collision").get());

    auto replacement = make_sync_logger("mgr_collision", lcz::LogLevel::value::INFO, sink);
    mgr.replaceRootLogger(replacement);

    EXPECT_EQ(replacement.get(), mgr.rootLogger().get());
    EXPECT_EQ(replacement.get(), mgr.getLogger("mgr_collision").get());
}

TEST(LoggerManagerTest, ConcurrentRootReplacementAndSnapshotReads)
{
    RootRestoreGuard restore;
    auto &mgr = lcz::LoggerManager::getInstance();
    auto sink = std::make_shared<CaptureSink>();
    auto logger_a = make_sync_logger("mgr_race_a", lcz::LogLevel::value::INFO, sink);
    auto logger_b = make_sync_logger("mgr_race_b", lcz::LogLevel::value::INFO, sink);

    mgr.replaceRootLogger(logger_a);

    std::atomic<bool> stop{false};
    std::atomic<int> invalid{0};
    std::vector<std::thread> readers;
    constexpr int kReaders = 4;
    readers.reserve(kReaders);
    for (int i = 0; i < kReaders; ++i) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                auto snapshot = mgr.rootLogger();
                if (!snapshot) {
                    invalid.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const std::string name = snapshot->getLogger();
                if (name != "mgr_race_a" && name != "mgr_race_b")
                    invalid.fetch_add(1, std::memory_order_relaxed);

                auto macro_snapshot = lcz::getrootLogger();
                if (!macro_snapshot)
                    invalid.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (int i = 0; i < 2000; ++i) {
        if (i % 2 == 0)
            mgr.replaceRootLogger(logger_b);
        else
            mgr.replaceRootLogger(logger_a);
    }
    stop.store(true);
    for (auto &t : readers)
        t.join();

    auto final_root = mgr.rootLogger();
    ASSERT_NE(nullptr, final_root);
    EXPECT_EQ(final_root.get(), mgr.getLogger(final_root->getLogger()).get());
    EXPECT_EQ(0, invalid.load());
}

TEST(LoggerManagerTest, AddLoggerConcurrentDuplicateKeepsSingleInstance)
{
    auto &mgr = lcz::LoggerManager::getInstance();
    constexpr int kThreads = 8;
    const std::string name = "mgr_dup_atomic";

    std::vector<lcz::Logger::ptr> created(kThreads);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i]() {
            auto sink = std::make_shared<CaptureSink>();
            created[i] = make_sync_logger(name, lcz::LogLevel::value::DEBUG, sink);
            ready.fetch_add(1);
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            mgr.addLogger(created[i]);
        });
    }

    while (ready.load(std::memory_order_acquire) < kThreads)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (auto &t : threads)
        t.join();

    auto winner = mgr.getLogger(name);
    ASSERT_NE(nullptr, winner);
    int matches = 0;
    for (const auto &logger : created) {
        if (logger.get() == winner.get())
            ++matches;
    }
    EXPECT_EQ(1, matches);
}

TEST(LoggerManagerTest, MacroLogsEveryCallUnderConcurrentRootReplacement)
{
    RootRestoreGuard restore;
    auto &mgr = lcz::LoggerManager::getInstance();

    auto sink_a = std::make_shared<CaptureSink>();
    auto sink_b = std::make_shared<CaptureSink>();
    auto logger_a = make_sync_logger("mgr_macro_a", lcz::LogLevel::value::DEBUG, sink_a);
    auto logger_b = make_sync_logger("mgr_macro_b", lcz::LogLevel::value::DEBUG, sink_b);

    mgr.replaceRootLogger(logger_a);

    std::atomic<bool> stop{false};
    std::thread writer([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            mgr.replaceRootLogger(logger_a);
            mgr.replaceRootLogger(logger_b);
        }
    });

    constexpr int kReaders = 4;
    constexpr int kPerReader = 2000;
    std::vector<std::thread> readers;
    readers.reserve(kReaders);
    for (int i = 0; i < kReaders; ++i) {
        readers.emplace_back([]() {
            for (int j = 0; j < kPerReader; ++j)
                LCZ_INFO("macro-snapshot-probe");
        });
    }
    for (auto &t : readers)
        t.join();
    stop.store(true);
    writer.join();

    const size_t total_calls = sink_a->calls() + sink_b->calls();
    EXPECT_EQ(static_cast<size_t>(kReaders * kPerReader), total_calls);
}
