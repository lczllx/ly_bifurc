// =============================================================================
// test_buffer.cc — Buffer 容量边界、溢出安全与读写状态
// -----------------------------------------------------------------------------
// 总测什么：
//   Buffer 的硬容量上限、精确边界、拒绝超限时不留下半写状态、长度参数校验、
//   溢出安全的 can_append / 扩容计算，以及 reset/swap 后状态一致。
// =============================================================================

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "log_system/buffer.hpp"

namespace {

using lcz::Buffer;
using lcz::BufferPushResult;

std::string view_to_string(std::string_view sv)
{
    return std::string(sv.data(), sv.size());
}

}  // namespace

TEST(BufferTest, EmptyBufferViewsAreSafe)
{
    Buffer buf(16, 16);

    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(0u, buf.size());
    EXPECT_EQ(0u, buf.abletoreadlen());
    EXPECT_EQ(16u, buf.abletowritelen());
    EXPECT_TRUE(buf.begin().empty());
    EXPECT_TRUE(buf.readpos().empty());
    EXPECT_FALSE(buf.full());

    Buffer clamped(32, 8);
    EXPECT_EQ(8u, clamped.max_capacity());
    EXPECT_EQ(8u, clamped.capacity());

    Buffer zero(0, 0);
    EXPECT_TRUE(zero.empty());
    EXPECT_TRUE(zero.full());
    EXPECT_TRUE(zero.begin().empty());
    EXPECT_TRUE(zero.writepos().empty());
    EXPECT_FALSE(zero.can_append(1));
    EXPECT_EQ(BufferPushResult::MessageTooLarge, zero.push("x"));
}

TEST(BufferTest, PushAndReadBackAtExactCapacity)
{
    Buffer buf(4, 4);

    EXPECT_EQ(BufferPushResult::Accepted, buf.push("abc"));
    EXPECT_EQ(3u, buf.size());
    EXPECT_EQ("abc", view_to_string(buf.begin()));
    EXPECT_EQ("abc", view_to_string(buf.readpos()));
    EXPECT_FALSE(buf.empty());
    EXPECT_FALSE(buf.full());

    EXPECT_EQ(BufferPushResult::Accepted, buf.push("d"));
    EXPECT_EQ(4u, buf.size());
    EXPECT_EQ("abcd", view_to_string(buf.begin()));
    EXPECT_TRUE(buf.full());

    // 超限拒绝且不截断、不改变已有内容
    EXPECT_EQ(BufferPushResult::MessageTooLarge, buf.push("e"));
    EXPECT_EQ(4u, buf.size());
    EXPECT_EQ("abcd", view_to_string(buf.begin()));
    EXPECT_FALSE(buf.can_append(1));

    buf.reset();
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(0u, buf.size());
    EXPECT_EQ(4u, buf.capacity());
    EXPECT_FALSE(buf.full());
    EXPECT_EQ(BufferPushResult::Accepted, buf.push("xy"));
    EXPECT_EQ("xy", view_to_string(buf.begin()));
}

TEST(BufferTest, GrowthStaysWithinHardLimit)
{
    Buffer buf(4, 10);

    EXPECT_EQ(BufferPushResult::Accepted, buf.push("abc"));
    EXPECT_EQ(BufferPushResult::Accepted, buf.push("def"));
    EXPECT_EQ(6u, buf.size());
    EXPECT_EQ("abcdef", view_to_string(buf.begin()));

    EXPECT_TRUE(buf.can_append(4));
    EXPECT_FALSE(buf.can_append(5));
    EXPECT_EQ(BufferPushResult::Accepted, buf.push("ghij"));
    EXPECT_EQ(10u, buf.size());
    EXPECT_EQ("abcdefghij", view_to_string(buf.begin()));
    EXPECT_TRUE(buf.full());

    EXPECT_EQ(BufferPushResult::MessageTooLarge, buf.push("k"));
    EXPECT_EQ(10u, buf.size());
    EXPECT_EQ("abcdefghij", view_to_string(buf.begin()));
}

