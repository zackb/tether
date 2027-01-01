#include "net_internal.hpp"
#include "tether/bluetooth/airpods.hpp"
#include "tether/bluetooth/ancs/sequencer.hpp"
#include "tether/bluetooth/config.hpp"
#include "tether/bluetooth/connection.hpp"
#include "tether/bluetooth/contacts.hpp"
#include "tether/bluetooth/diagnostics.hpp"
#include "tether/bluetooth/groups.hpp"
#include "tether/bluetooth/journal.hpp"
#include "tether/bluetooth/lan_info.hpp"
#include "tether/bluetooth/monitor.hpp"
#include "tether/bluetooth/phone_audio.hpp"
#include "tether/bluetooth/removed_threads.hpp"
#include "tether/core.hpp"
#include "tether/crypto.hpp"
#include "tether/discovery.hpp"
#include "tether/log.hpp"
#include "tether/net.hpp"
#include "tether/net_trust.hpp"
#include "tether/secret_store.hpp"
#include "tether/wayland.hpp"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string_view>
#include <tether/i18n.hpp>
#include <thread>
#include <unordered_map>

namespace tether {

    namespace {

        struct Request {
            int fd; // who asked
            nlohmann::json& args;
            const std::string& line; // args as it arrived, to forward untouched
            TcpServer& tcp_server;
        };

        Reply reply_with(const Request& request, const nlohmann::json& reply) {
            write_plain_packet(request.fd, dump_lossy(reply) + "\n");
            return Reply::Sent;
        }

        // --- Session and state ---

        Reply subscribe(const Request& request) {
            register_local_subscriber(request.fd);
            reply_with(request, build_protocol_info());
            reply_with(request, build_local_state_snapshot());
            if (Otp otp = otp_peek(); otp && !otp_is_claimed())
                reply_with(request, make_otp_event(otp));
            return reply_with(request, build_bt_connection_status());
        }

        Reply unsubscribe(const Request& request) {
            unregister_local_subscriber(request.fd);
            return reply_with(request, {{"command", "unsubscribed"}});
        }

        Reply protocol_info(const Request& request) { return reply_with(request, build_protocol_info()); }
        Reply state_snapshot(const Request& request) { return reply_with(request, build_local_state_snapshot()); }
        Reply bt_status(const Request& request) { return reply_with(request, build_bt_status()); }
        Reply bt_connection(const Request& request) { return reply_with(request, build_bt_connection_status()); }
        Reply bt_list_devices(const Request& request) { return reply_with(request, build_bt_devices()); }

        Reply bt_diagnostics(const Request& request) {
            const nlohmann::json connection = build_bt_connection_status();
            return reply_with(request, bluetooth::build_diagnostics(build_bt_status(), connection));
        }

        // --- Settings ---

        bool enabled(const Request& request, bool fallback) { return request.args.value("enabled", fallback); }

        Reply bt_set_enabled(const Request& request) {
            const auto config = update_config([&](auto& c) { c.enabled = enabled(request, true); });
            std::thread(restart_supervision, config).detach();
            return Reply::Ok;
        }

        Reply bt_set_device(const Request& request) {
            const auto config = update_config([&](auto& c) { c.device_address = request.args["address"]; });
            std::thread(restart_supervision, config).detach();
            return Reply::Ok;
        }

        Reply bt_set_adapter(const Request& request) {
            const auto config = update_config([&](auto& c) { c.adapter = request.args.value("adapter", ""); });
            if (bluetooth::g_bluez)
                bluetooth::g_bluez->set_preferred_adapter(config.adapter);
            std::thread(restart_supervision, config).detach();
            return Reply::Ok;
        }

        // Group correlation reads notification bodies, so group replies follow both mirroring toggles.
        void refresh_group_replies(const bluetooth::Config& config) {
            bluetooth::set_group_replies_enabled(config.group_messages_enabled && config.ancs_content_enabled &&
                                                 config.ancs_enabled);
        }

