#include <gtest/gtest.h>
#include <tether/outbox.hpp>

using tether::Outbox;
using namespace std::chrono_literals;

namespace {
    Outbox::Entry entry(const std::string& path, Outbox::Clock::time_point at = Outbox::Clock::now()) {
        return {path, "op-" + path, at};
    }
} // namespace

TEST(OutboxTest, TakeReturnsOnlyThatPhoneOldestFirst) {
    Outbox outbox;
    outbox.push("phone", entry("a"));
    outbox.push("other", entry("x"));
    outbox.push("phone", entry("b"));

    const auto taken = outbox.take("phone");
    ASSERT_EQ(taken.size(), 2u);
    EXPECT_EQ(taken[0].path, "a");
    EXPECT_EQ(taken[1].path, "b");
    EXPECT_EQ(outbox.size("phone"), 0u);
    EXPECT_EQ(outbox.size("other"), 1u);
    EXPECT_TRUE(outbox.take("phone").empty());
}

TEST(OutboxTest, RequeueGoesBeforeNewerFiles) {
    Outbox outbox;
    outbox.push("phone", entry("a"));
    outbox.push("phone", entry("b"));
    auto taken = outbox.take("phone");
    outbox.push("phone", entry("c")); // queued while the flush ran
    outbox.requeue_front("phone", {taken[1]});

    const auto again = outbox.take("phone");
    ASSERT_EQ(again.size(), 2u);
    EXPECT_EQ(again[0].path, "b");
    EXPECT_EQ(again[1].path, "c");
}

TEST(OutboxTest, ExpireDropsOnlyOldEntries) {
    Outbox outbox(10s);
    const auto now = Outbox::Clock::now();
    outbox.push("phone", entry("old", now - 11s));
    outbox.push("phone", entry("new", now - 1s));
    outbox.push("other", entry("older", now - 20s));

    const auto expired = outbox.expire(now);
    ASSERT_EQ(expired.size(), 2u);
    EXPECT_EQ(outbox.size("phone"), 1u);
    EXPECT_EQ(outbox.size("other"), 0u);
    EXPECT_EQ(outbox.take("phone")[0].path, "new");
}
