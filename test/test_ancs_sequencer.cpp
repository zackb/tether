#include <gtest/gtest.h>
#include <tether/bluetooth/ancs/notifications.hpp>
#include <tether/bluetooth/ancs/sequencer.hpp>

using namespace tether::bluetooth::ancs;

namespace {

    struct Harness {
        std::vector<std::vector<uint8_t>> writes;
        std::vector<std::pair<Request, Response>> completions;
        std::vector<std::pair<Request, std::string>> failures;
        bool write_succeeds = true;

        ControlPointSequencer make() {
            return ControlPointSequencer([this](const std::vector<uint8_t>& payload) {
                                             writes.push_back(payload);
                                             return write_succeeds;
                                         },
                                         [this](const Request& request, const Response& response) {
                                             completions.emplace_back(request, response);
                                         },
                                         [this](const Request& request, const std::string& reason) {
                                             failures.emplace_back(request, reason);
                                         });
        }
    };

    std::vector<uint8_t> notification_response(uint32_t uid, const std::string& app) {
        std::vector<uint8_t> out{0x00,
                                 static_cast<uint8_t>(uid & 0xff),
                                 static_cast<uint8_t>((uid >> 8) & 0xff),
                                 static_cast<uint8_t>((uid >> 16) & 0xff),
                                 static_cast<uint8_t>((uid >> 24) & 0xff)};
        out.push_back(0);
        out.push_back(static_cast<uint8_t>(app.size() & 0xff));
        out.push_back(static_cast<uint8_t>((app.size() >> 8) & 0xff));
        out.insert(out.end(), app.begin(), app.end());
        return out;
    }

    SourceEvent event_for(uint32_t uid, EventId event = EventId::Added, uint8_t flags = 0) {
        SourceEvent e;
        e.uid = uid;
        e.event = event;
        e.flags = flags;
        return e;
    }

} // namespace

// --- Request encoding ----------------------------------------------------

TEST(AncsSequencer, EncodesANotificationRequest) {
    Request request = build_notification_request(0x01020304, {NotificationAttributeId::AppIdentifier,
                                                              NotificationAttributeId::Message});

    ASSERT_GE(request.payload.size(), 8u);
    EXPECT_EQ(request.payload[0], 0x00);
    EXPECT_EQ(request.payload[1], 0x04) << "the UID is little-endian";
    EXPECT_EQ(request.payload[4], 0x01);
    EXPECT_EQ(request.payload[5], 0x00) << "AppIdentifier takes no length";
    EXPECT_EQ(request.payload[6], 0x03) << "Message follows immediately";
    // Message is length-capped, and the cap is what Phase 9 correlates against.
    EXPECT_EQ(request.payload[7] | (request.payload[8] << 8), MAX_BODY_LENGTH);
    EXPECT_EQ(request.attribute_ids, (std::vector<uint8_t>{0, 3}));
}

TEST(AncsSequencer, EncodesDateWithoutALength) {
    Request request = build_notification_request(
        1, {NotificationAttributeId::AppIdentifier, NotificationAttributeId::Date, NotificationAttributeId::Title});

    // 0x00 command, four UID bytes, then the attribute ids.
    EXPECT_EQ(request.payload[5], 0x00) << "AppIdentifier takes no length";
    EXPECT_EQ(request.payload[6], 0x05) << "Date follows immediately";
    EXPECT_EQ(request.payload[7], 0x01) << "Date takes no length either";
    EXPECT_EQ(request.payload[8] | (request.payload[9] << 8), MAX_TITLE_LENGTH);
    EXPECT_EQ(request.attribute_ids, (std::vector<uint8_t>{0, 5, 1}));
}

TEST(AncsSequencer, EncodesAnAppRequest) {
    Request request = build_app_request("com.apple.MobileSMS");

    EXPECT_EQ(request.payload[0], 0x01);
    EXPECT_EQ(request.payload[request.payload.size() - 2], 0x00) << "the identifier is NUL-terminated";
    EXPECT_EQ(request.payload.back(), 0x00) << "DisplayName is the requested attribute";
}

TEST(AncsSequencer, EncodesAnActionRequest) {
    Request request = build_action_request(0x11223344, ActionId::Negative);

    EXPECT_EQ(request.payload[0], 0x02);
    EXPECT_EQ(request.payload.back(), 0x01);
    EXPECT_TRUE(request.attribute_ids.empty()) << "an action expects no response";
}

// --- Serialization -------------------------------------------------------