        Reply bt_set_ancs(const Request& request) {
            const auto config = update_config([&](auto& c) { c.ancs_enabled = enabled(request, true); });
            if (bluetooth::g_bt_connections)
                bluetooth::g_bt_connections->set_ancs_enabled(config.ancs_enabled);
            refresh_group_replies(config);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply bt_set_ancs_content(const Request& request) {
            const auto config = update_config([&](auto& c) { c.ancs_content_enabled = enabled(request, true); });
            if (bluetooth::g_bt_connections)
                bluetooth::g_bt_connections->set_ancs_content_enabled(config.ancs_content_enabled);
            refresh_group_replies(config);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply bt_set_app_icons(const Request& request) {
            const auto config = update_config([&](auto& c) { c.app_icons_enabled = enabled(request, false); });
            if (bluetooth::g_bt_connections)
                bluetooth::g_bt_connections->set_app_icons_enabled(config.app_icons_enabled);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply bt_set_calls(const Request& request) {
            const auto config = update_config([&](auto& c) { c.calls_enabled = enabled(request, false); });
            if (bluetooth::g_bt_connections)
                bluetooth::g_bt_connections->set_calls_enabled(config.calls_enabled);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply bt_set_lock_on_away(const Request& request) {
            const auto config = update_config([&](auto& c) {
                c.lock_on_away = enabled(request, false);
                c.lock_away_seconds =
                    std::max(1, request.args.value("grace_seconds", bluetooth::AWAY_LOCK_GRACE_SECONDS));
            });
            if (bluetooth::g_bt_connections)
                bluetooth::g_bt_connections->set_lock_on_away(config.lock_on_away, config.lock_away_seconds);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply bt_set_yield_when_inactive(const Request& request) {
            const auto config = update_config([&](auto& c) { c.yield_when_inactive = enabled(request, false); });
            if (bluetooth::g_bt_connections)
                bluetooth::g_bt_connections->set_yield_when_inactive(config.yield_when_inactive);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply bt_set_contacts_by_last_name(const Request& request) {
            update_config([&](auto& c) { c.contacts_by_last_name = enabled(request, false); });
            publish_bt_status();
            return Reply::Ok;
        }

        Reply bt_set_phone_audio(const Request& request) {
            const auto config = update_config([&](auto& c) {
                // "route" from the CLI, "enabled" from the TUI's switches.
                const std::string route = request.args.contains("route") ? request.args.value("route", "")
                                                                         : (enabled(request, false) ? "here" : "phone");
                c.phone_audio = bluetooth::phone_audio_from_string(route);
            });
            std::thread([config] {
                const bool remembered = config.phone_audio != bluetooth::PhoneAudio::Auto;
                if (!bluetooth::install_wireplumber_rule(remembered ? config.device_address : ""))
                    debug::log(WARN, "phone audio: could not write the WirePlumber rule");
                if (bluetooth::g_phone_audio) {
                    bluetooth::g_phone_audio->configure(bluetooth::supervised_address(config), config.phone_audio);
                    if (bluetooth::g_bluez)
                        bluetooth::g_phone_audio->apply_now(bluetooth::g_bluez->connection());
                }
                publish_bt_status();
            }).detach();
            return Reply::Ok;
        }

        void delete_retained_stores() {
            bluetooth::discard_retained_messages();
            std::error_code ec;
            for (auto mode : {Retention::Encrypted, Retention::Plaintext}) {
                std::filesystem::remove(bluetooth::journal_path(mode), ec);
                std::filesystem::remove(bluetooth::contacts_path(mode), ec);
                std::filesystem::remove(bluetooth::removed_threads_path(mode), ec);
            }
        }

        Reply bt_set_retention(const Request& request) {
            auto config = bluetooth::load_config();
            const Retention previous = config.retention;
            config.retention = retention_from_string(request.args.value("retention", "encrypted"));
            if (config.retention != previous) {
                bluetooth::save_config(config);
                secret::set_retention(config.retention);
                // Move what is already stored
                if (config.retention == Retention::None)
                    delete_retained_stores();
                else
                    bluetooth::move_retained_store(previous, config.retention);
            }
            publish_bt_status();
            return Reply::Ok;
        }

        Reply bt_hold(const Request& request) {
            if (bluetooth::g_bt_connections && bluetooth::g_bt_connections->set_hold(request.args.value("profile", ""),
                                                                                     request.args.value("held", true)))
                publish_bt_status();
            return Reply::Ok;
        }

        Reply bt_mute_app(const Request& request) {
            set_app_muted(request.args.value("app_id", ""),
                          request.args.value("app_name", ""),
                          request.args.value("muted", true));
            return Reply::Ok;
        }

        Reply set_desktop_popups(const Request& request) {
            const auto config = update_config([&](auto& c) { c.desktop_popups_enabled = enabled(request, true); });
            set_desktop_popups_enabled(config.desktop_popups_enabled);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply set_popup_previews(const Request& request) {
            const auto config = update_config([&](auto& c) { c.popup_previews_enabled = enabled(request, true); });
            set_popup_previews_enabled(config.popup_previews_enabled);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply set_dismiss_clears_phone(const Request& request) {
            const auto config = update_config([&](auto& c) { c.dismiss_clears_phone = enabled(request, true); });
            tether::set_dismiss_clears_phone(config.dismiss_clears_phone);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply set_mark_read_on_phone(const Request& request) {
            const auto config = update_config([&](auto& c) { c.mark_read_on_phone = enabled(request, true); });
            tether::set_mark_read_on_phone(config.mark_read_on_phone);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply set_clipboard_auto_share(const Request& request) {
            const auto config = update_config([&](auto& c) { c.clipboard_auto_share = enabled(request, true); });
            tether::set_clipboard_auto_share(config.clipboard_auto_share);
            publish_bt_status();
            return Reply::Ok;
        }

        Reply set_hide_unknown_senders(const Request& request) {
            update_config([&](auto& c) { c.hide_unknown_senders = enabled(request, false); });
            publish_bt_status();
            broadcast_local_event(build_bt_threads());
            return Reply::Ok;
        }

        Reply change_lan_trust(const Request& request) {
            update_lan_trust(request.args);
            return Reply::Ok;
        }

        // --- AirPods ---

        Reply bt_airpods(const Request& request) { return reply_with(request, build_bt_airpods()); }

        // Unlike the other settings, these four send no "OK": the bt_status event is the only answer.
        Reply bt_airpods_enable(const Request& request) {
            const auto config = update_config([&](auto& c) { c.airpods_enabled = enabled(request, false); });
            if (bluetooth::g_airpods)
                bluetooth::g_airpods->set_enabled(config.airpods_enabled);
            if (bluetooth::g_bluez)
                bluetooth::g_bluez->wake();
            publish_bt_status();
            return Reply::Sent;
        }

        Reply bt_airpods_auto_connect(const Request& request) {
            const auto config = update_config([&](auto& c) { c.airpods_auto_connect = enabled(request, false); });
            if (bluetooth::g_airpods)
                bluetooth::g_airpods->set_auto_connect(config.airpods_auto_connect);
            if (bluetooth::g_bluez)
                bluetooth::g_bluez->wake();
            publish_bt_status();
            return Reply::Sent;
        }

        Reply bt_airpods_handoff(const Request& request) {
            update_config([&](auto& c) { c.airpods_handoff = enabled(request, false); });
            publish_bt_status();
            return Reply::Sent;
        }

        Reply bt_airpods_pause(const Request& request) {
            update_config([&](auto& c) { c.airpods_pause = bluetooth::pause_mode_from_string(request.args["mode"]); });
            publish_bt_status();
            return Reply::Sent;
        }

        Reply bt_airpods_mode(const Request& request) {
            const auto mode = bluetooth::anc_mode_from_string(request.args.value("mode", ""));
            nlohmann::json reply{{"command", "bt_airpods_mode_result"}, {"success", false}};
            if (!mode) {
                reply["message"] = _("Unknown listening mode.");
            } else if (!bluetooth::g_airpods || bluetooth::g_airpods->state().address.empty()) {
                reply["message"] = _("No AirPods are connected.");
            } else {
                bluetooth::g_airpods->set_anc(*mode);
                reply["success"] = true;
            }
            return reply_with(request, reply);
        }

        Reply bt_airpods_connect(const Request& request) {
            const std::string address = request.args["address"];
            const bool connect = request.args.value("connect", true);
            std::thread(run_bt_airpods_connect, address, connect).detach();
            return Reply::Ok;
        }

        // --- Pairing over Bluetooth. Each waits on the user or the phone, so it runs on its own thread and
        // answers with events. ---

        std::string operation_id(const Request& request) { return request.args.value("operation_id", std::string{}); }

        Reply bt_scan(const Request&) {
            std::thread(run_bt_scan).detach();
            return Reply::Ok;
        }

        Reply bt_pair(const Request& request) {
            const std::string address = request.args["address"];
            std::optional<bluetooth::AuthStrategy> strategy;
            if (request.args.contains("strategy"))
                strategy = bluetooth::auth_strategy_from_string(request.args["strategy"]);
            std::thread(run_bt_pair, address, strategy, operation_id(request)).detach();
            return Reply::Ok;
        }

        Reply bt_pair_confirm(const Request& request) {
            answer_bt_pair_confirm(operation_id(request), request.args.value("accept", false));
            return Reply::Ok;
        }

        Reply bt_unpair(const Request& request) {
            const std::string address = request.args["address"];
            std::thread(run_bt_unpair, address, operation_id(request)).detach();
            return Reply::Ok;
        }

        Reply bt_solicit(const Request&) {
            std::thread(run_bt_solicit).detach();
            return Reply::Ok;
        }

        // --- Messages, contacts and notifications ---

        Reply bt_list_threads(const Request& request) { return reply_with(request, build_bt_threads()); }

        Reply bt_list_messages(const Request& request) {
            return reply_with(request, build_bt_messages(request.args["thread"]));
        }

        Reply bt_list_contacts(const Request& request) {
            return reply_with(request,
                              build_bt_contacts(request.args.value("query", ""),
                                                request.args.value("limit", BT_CONTACTS_DEFAULT_LIMIT)));
        }

        Reply bt_mark_read(const Request& request) {
            auto& args = request.args;
            if (!args.contains("handle") && !args.contains("handles"))
                return Reply::Ok;
            std::vector<std::string> handles;
            if (args.contains("handles") && args["handles"].is_array()) {
                for (const auto& handle : args["handles"])
                    if (handle.is_string())
                        handles.push_back(handle.get<std::string>());
            } else if (args["handle"].is_string()) {
                handles.push_back(args["handle"].get<std::string>());
            }
            bluetooth::mark_messages_read_async(std::move(handles), args.value("read", true));
            return Reply::Ok;
        }

        Reply bt_remove_thread(const Request& request) {
            auto& args = request.args;
            const bool valid = args.contains("thread") && args["thread"].is_string() &&
                               !args["thread"].get<std::string>().empty() && args.contains("before") &&
                               args["before"].is_number_integer();
            if (!valid) {
                debug::log(WARN, "bt_remove_thread: needs a thread and an integer before");
                return Reply::Ok;
            }
            {
                // `before` is the newest timestamp the user saw, so a message
                // arriving meanwhile stays visible. Nothing is deleted.
                std::lock_guard<std::mutex> lock(bluetooth::message_store_mutex());
                bluetooth::removed_threads().remove(args["thread"].get<std::string>(), args["before"].get<int64_t>());
                bluetooth::save_removed_threads(bluetooth::removed_threads());
            }
            broadcast_local_event(build_bt_threads());
            return Reply::Ok;
        }

        Reply bt_send_message(const Request& request) {
            send_bt_message_async(request.args["thread"].get<std::string>(),
                                  request.args["body"].get<std::string>(),
                                  operation_id(request));
            return Reply::Ok;
        }

        Reply bt_list_notifications(const Request& request) {
            nlohmann::json reply{{"command", "bt_notifications"}};
            reply["notifications"] =
                bluetooth::g_bt_connections ? bluetooth::g_bt_connections->notifications() : nlohmann::json::array();
            return reply_with(request, reply);
        }

        Reply bt_notification_action(const Request& request) {
            // ANCS offers positive and negative only; there is no
            // free-text reply to expose here.
            const bool positive = request.args.value("action", "positive") == "positive";
            nlohmann::json event{{"command", "bt_notification_action_result"}};
            event["uid"] = request.args["uid"];
            event["success"] = bluetooth::g_bt_connections && bluetooth::g_bt_connections->perform_notification_action(
                                                                  request.args["uid"].get<uint32_t>(),
                                                                  positive ? bluetooth::ancs::ActionId::Positive
                                                                           : bluetooth::ancs::ActionId::Negative);
            broadcast_local_event(event);
            return Reply::Ok;
        }

        Reply bt_clear_notifications(const Request&) {
            broadcast_local_event(
                {{"command", "bt_notification_action_result"},
                 {"success", bluetooth::g_bt_connections && bluetooth::g_bt_connections->clear_notifications()}});
            return Reply::Ok;
        }

        // --- Calls ---

        Reply bt_list_calls(const Request& request) {
            nlohmann::json reply{{"command", "bt_calls"}};
            reply["calls"] =
                bluetooth::g_bt_connections ? bluetooth::g_bt_connections->calls() : nlohmann::json::array();
            return reply_with(request, reply);
        }

        Reply bt_list_call_history(const Request& request) {
            nlohmann::json reply{{"command", "bt_call_history"}};
            reply["calls"] =
                bluetooth::g_bt_connections ? bluetooth::g_bt_connections->call_history() : nlohmann::json::array();
            return reply_with(request, reply);
        }

        using CallFn = std::function<bool(bluetooth::ConnectionManager& phone, std::string& err)>;

        // Runs a call command and tells both the sender and the subscribers how it went.
        Reply control_call(const Request& request, const std::string& action, const CallFn& run) {
            std::string err = _("Bluetooth is unavailable.");
            const bool success = bluetooth::g_bt_connections && run(*bluetooth::g_bt_connections, err);
            nlohmann::json result{{"command", "bt_call_result"}, {"action", action}, {"success", success}};
            if (!success)
                result["message"] = err;
            broadcast_local_event(result);
            return reply_with(request, result);
        }

        Reply bt_call_dial(const Request& request) {
            return control_call(request, "dial", [&](auto& phone, std::string& err) {
                return phone.dial(request.args.value("number", std::string{}), err);
            });
        }

        Reply bt_call_action(const Request& request) {
            const std::string action = request.args.value("action", std::string{});
            return control_call(request, action, [&](auto& phone, std::string& err) {
                return phone.call_action(request.args.value("path", std::string{}), action, err);
            });
        }

        Reply bt_call_tones(const Request& request) {
            return control_call(request, "tones", [&](auto& phone, std::string& err) {
                return phone.call_tones(request.args.value("tones", std::string{}), err);
            });
        }

        // --- Clipboard, one-time codes and files ---

        Reply clipboard_set(const Request& request) {
            const std::string content = request.args["content"];
            if (g_wayland)
                g_wayland->copy_to_clipboard(content);
            return Reply::Ok;
        }

        Reply clipboard_get(const Request& request) {
            if (!g_wayland)
                return Reply::Ok;
            return reply_with(request, {{"command", "clipboard_content"}, {"content", g_wayland->get_clipboard()}});
        }

        Reply clipboard_send(const Request& request) {
            const std::string image = g_wayland ? g_wayland->get_clipboard_image() : std::string{};
            if (!image.empty())
                broadcast_clipboard_image(image);
            const std::string text = g_wayland ? g_wayland->get_clipboard() : std::string{};
            if (!text.empty())
                broadcast_message(dump_lossy({{"command", "clipboard_updated"}, {"content", text}}));
            // an explicit share reaches a suspended phone even with auto-share off
            if (!image.empty() || !text.empty())
                ring_doorbell(bluetooth::RING_CLIPBOARD);
            return reply_with(request,
                              {{"command", "clipboard_content"}, {"content", text}, {"image", !image.empty()}});
        }

        Reply new_otp(const Request& request) {
            otp_publish(
                otp_from_json(request.args["otp"]), request.args.value("sender_domain", std::string{}), request.fd);
            return reply_with(request, {{"status", "ok"}});
        }

        Reply request_otp(const Request& request) {
            // Claimed by the first site that polls for it, so the next site
            // the user visits doesn't get handed the previous site's code.
            return reply_with(request, make_otp_event(otp_take_for_host(request.args.value("url", std::string{}))));
        }

        Reply consume_otp(const Request& request) {
            // A page filled the code; retire it so it isn't re-served. Scoped
            // to the id so a slow consume from the previous page can't wipe
            // the code that just arrived for the current one.
            tether::otp_consume(request.args.value("otp_id", static_cast<uint64_t>(0)));
            return reply_with(request, {{"status", "ok"}});
        }

        Reply forward_file(const Request& request) {
            // "target" picks one peer by fingerprint; without it every peer gets the file.
            // ponytail: target is forwarded as-is, receivers ignore unknown keys.
            const std::string target = request.args.value("target", "");
            const size_t sent =
                target.empty() ? broadcast_tcp_message(request.line) : send_tcp_message_to(target, request.line);
            if (sent == 0)
                return reply_with(
                    request,
                    {{"command", "error"},
                     {"message", target.empty() ? "no_connected_mobile_client" : "target_not_connected"}});
            if (request.args["command"] != "file_end")
                return Reply::Ok;
            nlohmann::json reply{{"command", "file_status"}, {"status", "success"}};
            reply["transfer_id"] = request.args["transfer_id"];
            return reply_with(request, reply);
        }

        Reply send_file(const Request& request) {
            const std::string path = request.args["path"];
            const std::string operation = operation_id(request);
            send_file_to_phone(path, operation, request.args.value("target", std::string{}));
            return Reply::Sent; // the result arrives as an event
        }

        // --- Wi-Fi devices ---

        Reply accept_device(const Request& request) {
            const std::string print = request.args.value("fingerprint", "");
            const std::string fallback_name = request.args.value("device_name", "Paired Device");
            const bool connected = !print.empty() && request.tcp_server.accept_device(print, fallback_name);
            return reply_with(
                request, {{"command", "accept_device_result"}, {"accepted", !print.empty()}, {"connected", connected}});
        }

        Reply forget_device(const Request& request) {
            const std::string print = request.args.value("fingerprint", "");
            const bool forgotten = request.tcp_server.forget_device(print);
            const nlohmann::json result{
                {"command", "forget_device_result"}, {"fingerprint", print}, {"forgotten", forgotten}};
            reply_with(request, result);
            broadcast_local_event(result);
            return Reply::Sent;
        }

        Reply pair_request(const Request& request) {
            const std::string host = request.args["host"];
            const int port = request.args.value("port", 5134);
            request.tcp_server.connect_peer(host, port, request.args.value("device_name", ""));
            return Reply::Ok;
        }

        Reply discover(const Request&) {
            if (lan_off()) {
                publish_discovered_devices({});
                return Reply::Ok;
            }
            std::thread([]() {
                Discovery discovery;
                auto hosts = discovery.discover(3000);
                if (lan_off())
                    hosts.clear();
                publish_discovered_devices(group_discovered_hosts(hosts, Crypto::instance().get_my_fingerprint()));
            }).detach();
            return Reply::Ok;
        }

        struct Command {
            Reply (*run)(const Request&);
            // Keys it cannot run without. A command missing one is ignored and answered "OK".
            std::vector<const char*> required = {};
        };

        const std::unordered_map<std::string_view, Command>& commands() {
            static const std::unordered_map<std::string_view, Command> table{
                {"subscribe", {subscribe}},
                {"unsubscribe", {unsubscribe}},
                {"protocol_info", {protocol_info}},
                {"state_snapshot", {state_snapshot}},
                {"bt_status", {bt_status}},
                {"bt_connection", {bt_connection}},
                {"bt_list_devices", {bt_list_devices}},
                {"bt_diagnostics", {bt_diagnostics}},

                {"bt_set_enabled", {bt_set_enabled}},
                {"bt_set_device", {bt_set_device, {"address"}}},
                {"bt_set_adapter", {bt_set_adapter}},
                {"bt_set_ancs", {bt_set_ancs}},
                {"bt_set_ancs_content", {bt_set_ancs_content}},
                {"bt_set_app_icons", {bt_set_app_icons}},
                {"bt_set_calls", {bt_set_calls}},
                {"bt_set_lock_on_away", {bt_set_lock_on_away}},
                {"bt_set_yield_when_inactive", {bt_set_yield_when_inactive}},
                {"bt_set_contacts_by_last_name", {bt_set_contacts_by_last_name}},
                {"bt_set_phone_audio", {bt_set_phone_audio}},
                {"bt_set_retention", {bt_set_retention, {"retention"}}},
                {"bt_hold", {bt_hold, {"profile"}}},
                {"bt_mute_app", {bt_mute_app}},
                {"set_desktop_popups", {set_desktop_popups}},
                {"set_popup_previews", {set_popup_previews}},
                {"set_dismiss_clears_phone", {set_dismiss_clears_phone}},
                {"set_mark_read_on_phone", {set_mark_read_on_phone}},
                {"set_clipboard_auto_share", {set_clipboard_auto_share}},
                {"set_hide_unknown_senders", {set_hide_unknown_senders}},
                {"set_lan_scope", {change_lan_trust}},
                {"trust_network", {change_lan_trust}},
                {"untrust_network", {change_lan_trust}},
                {"decline_network", {change_lan_trust}},

                {"bt_airpods", {bt_airpods}},
                {"bt_airpods_enable", {bt_airpods_enable, {"enabled"}}},
                {"bt_airpods_auto_connect", {bt_airpods_auto_connect, {"enabled"}}},
                {"bt_airpods_handoff", {bt_airpods_handoff, {"enabled"}}},
                {"bt_airpods_pause", {bt_airpods_pause, {"mode"}}},
                {"bt_airpods_mode", {bt_airpods_mode, {"mode"}}},
                {"bt_airpods_connect", {bt_airpods_connect, {"address"}}},

                {"bt_scan", {bt_scan}},
                {"bt_pair", {bt_pair, {"address"}}},
                {"bt_pair_confirm", {bt_pair_confirm}},
                {"bt_unpair", {bt_unpair, {"address"}}},
                {"bt_solicit", {bt_solicit}},

                {"bt_list_threads", {bt_list_threads}},
                {"bt_list_messages", {bt_list_messages, {"thread"}}},
                {"bt_list_contacts", {bt_list_contacts}},
                {"bt_mark_read", {bt_mark_read}},
                {"bt_remove_thread", {bt_remove_thread}},
                {"bt_send_message", {bt_send_message, {"thread", "body"}}},
                {"bt_list_notifications", {bt_list_notifications}},
                {"bt_notification_action", {bt_notification_action, {"uid"}}},
                {"bt_clear_notifications", {bt_clear_notifications}},

                {"bt_list_calls", {bt_list_calls}},
                {"bt_list_call_history", {bt_list_call_history}},
                {"bt_call_dial", {bt_call_dial, {"number"}}},
                {"bt_call_action", {bt_call_action, {"action"}}},
                {"bt_call_tones", {bt_call_tones, {"tones"}}},

                {"clipboard_set", {clipboard_set, {"content"}}},
                {"clipboard_get", {clipboard_get}},
                {"clipboard_send", {clipboard_send}},
                {"new_otp", {new_otp, {"otp"}}},
                {"request_otp", {request_otp}},
                {"consume_otp", {consume_otp}},
                {"file_start", {forward_file}},
                {"file_chunk", {forward_file}},
                {"file_end", {forward_file}},
                {"send_file", {send_file, {"path"}}},

                {"accept_device", {accept_device, {"fingerprint"}}},
                {"forget_device", {forget_device, {"fingerprint"}}},
                {"pair_request", {pair_request, {"host"}}},
                {"discover", {discover}},
            };
            return table;
        }

    } // namespace

    Reply run_unix_command(int client_fd, const std::string& line, TcpServer& tcp_server) {
        nlohmann::json args = nlohmann::json::parse(line);
        if (!args.is_object() || !args.contains("command") || !args["command"].is_string())
            return Reply::Ok;

        const auto command = commands().find(args["command"].get_ref<const std::string&>());
        if (command == commands().end())
            return Reply::Ok;
        for (const char* key : command->second.required)
            if (!args.contains(key))
                return Reply::Ok;
        return command->second.run({client_fd, args, line, tcp_server});
    }

} // namespace tether