TEST(BufferTest, InvalidLengthRejectedBeforeMutation)
{
    Buffer buf(8, 8);
    std::string_view data = "abc";

    EXPECT_EQ(BufferPushResult::InvalidArgument, buf.push(data, 4));
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(0u, buf.size());

    EXPECT_EQ(BufferPushResult::Accepted, buf.push(data, 0));
    EXPECT_TRUE(buf.empty());

    EXPECT_EQ(BufferPushResult::Accepted, buf.push(data, 2));
    EXPECT_EQ("ab", view_to_string(buf.begin()));
}

TEST(BufferTest, CanAppendIsOverflowSafe)
{
    constexpr size_t kMax = std::numeric_limits<size_t>::max();
    Buffer buf(4, 8);

    EXPECT_FALSE(buf.can_append(kMax));
    EXPECT_FALSE(buf.can_append(kMax - 1));
    EXPECT_EQ(BufferPushResult::Accepted, buf.push("ab"));
    EXPECT_FALSE(buf.can_append(kMax));
    EXPECT_FALSE(buf.can_append(kMax - 1));
    EXPECT_TRUE(buf.can_append(6));
    EXPECT_FALSE(buf.can_append(7));

    // huge len 先被 data.size() 校验拦下，不会进入容量算术
    EXPECT_EQ(BufferPushResult::InvalidArgument, buf.push("ab", kMax));

    Buffer huge(0, kMax);
    EXPECT_TRUE(huge.empty());
    EXPECT_TRUE(huge.can_append(kMax));
    EXPECT_EQ(BufferPushResult::Accepted, huge.push("z"));
    EXPECT_TRUE(huge.can_append(kMax - 1));
    EXPECT_FALSE(huge.can_append(kMax));
}

TEST(BufferTest, MoveReaderAdvancesReadPosition)
{
    Buffer buf(8, 8);
    EXPECT_EQ(BufferPushResult::Accepted, buf.push("abcdef"));
    buf.movereader(2);
    EXPECT_EQ(4u, buf.size());
    EXPECT_EQ("cdef", view_to_string(buf.begin()));
    EXPECT_EQ("cdef", view_to_string(buf.readpos()));
    EXPECT_EQ(BufferPushResult::Accepted, buf.push("gh"));
    EXPECT_EQ("cdefgh", view_to_string(buf.begin()));
    EXPECT_EQ(6u, buf.size());
}

TEST(BufferTest, SwapExchangesContentsAndLimits)
{
    Buffer a(4, 4);
    Buffer b(8, 16);
    EXPECT_EQ(BufferPushResult::Accepted, a.push("abcd"));
    EXPECT_EQ(BufferPushResult::Accepted, b.push("xy"));

    a.swap(b);

    EXPECT_EQ(16u, a.max_capacity());
    EXPECT_EQ(8u, a.capacity());
    EXPECT_EQ(2u, a.size());
    EXPECT_EQ("xy", view_to_string(a.begin()));
    EXPECT_FALSE(a.full());

    EXPECT_EQ(4u, b.max_capacity());
    EXPECT_EQ(4u, b.capacity());
    EXPECT_EQ(4u, b.size());
    EXPECT_EQ("abcd", view_to_string(b.begin()));
    EXPECT_TRUE(b.full());
}

TEST(BufferTest, IncrementalGrowthFromThresholdRespectsHardLimit)
{
    constexpr size_t kInitial = lcz::THRESHOLD_BUFFER_SIZE;
    constexpr size_t kMax = lcz::MAX_BUFFER_SIZE;
    Buffer buf(kInitial, kMax);

    std::string first_chunk(kInitial + 1, 'a');
    EXPECT_EQ(BufferPushResult::Accepted, buf.push(first_chunk));
    EXPECT_EQ(kInitial + 1, buf.size());
    EXPECT_EQ(kMax, buf.capacity());

    std::string tail(kMax - (kInitial + 1), 'b');
    EXPECT_EQ(BufferPushResult::Accepted, buf.push(tail));
    EXPECT_EQ(kMax, buf.size());
    EXPECT_TRUE(buf.full());

    EXPECT_EQ(BufferPushResult::MessageTooLarge, buf.push("z"));
    EXPECT_EQ(kMax, buf.size());
}
