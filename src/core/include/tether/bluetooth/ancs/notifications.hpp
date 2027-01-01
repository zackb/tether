#pragma once

#include "tether/bluetooth/ancs/protocol.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace tether::bluetooth::ancs {

    // A mirrored notification, as far as it has been resolved.
    struct Notification {
        uint32_t uid = 0;
        std::string app_id;
        // The app's display name once resolved; falls back to the identifier.
        std::string app_name;
        std::string title;
        std::string subtitle;
        std::string body;
        CategoryId category = CategoryId::Other;
        int64_t received = 0;
        bool silent = false;
        bool has_positive_action = false;
        bool has_negative_action = false;
        // Already on the phone when the subscription came up.
        bool pre_existing = false;
        uint64_t session = 0;
        // A local image of the app's icon, when one is cached and app icons are on.
        std::string icon_file;

        bool operator==(const Notification&) const = default;
    };

    // Whether a Source event should be resolved and shown.
    enum class Decision {
        Fetch,   // new or genuinely updated: ask for its attributes
        Ignore,  // a replay, or something deliberately not mirrored
        Withdraw // removed on the phone: drop the desktop copy
    };

    // Holds new notifications until what they show (the app's name, its icon) is ready or WAIT_SECONDS pass.
    class HeldPopups {
    public:
        static constexpr int64_t WAIT_SECONDS = 2;

        void hold(Notification notification, int64_t now);

        // Gives the notifications held for `app_id` their display name.
        void rename_app(const std::string& app_id, const std::string& name);

        // The notifications that are ready or have waited long enough, oldest first.
        std::vector<Notification> release(int64_t now, const std::function<bool(const Notification&)>& ready);

        // Everything held, oldest first (the session is ending).
        std::vector<Notification> release_all();

        // Forgets `uid` without releasing it (removed on the phone).
        void drop(uint32_t uid);

        bool empty() const { return held_.empty(); }

    private:
        struct Held {
            Notification notification;
            int64_t deadline;
        };
        std::vector<Held> held_;
    };

    // Replayed notifications waiting for room in the request queue. A replay can be several times longer than the
    // queue, and UIDs do not say which entries are recent, so every one has to be asked about eventually.
    class ReplayBacklog {
    public:
        void add(const SourceEvent& event) { waiting_[event.uid] = event; }
        // Forgets `uid` (removed on the phone, or being fetched already).
        void drop(uint32_t uid) { waiting_.erase(uid); }
        void clear() { waiting_.clear(); }
        bool empty() const { return waiting_.empty(); }
        // Removes and returns the waiting event with the highest UID.
        std::optional<SourceEvent> take();

    private:
        std::map<uint32_t, SourceEvent> waiting_;
    };

    // The run of additions right after subscribing, whether or not an earlier session kept copies of them.
    // iOS does not flag all of it pre-existing, but all of it is.
    class ReplayBurst {
    public:
        using Clock = std::chrono::steady_clock;
        // How soon the first addition must come, and the gap that ends the run.
        static constexpr auto START = std::chrono::seconds(10);
        static constexpr auto GAP = std::chrono::seconds(1);

        void start(Clock::time_point at);
        // Whether an addition arriving `at` belongs to the burst. Once it has ended, nothing does.
        bool contains(const SourceEvent& event, Clock::time_point at);

    private:
        bool active_ = false;
        bool seen_ = false;
        Clock::time_point started_{};
        Clock::time_point last_{};
    };

    // Applies the delivery rules that keep the desktop from being flooded.
    //
    // iOS replays every existing notification whenever the subscription comes
    // up, so the same notification arrives again after each reconnect. Dedupe is
    // on the notification UID, but a Modified event is a genuine update the user
    // should see, so it is never suppressed by having seen the UID before.
    class NotificationRegistry {
    public:
        Decision classify(const SourceEvent& event) const;

        void remember(const SourceEvent& event);
        void forget(uint32_t uid);
        void clear();
        void begin_session();
        uint64_t session() const { return session_; }

        // True when it replaced a copy from an earlier session: a replay iOS did not flag pre-existing.
        bool store(const Notification& notification);
        // Applies a display name resolved after the notifications were stored.
        void rename_app(const std::string& app_id, const std::string& name);
        const Notification* find(uint32_t uid) const;
        // UIDs from this session that dismissing would clear on the phone.
        std::vector<uint32_t> clearable() const;
        // Drops notifications from earlier sessions, whose UIDs the phone no longer knows. Returns their UIDs.
        std::vector<uint32_t> forget_stale();
        // Newest first.
        std::vector<Notification> recent(size_t limit = 50) const;

        size_t size() const { return notifications_.size(); }

    private:
        std::map<uint32_t, int64_t> seen_;
        uint64_t session_ = 0;
        std::map<uint32_t, Notification> notifications_;
        std::vector<uint32_t> order_;
    };

    // "com.burbn.instagram" -> "Instagram". Stands in until the phone answers
    // with the app's real display name, and when it never does.
    std::string derive_app_name(const std::string& app_id);

    // Messages arrive over MAP already, with read state that stays in sync. The
    // ANCS copy is kept for correlation but must never raise a second popup.
    // Everything else is shown, silent included: iOS sets FlagSilent whenever the
    // phone is muted or in a Focus mode, which means "make no noise", not "hide".
    bool should_show_desktop_popup(const Notification& notification);

    // Whether dismissing the desktop popup should clear the notification on the phone. Never for an incoming or
    // connected call, where the negative action declines it or hangs up.
    bool clears_on_dismiss(const Notification& notification);

    // The order to ask the phone about events that arrived together: everything that is not an addition keeps its
    // place at the front, then additions, highest UID first. That order is only a preference. UIDs do not follow
    // delivery time in a replay, so nothing may be left out on the strength of it (see ReplayBacklog).
    std::vector<SourceEvent> fetch_order(std::vector<SourceEvent> events);

    // Icons to try for a notification, best first: its icon file, the app's own
    // logo, then something generic for its category.
    std::vector<std::string> icon_candidates(const Notification& notification);

    // How to find the Linux counterpart of an iPhone app.
    struct LaunchTarget {
        // No "://".
        std::string uri_scheme;
        // No ".desktop" suffix.
        std::vector<std::string> desktop_ids;

        bool empty() const { return uri_scheme.empty() && desktop_ids.empty(); }
    };

    LaunchTarget launch_target(const std::string& app_id);

    nlohmann::json to_json(const Notification& notification);

} // namespace tether::bluetooth::ancs