// Responses carry no request identifier, so two in flight cannot be told apart
// and one notification's attributes would be attached to another.
TEST(AncsSequencer, KeepsExactlyOneRequestInFlight) {
    Harness harness;
    auto sequencer = harness.make();

    sequencer.submit(build_notification_request(1, {NotificationAttributeId::AppIdentifier}));
    sequencer.submit(build_notification_request(2, {NotificationAttributeId::AppIdentifier}));
    sequencer.submit(build_notification_request(3, {NotificationAttributeId::AppIdentifier}));
    sequencer.tick(0);

    EXPECT_EQ(harness.writes.size(), 1u);
    EXPECT_EQ(sequencer.queued(), 2u);
    EXPECT_TRUE(sequencer.in_flight());

    auto bytes = notification_response(1, "com.example.one");
    sequencer.on_data_source(bytes.data(), bytes.size(), 1);

    EXPECT_EQ(harness.completions.size(), 1u);
    EXPECT_EQ(harness.completions[0].first.uid, 1u);
    EXPECT_EQ(harness.writes.size(), 2u) << "the next request starts as soon as the first completes";
}

TEST(AncsSequencer, MatchesEachResponseToItsOwnRequest) {
    Harness harness;
    auto sequencer = harness.make();

    sequencer.submit(build_notification_request(11, {NotificationAttributeId::AppIdentifier}));
    sequencer.submit(build_notification_request(22, {NotificationAttributeId::AppIdentifier}));
    sequencer.tick(0);

    auto first = notification_response(11, "com.example.first");
    sequencer.on_data_source(first.data(), first.size(), 1);
    auto second = notification_response(22, "com.example.second");
    sequencer.on_data_source(second.data(), second.size(), 2);

    ASSERT_EQ(harness.completions.size(), 2u);
    EXPECT_EQ(harness.completions[0].first.uid, 11u);
    EXPECT_EQ(harness.completions[0].second.attribute(0), "com.example.first");
    EXPECT_EQ(harness.completions[1].first.uid, 22u);
    EXPECT_EQ(harness.completions[1].second.attribute(0), "com.example.second");
}

// A late response to a timed-out request must not be credited to the request now
// in flight, which keeps waiting for its own answer.
TEST(AncsSequencer, ALateResponseDoesNotConsumeTheRequestInFlight) {
    Harness harness;
    auto sequencer = harness.make();

    sequencer.submit(build_notification_request(11, {NotificationAttributeId::AppIdentifier}));
    sequencer.submit(build_notification_request(22, {NotificationAttributeId::AppIdentifier}));
    sequencer.tick(0);

    // The phone does not answer for 11 in time, so it is failed and 22 goes out.
    sequencer.tick(REQUEST_TIMEOUT_SECONDS);
    ASSERT_EQ(harness.failures.size(), 1u);
    ASSERT_EQ(harness.writes.size(), 2u);

    // 11's answer turns up now, while 22 is the one in flight.
    auto late = notification_response(11, "com.example.first");
    sequencer.on_data_source(late.data(), late.size(), REQUEST_TIMEOUT_SECONDS + 1);
    EXPECT_TRUE(harness.completions.empty()) << "the stale answer is not 22's";
    EXPECT_TRUE(sequencer.in_flight()) << "22 keeps waiting";

    auto own = notification_response(22, "com.example.second");
    sequencer.on_data_source(own.data(), own.size(), REQUEST_TIMEOUT_SECONDS + 2);
    ASSERT_EQ(harness.completions.size(), 1u);
    EXPECT_EQ(harness.completions[0].first.uid, 22u);
    EXPECT_EQ(harness.completions[0].second.uid, 22u);
    EXPECT_FALSE(sequencer.in_flight());
}

// An action gets no Data Source response at all, so waiting for one would stall
// every queued request behind it for the full timeout.
TEST(AncsSequencer, DoesNotWaitForAResponseToAnAction) {
    Harness harness;
    auto sequencer = harness.make();

    sequencer.submit(build_action_request(5, ActionId::Positive));
    sequencer.submit(build_notification_request(6, {NotificationAttributeId::AppIdentifier}));
    sequencer.tick(0);

    EXPECT_EQ(harness.writes.size(), 2u);
    EXPECT_EQ(harness.completions.size(), 1u);
    EXPECT_TRUE(sequencer.in_flight()) << "the notification request is the one now waiting";
}

TEST(AncsSequencer, TimesOutARequestThatIsNeverAnswered) {
    Harness harness;
    auto sequencer = harness.make();

    sequencer.submit(build_notification_request(1, {NotificationAttributeId::AppIdentifier}));
    sequencer.submit(build_notification_request(2, {NotificationAttributeId::AppIdentifier}));
    sequencer.tick(0);
    ASSERT_EQ(harness.writes.size(), 1u);

    sequencer.tick(REQUEST_TIMEOUT_SECONDS - 1);
    EXPECT_TRUE(harness.failures.empty()) << "not yet due";

    sequencer.tick(REQUEST_TIMEOUT_SECONDS);
    ASSERT_EQ(harness.failures.size(), 1u);
    EXPECT_EQ(harness.failures[0].first.uid, 1u);
    EXPECT_EQ(harness.writes.size(), 2u) << "the queue must not stay wedged behind a lost response";
}

