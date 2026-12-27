#include "message_popups.hpp"

#include <algorithm>
#include <mutex>
#include <tether/app_icons.hpp>
#include <tether/bluetooth/ancs/notifications.hpp>
#include <tether/bluetooth/ancs/protocol.hpp>
#include <tether/bluetooth/bmessage.hpp>
#include <tether/bluetooth/catch_up.hpp>
#include <tether/bluetooth/config.hpp>
#include <tether/bluetooth/connection.hpp>
#include <tether/bluetooth/contacts.hpp>
#include <tether/bluetooth/removed_threads.hpp>
#include <tether/i18n.hpp>
#include <tether/net.hpp>
#include <unordered_map>

namespace tether {

    namespace {

        // Conversations named in a summary before the rest are only counted.
        constexpr size_t SUMMARY_NAMES_MAX = 3;

        std::vector<std::string> messages_icons(bool app_icons_enabled) {
            bluetooth::ancs::Notification as_notification;
            as_notification.app_id = bluetooth::ancs::APP_ID_MESSAGES;
            if (app_icons_enabled)
                as_notification.icon_file = app_icons::cached_icon(as_notification.app_id);
            return bluetooth::ancs::icon_candidates(as_notification);
        }

        std::string sender_label(const bluetooth::Message& message) {
            std::string who;
            {
                std::lock_guard<std::mutex> lock(bluetooth::message_store_mutex());
                who = bluetooth::contact_store().name_for(message.thread_key);
            }
            if (who.empty())
                who = message.peer_name.empty() ? message.peer_address : message.peer_name;
            return who.empty() ? "iPhone" : who;
        }

        // "Mom, Alex and Sam", or "Mom, Alex, Sam and 2 others" past the cap.
        std::string summary_body(const std::vector<bluetooth::Message>& threads) {
            std::vector<std::string> names;
            for (size_t i = 0; i < threads.size() && i < SUMMARY_NAMES_MAX; ++i)
                names.push_back(sender_label(threads[i]));

            std::string listed;
            const bool has_others = threads.size() > names.size();
            const size_t joined = has_others ? names.size() : names.size() - 1;
            for (size_t i = 0; i < joined; ++i)
                listed += (i ? ", " : "") + names[i];

            if (has_others) {
                const size_t others = threads.size() - names.size();
                return tr_format(P_("{0} and {1} other", "{0} and {1} others", others), listed, others);
            }
            if (listed.empty())
                return names.front();
            return tr_format(_("{0} and {1}"), listed, names.back());
        }

        std::optional<NotificationSpec> popup_for(const bluetooth::Message& message,
                                                  const std::string& otp,
                                                  bool hide_unknown,
                                                  bool app_icons_enabled) {
            if (message.outgoing || message.read)
                return std::nullopt;

            bool unknown = false;
            bool hidden = false;
            {
                std::lock_guard<std::mutex> lock(bluetooth::message_store_mutex());
                const auto& removed = bluetooth::removed_threads();
                hidden = removed.hides(message);
                if (hide_unknown) {
                    const auto thread = bluetooth::message_store().messages(
                        message.thread_key, 200, [&removed](const auto& m) { return !removed.hides(m); });
                    const bool replied =
                        std::any_of(thread.begin(), thread.end(), [](const auto& m) { return m.outgoing; });
                    unknown = bluetooth::contact_store().is_unknown_sender(message.thread_key, replied);
                }
            }
            // hidden sender still pops up with a code,
            if (unknown && otp.empty() && !bluetooth::is_short_code(message.thread_key))
                return std::nullopt;
            if (hidden && otp.empty())
                return std::nullopt;

            // The reply action is only offered for a thread that has a route back.
            bluetooth::Recipient recipient;
            std::string reply_error;
            const bool repliable =
                !unknown && bluetooth::recipient_from_thread_key(message.thread_key, recipient, reply_error);
            return NotificationSpec{.app_name = _("Messages"),
                                    .summary = sender_label(message),
                                    .body = popup_previews_enabled() ? bluetooth::display_body(message.body)
                                                                     : std::string{},
                                    .icons = messages_icons(app_icons_enabled),
                                    .reply_thread = repliable ? message.thread_key : std::string{},
                                    .otp_code = otp,
                                    .app_id = bluetooth::ancs::APP_ID_MESSAGES,
                                    .read_handle = message.handle};
        }

    } // namespace

    std::optional<NotificationSpec> message_popup(const bluetooth::Message& message, const std::string& otp) {
        const auto config = bluetooth::load_config();
        return popup_for(message, otp, config.hide_unknown_senders, config.app_icons_enabled);
    }

    std::optional<NotificationSpec> notification_popup(const bluetooth::ancs::Notification& notification,
                                                       const std::string& otp) {
        // Messages already arrive over MAP with read state that stays
        // in sync, so a popup here would be the second copy.
        if (!bluetooth::ancs::should_show_desktop_popup(notification) ||
            bluetooth::load_config().muted_apps.contains(notification.app_id))
            return std::nullopt;

        const std::string title = notification.title.empty() ? notification.app_name : notification.title;
        // Some apps put the whole notification in the subtitle and leave the message empty.
        const std::string body = notification.body.empty() ? notification.subtitle : notification.body;
        return NotificationSpec{.app_name = notification.app_name,
                                .summary = title.empty() ? "iPhone" : title,
                                .body = popup_previews_enabled() ? body : std::string{},
                                .icons = bluetooth::ancs::icon_candidates(notification),
                                .quiet = notification.silent,
                                .otp_code = otp,
                                .app_id = notification.app_id,
                                .ancs_uid = notification.uid,
                                .clearable = bluetooth::ancs::clears_on_dismiss(notification)};
    }

    void announce_missed_messages(DesktopNotifier& notifier,
                                  const std::vector<bluetooth::Message>& messages,
                                  std::optional<int64_t> newest_known) {
        const auto config = bluetooth::load_config();
        if (!config.desktop_popups_enabled)
            return;

        // A code that arrived while the phone was away has most likely expired,
        // so it neither lets a hidden thread through nor offers a copy action.
        const std::string no_code;
        // The popup each eligible message earns, kept by its handle so the
        // per-message branch below does not look the sender up a second time.
        std::vector<bluetooth::Message> missed;
        std::unordered_map<std::string, NotificationSpec> popups;
        for (const auto& message : messages)
            if (auto popup = popup_for(message, no_code, config.hide_unknown_senders, config.app_icons_enabled)) {
                popups.emplace(message.handle, std::move(*popup));
                missed.push_back(message);
            }

        const auto plan = bluetooth::plan_catch_up(std::move(missed), newest_known);
        if (const auto* each = std::get_if<bluetooth::CatchUpEach>(&plan)) {
            for (const auto& message : each->messages)
                if (const auto found = popups.find(message.handle); found != popups.end())
                    notifier.notify(found->second);
            return;
        }

        const auto& summary = std::get<bluetooth::CatchUpSummary>(plan);
        notifier.notify({.app_name = _("Messages"),
                         .summary = tr_format(P_("{} new message", "{} new messages", summary.count), summary.count),
                         .body = summary_body(summary.threads),
                         .icons = messages_icons(config.app_icons_enabled)});
    }

} // namespace tether