TEST(AncsSequencer, CountsAnswersCutShortUntilOneCompletes) {
    Harness harness;
    auto sequencer = harness.make();
    const auto full = notification_response(1, "com.apple.MobileSMS");
    const std::vector<uint8_t> first_fragment(full.begin(), full.begin() + 20);
    const auto request = [] { return build_notification_request(1, {NotificationAttributeId::AppIdentifier}); };

    int64_t now = 0;
    auto time_out = [&](bool partial) {
        sequencer.submit(request());
        sequencer.tick(now);
        if (partial)
            sequencer.on_data_source(first_fragment.data(), first_fragment.size(), now);
        now += REQUEST_TIMEOUT_SECONDS;
        sequencer.tick(now);
    };

    time_out(true);
    time_out(true);
    EXPECT_EQ(sequencer.cut_short(), 2);

    time_out(false);
    EXPECT_EQ(sequencer.cut_short(), 0) << "silence is not truncation";

    time_out(true);
    sequencer.submit(request());
    sequencer.tick(now);
    sequencer.on_data_source(full.data(), full.size(), now);
    EXPECT_EQ(sequencer.cut_short(), 0);
}

TEST(AncsSequencer, FailsARequestWhoseWriteIsRefused) {
    Harness harness;
    harness.write_succeeds = false;
    auto sequencer = harness.make();

    sequencer.submit(build_notification_request(1, {NotificationAttributeId::AppIdentifier}));
    sequencer.tick(0);

    EXPECT_EQ(harness.failures.size(), 1u);
    EXPECT_FALSE(sequencer.in_flight());
}

TEST(AncsSequencer, FailsTheRequestWhenItsResponseIsMalformed) {
    Harness harness;
    auto sequencer = harness.make();

    sequencer.submit(build_notification_request(1, {NotificationAttributeId::AppIdentifier}));
    sequencer.tick(0);

    std::vector<uint8_t> garbage{0x09, 0x09, 0x09};
    sequencer.on_data_source(garbage.data(), garbage.size(), 1);

    EXPECT_EQ(harness.failures.size(), 1u);
    EXPECT_TRUE(harness.completions.empty());
}

TEST(AncsSequencer, DropsEverythingOnReset) {
    Harness harness;
    auto sequencer = harness.make();

    sequencer.submit(build_notification_request(1, {NotificationAttributeId::AppIdentifier}));
    sequencer.submit(build_notification_request(2, {NotificationAttributeId::AppIdentifier}));
    sequencer.tick(0);
    sequencer.reset();

    EXPECT_FALSE(sequencer.in_flight());
    EXPECT_EQ(sequencer.queued(), 0u);

    // A response from the dead session must not be applied to anything.
    auto bytes = notification_response(1, "com.example.one");
    sequencer.on_data_source(bytes.data(), bytes.size(), 1);
    EXPECT_TRUE(harness.completions.empty());
}

TEST(AncsSequencer, BoundsTheQueue) {
    Harness harness;
    auto sequencer = harness.make();

    size_t accepted = 0;
    for (size_t i = 0; i < MAX_QUEUED_REQUESTS + 10; ++i) {
        if (sequencer.submit(
                build_notification_request(static_cast<uint32_t>(i), {NotificationAttributeId::AppIdentifier})))
            ++accepted;
    }
    EXPECT_EQ(accepted, MAX_QUEUED_REQUESTS) << "a notification burst must not grow the daemon without bound";
}

// --- Delivery rules ------------------------------------------------------

// iOS replays its backlog whenever the subscription comes up, and not in one
// batch. It belongs in the list, but popping it up would turn every reconnect
// into a burst of desktop popups.
TEST(AncsNotifications, ListsPreExistingWithoutAPopup) {
    NotificationRegistry registry;
    EXPECT_EQ(registry.classify(event_for(1, EventId::Added, FlagPreExisting)), Decision::Fetch);

    Notification backlog;
    backlog.app_id = "com.example.chat";
    backlog.pre_existing = true;
    EXPECT_FALSE(should_show_desktop_popup(backlog));
}

TEST(AncsNotifications, DedupesRepeatedAddedEvents) {
    NotificationRegistry registry;
    auto added = event_for(7);

    EXPECT_EQ(registry.classify(added), Decision::Fetch);
    registry.remember(added);
    EXPECT_EQ(registry.classify(added), Decision::Ignore) << "a replay of the same UID is not news";
}

// A modification is a genuine update — a call that became a missed call, a
// message that was edited — so dedupe must not swallow it.
TEST(AncsNotifications, NeverSuppressesAModification) {
    NotificationRegistry registry;
    auto added = event_for(7);
    registry.remember(added);

    EXPECT_EQ(registry.classify(event_for(7, EventId::Modified)), Decision::Fetch);
}

TEST(AncsNotifications, WithdrawsRemovedNotifications) {
    NotificationRegistry registry;
    auto added = event_for(7);
    registry.remember(added);

    EXPECT_EQ(registry.classify(event_for(7, EventId::Removed)), Decision::Withdraw);

    registry.forget(7);
    EXPECT_EQ(registry.classify(added), Decision::Fetch) << "the UID is free to be seen again";
}

TEST(AncsNotifications, DismissingClearsOnThePhoneExceptForCalls) {
    Notification reminder;
    reminder.category = CategoryId::Schedule;
    reminder.has_negative_action = true;
    EXPECT_TRUE(clears_on_dismiss(reminder));

    Notification call = reminder;
    call.category = CategoryId::IncomingCall;
    EXPECT_FALSE(clears_on_dismiss(call)) << "the negative action would decline the call";

    Notification connected = reminder;
    connected.category = CategoryId::ActiveCall;
    EXPECT_FALSE(clears_on_dismiss(connected)) << "the negative action would hang up the call";

    Notification missed = reminder;
    missed.category = CategoryId::MissedCall;
    EXPECT_TRUE(clears_on_dismiss(missed));

    Notification no_action;
    EXPECT_FALSE(clears_on_dismiss(no_action));
}

TEST(AncsNotifications, ClearableCoversThisSessionExceptLiveCalls) {
    NotificationRegistry registry;
    auto store = [&](uint32_t uid, CategoryId category, bool negative) {
        Notification n;
        n.uid = uid;
        n.category = category;
        n.has_negative_action = negative;
        n.title = std::to_string(uid);
        registry.store(n);
    };
    registry.begin_session();
    store(500, CategoryId::Other, true);
    registry.begin_session();
    for (uint32_t uid = 1; uid <= 80; ++uid)
        store(uid, CategoryId::Other, true);
    store(101, CategoryId::IncomingCall, true);
    store(102, CategoryId::ActiveCall, true);
    store(103, CategoryId::Other, false);

    const auto clearable = registry.clearable();
    ASSERT_EQ(clearable.size(), 80u) << "more than the 50 a client lists";
    EXPECT_EQ(clearable.front(), 1u);
    EXPECT_EQ(clearable.back(), 80u);

    EXPECT_EQ(registry.forget_stale(), std::vector<uint32_t>{500});
    EXPECT_EQ(registry.find(500), nullptr);
    EXPECT_EQ(registry.size(), 83u);
}

// MAP already delivers these with read state that stays in sync, so an ANCS
// popup would be the second copy of the same message.
TEST(AncsNotifications, SuppressesDesktopPopupsForMessages) {
    Notification messages;
    messages.app_id = "com.apple.MobileSMS";
    EXPECT_FALSE(should_show_desktop_popup(messages));

    Notification tether;
    tether.app_id = "net.jeedup.Tether";
    EXPECT_FALSE(should_show_desktop_popup(tether)) << "the app's tap-to-copy echoes this computer's clipboard";

    Notification other;
    other.app_id = "com.example.chat";
    EXPECT_TRUE(should_show_desktop_popup(other));

    Notification silent;
    silent.app_id = "com.example.chat";
    silent.silent = true;
    EXPECT_TRUE(should_show_desktop_popup(silent)) << "a muted phone still wants the notification on screen";
}

TEST(AncsNotifications, KeepsRecentNotificationsNewestFirst) {
    NotificationRegistry registry;
    for (uint32_t i = 1; i <= 3; ++i) {
        Notification n;
        n.uid = i;
        n.app_id = "com.example.app";
        registry.store(n);
    }

    auto recent = registry.recent();
    ASSERT_EQ(recent.size(), 3u);
    EXPECT_EQ(recent[0].uid, 3u);
    EXPECT_EQ(recent[2].uid, 1u);
}

TEST(AncsNotifications, ClearingForgetsEverything) {
    NotificationRegistry registry;
    Notification n;
    n.uid = 1;
    registry.store(n);
    registry.remember(event_for(1));

    registry.clear();
    EXPECT_EQ(registry.size(), 0u);
    EXPECT_EQ(registry.classify(event_for(1)), Decision::Fetch);
}
