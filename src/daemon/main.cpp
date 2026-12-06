#include "notification.hpp"
#ifdef TETHER_CAMERA
#include "camera.hpp"
#endif
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <mutex>
#include <net/if.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string_view>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <tether/app_icons.hpp>
#include <tether/audio.hpp>
#include <tether/bluetooth/airpods.hpp>
#include <tether/bluetooth/config.hpp>
#include <tether/bluetooth/connection.hpp>
#include <tether/bluetooth/contacts.hpp>
#include <tether/bluetooth/lan_info.hpp>
#include <tether/bluetooth/monitor.hpp>
#include <tether/bluetooth/pairing.hpp>
#include <tether/bluetooth/phone_audio.hpp>
#include <tether/bluetooth/removed_threads.hpp>
#include <tether/core.hpp>
#include <tether/crypto.hpp>
#include <tether/discovery.hpp>
#include <tether/event_loop.hpp>
#include <tether/file_transfer.hpp>
#include <tether/i18n.hpp>
#include <tether/log.hpp>
#include <tether/mpris.hpp>
#include <tether/net.hpp>
#include <tether/net_trust.hpp>
#include <tether/otp.hpp>
#include <tether/secret_store.hpp>
#include <tether/session_bus_watcher.hpp>
#include <tether/wayland.hpp>
#include <unistd.h>

tether::EpollEventLoop* g_loop = nullptr;

// Non-zero when tetherd stops because something it depends on went away, so that
// systemd's Restart=on-failure starts it again.
static std::atomic<int> g_exit_code{0};

void signal_handler(int) {
    if (g_loop) {
        debug::log(INFO, "\nStopping tetherd...");
        g_loop->stop();
        g_loop = nullptr;
    }
}

// Append stderr/stdout to the state-dir log unless attached to a terminal.
static void redirect_output_to_log() {
    if (const char* value = std::getenv("TETHER_LOG_STDERR"); value && std::string_view(value) == "1")
        return;
    if (isatty(STDERR_FILENO))
        return;
    try {
        const std::string log_path = tether::get_state_dir() + "/tetherd.log";
        if (freopen(log_path.c_str(), "a", stderr) == nullptr)
            return;
        if (freopen(log_path.c_str(), "a", stdout) == nullptr) {
        }
    } catch (const std::exception&) {
        // Losing the log is survivable; failing to start is not.
    }
}

// TCP port from TETHER_PORT, else 5134. Zero on an invalid value.
static uint16_t listen_port() {
    const char* value = std::getenv("TETHER_PORT");
    if (!value || !*value)
        return 5134;
    const std::string_view text(value);
    uint16_t port = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), port);
    return ec == std::errc() && end == text.data() + text.size() ? port : 0;
}

// How long to let the phone finish with the buds before reclaiming them.
constexpr int HANDOFF_SETTLE_SECONDS = 2;
constexpr int HANDOFF_RECLAIM_ATTEMPTS = 3;
// How long to wait for the buds' sink to come back before resuming anything.
constexpr int SINK_RETURN_TIMEOUT_MS = 8000;
// MPRIS pause, how long to let the player actually stop feeding sink before switching the card off under it.
constexpr int SINK_QUIET_TIMEOUT_MS = 300;
// After a rebuilt Bluetooth sink reappears, time for the audio server to move streams back onto it.
constexpr int SINK_SETTLE_SECONDS = 1;

int main(int argc, char** argv) {
    redirect_output_to_log();
    tether::init_locale();
    debug::log(INFO, "tetherd version {}", tether::get_version());

    try {
        tether::ensure_single_instance();
    } catch (const std::exception& e) {
        debug::log(ERR, "Initialization error: {}", e.what());
        return 1;
    }

    if (!tether::Crypto::instance().init()) {
        debug::log(ERR, "Fatal: Failed to initialize OpenSSL mTLS engine.");
        return 1;
    }

    // Capture signals gracefully
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    std::signal(SIGPIPE, SIG_IGN); // Ignore SIGPIPE to prevent crash on closed connections

    tether::EpollEventLoop loop;

    // Exit with a failure when the session bus goes away so systemd restarts us on the new one.
    const int session_bus_lost = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    // Declared before session_bus so the fd is closed only after the watcher thread has joined.
    struct FdCloser {
        int fd;
        ~FdCloser() {
            if (fd >= 0)
                close(fd);
        }
    } session_bus_lost_closer{session_bus_lost};
    if (session_bus_lost >= 0) {
        loop.addFd(session_bus_lost, [&loop](int fd) {
            uint64_t count = 0;
            (void)!read(fd, &count, sizeof(count));
            debug::log(WARN, "The session bus went away; stopping so that a fresh tetherd starts on the new one.");
            loop.stop();
        });
    }
    tether::SessionBusWatcher session_bus([session_bus_lost] {
        g_exit_code = 1;
        const uint64_t one = 1;
        (void)!write(session_bus_lost, &one, sizeof(one));
    });
    if (session_bus_lost >= 0)
        session_bus.start();
    g_loop = &loop;

    const uint16_t port = listen_port();
    if (port == 0) {
        debug::log(ERR, "Invalid TETHER_PORT: {}", std::getenv("TETHER_PORT"));
        return 1;
    }

    tether::TcpServer tcp_srv(loop, port);
#ifdef TETHER_CAMERA
    if (tether::camera_supported()) {
        tcp_srv.set_camera_handler(tether::start_camera_stream);
        tether::start_camera_node();
    } else {
        debug::log(WARN, "camera: this FFmpeg has no H.264 decoder; the phone camera is disabled");
    }
#endif
    tether::UnixServer unix_srv(loop, tcp_srv);
    if (!unix_srv.start()) {
        debug::log(ERR, "Failed to start Unix server");
        return 1;
    }

    if (!tcp_srv.start()) {
        debug::log(ERR, "Failed to start TCP server");
        return 1;
    }

    char hostname[256] = {};
    gethostname(hostname, sizeof(hostname) - 1);

    tether::lan_trust_start(loop);
    if (!tether::lan_trust_all()) {
        std::string hidden;
        bool any_trusted = false;
        for (const auto& net : tether::lan_networks()) {
            any_trusted |= net.trusted;
            hidden += (hidden.empty() ? "" : ", ") + net.name + " (" + net.key + ")";
        }
        if (!any_trusted && !hidden.empty())
            debug::log(WARN,
                       "Tether is hidden on every current network: {}. Show it on one with "
                       "tether --trust-network <key>, or everywhere with tether --lan-scope all",
                       hidden);
    }

    // Offers to trust a network
    std::function<void(int ifindex, const char* trigger)> suggest_network;

    // Advertise this daemon on the local network via mDNS
    tether::Discovery discovery;
    {
        std::string my_fp = tether::Crypto::instance().get_my_fingerprint();

        discovery.set_state_callback([](bool available) { tether::set_mdns_available(available); });
        discovery.publish(hostname, port, my_fp);

        discovery.start_continuous_browse([&loop, &tcp_srv, &suggest_network](
                                              const std::vector<tether::DiscoveredDevice>& devices) {
            // reestablish sessions with peers we already trust, on trusted networks only
            const std::string my_fp = tether::Crypto::instance().get_my_fingerprint();
            for (const auto& dev : devices) {
                if (dev.addresses.empty() || !tether::Crypto::instance().is_host_known(dev.fingerprint))
                    continue;

                const auto trusted = std::find_if(dev.addresses.begin(), dev.addresses.end(), [](const auto& a) {
                    return tether::lan_ifindex_trusted(a.ifindex);
                });
                // on avahi's poll thread
                if (trusted == dev.addresses.end()) {
                    loop.post([&suggest_network, ifindex = dev.addresses.front().ifindex] {
                        if (suggest_network)
                            suggest_network(ifindex, "peer seen");
                    });
                    continue;
                }
                if (!tether::should_dial_peer(my_fp, dev.fingerprint, true))
                    continue;

                loop.post(
                    [&tcp_srv, host = trusted->address, port = trusted->port, name = dev.name, fp = dev.fingerprint]() {
                        tcp_srv.connect_peer(host, port, name, fp);
                    });
            }

            nlohmann::json payload;
            payload["command"] = "discovery_result";
            payload["devices"] = nlohmann::json::array();
            for (const auto& dev : devices) {
                nlohmann::json d;
                d["name"] = dev.name;
                d["fingerprint"] = dev.fingerprint;
                d["addresses"] = nlohmann::json::array();
                for (const auto& addr : dev.addresses) {
                    nlohmann::json a;
                    a["address"] = addr.address;
                    a["port"] = addr.port;
                    d["addresses"].push_back(a);
                }
                payload["devices"].push_back(d);
            }
            tether::set_discovered_devices(payload["devices"]);
            tether::broadcast_local_event(payload.dump());
        });

        tcp_srv.set_peers_changed_callback([&discovery] { discovery.refresh(); });

        tether::set_lan_trust_changed_handler([&discovery] {
            discovery.republish();
            // dials known peers on a network that just became trusted
            discovery.refresh();
            tether::broadcast_local_event(tether::build_bt_status().dump());
        });
    }

    tether::WaylandContext wayland_srv(loop);
    tether::g_wayland = &wayland_srv;
    wayland_srv.set_clipboard_callback([](const std::string& text) {
        if (!tether::clipboard_auto_share())
            return;
        nlohmann::json j;
        j["command"] = "clipboard_updated";
        j["content"] = text;
        // replace bad UTF-8 instead of throwing; a clipboard
        // app can still mislabel binary as text/plain. Don't abort the daemon.
        tether::broadcast_message(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        if (!text.empty())
            tether::ring_doorbell(tether::bluetooth::RING_CLIPBOARD);
    });
    wayland_srv.set_clipboard_image_callback([](const std::string& png) {
        if (!tether::clipboard_auto_share())
            return;
        tether::broadcast_clipboard_image(png);
        tether::ring_doorbell(tether::bluetooth::RING_CLIPBOARD);
    });
    wayland_srv.init();

    tether::FileReceiveManager file_mgr;
    tether::DesktopNotifier notifier;
    const bool notifier_ready = notifier.init();
    if (!notifier_ready) {
        debug::log(ERR, "Warning: desktop notifications unavailable");
    }
    file_mgr.set_on_complete([&notifier, notifier_ready](const std::filesystem::path& path, size_t bytes_written) {
        tether::record_received_file(path, bytes_written);
        if (notifier_ready)
            notifier.notify_file_arrived(path);
    });
    tether::g_file_manager = &file_mgr;

    notifier.set_copy_handler([&loop](const std::string& code, const std::string& handle) {
        // libnotify dispatches actions on its own thread; the clipboard belongs to the loop.
        loop.post([code] {
            if (tether::g_wayland)
                tether::g_wayland->copy_to_clipboard(code);
        });

        // copying the code is having read the message
        if (!handle.empty())
            tether::bluetooth::mark_messages_read_async({handle}, true);
    });

    notifier.set_network_trust_handler([&loop](const std::string& key, bool trust) {
        loop.post([key, trust] {
            tether::update_lan_trust({{"command", trust ? "trust_network" : "decline_network"}, {"key", key}});
        });
    });

    // missed popup is offered again on a later sighting. "Not now" stops it for good.
    constexpr auto SUGGEST_AGAIN_AFTER = std::chrono::minutes(5);
    std::map<std::string, std::chrono::steady_clock::time_point> suggested_networks;
    suggest_network = [&notifier, notifier_ready, &suggested_networks, SUGGEST_AGAIN_AFTER](int ifindex,
                                                                                            const char* trigger) {
        if (tether::lan_trust_all())
            return;
        const auto config = tether::bluetooth::load_config();
        const auto now = std::chrono::steady_clock::now();
        for (const auto& net : tether::lan_networks()) {
            if ((ifindex != 0 && net.ifindex != ifindex) || net.trusted || config.declined_networks.contains(net.key))
                continue;
            const auto last = suggested_networks.find(net.key);
            if (last != suggested_networks.end() && now - last->second < SUGGEST_AGAIN_AFTER)
                continue;
            suggested_networks[net.key] = now;
            // The log is the only prompt a headless or container install gets.
            debug::log(WARN,
                       "Tether is hidden on {}, where a paired device is ({}). To show it there: "
                       "tether --trust-network {} (or tether --lan-scope all)",
                       net.name,
                       trigger,
                       net.key);
            if (notifier_ready)
                notifier.notify_network_trust(net.key, net.name);
        }
    };

    notifier.set_dismiss_handler([&loop](uint32_t uid) {
        if (!tether::dismiss_clears_phone())
            return;
        loop.post([uid] {
            if (tether::bluetooth::g_bt_connections)
                tether::bluetooth::g_bt_connections->perform_notification_action(
                    uid, tether::bluetooth::ancs::ActionId::Negative);
        });
    });

    notifier.set_reply_handler([&notifier](const std::string& thread, const std::string& body) {
        tether::send_bt_message_async(thread, body, {}, [&notifier](bool sent, const std::string& error) {
            if (!sent)
                notifier.notify({_("Messages"), _("Reply not sent"), error, {"dialog-error"}});
        });
    });

    if (notifier_ready) {
        int mdns_warn_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        if (mdns_warn_fd >= 0) {
            itimerspec spec{};
            spec.it_value.tv_sec = 15;
            timerfd_settime(mdns_warn_fd, 0, &spec, nullptr);
            loop.addFd(mdns_warn_fd, [&loop, &notifier](int fd) {
                uint64_t ticks = 0;
                ssize_t ignored = read(fd, &ticks, sizeof(ticks));
                (void)ignored;
                loop.removeFd(fd);
                close(fd);
                if (tether::mdns_available())
                    return;
                debug::log(ERR, "mDNS: still unavailable after 15s; notifying the user");
                notifier.notify({_("Tether"),
                                 _("This PC can't be discovered"),
                                 _("avahi-daemon isn't running, so Tether can't advertise itself on the "
                                   "network. Start it with: sudo systemctl enable --now avahi-daemon"),
                                 {"network-wireless-offline", "network-offline", "dialog-warning"},
                                 false,
                                 ""});
            });
        }
    }

    // BlueZ runs on its own GLib thread and wakes the loop through an eventfd
    // whenever the adapter or device set changes.
    tether::bluetooth::BluezMonitor bluez;
    tether::bluetooth::PhoneAudioFollower phone_audio;
    tether::bluetooth::ConnectionManager connections(
        bluez,
        [](const nlohmann::json& status) { tether::broadcast_local_event(status.dump()); },
        [&notifier](const tether::bluetooth::Message& message, bool backfill) {
            nlohmann::json event = tether::bluetooth::to_json(message);
            event["command"] = "bt_message";
            tether::broadcast_local_event(event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));

            std::string otp;
            if (!backfill && !message.outgoing) {
                otp = tether::otp_extract(message.body);
                tether::otp_publish(otp);
            }

            // ANCS deliberately shows no popup for Messages, because MAP is the
            // copy whose read state stays in sync with the phone. This is that popup.
            if (backfill || message.outgoing || message.read)
                return;

            const auto config = tether::bluetooth::load_config();
            const bool hide_unknown = config.hide_unknown_senders;
            std::string who;
            bool unknown = false;
            bool hidden = false;
            {
                std::lock_guard<std::mutex> lock(tether::bluetooth::message_store_mutex());
                who = tether::bluetooth::contact_store().name_for(message.thread_key);
                const auto& removed = tether::bluetooth::removed_threads();
                hidden = removed.hides(message);
                if (hide_unknown) {
                    const auto thread = tether::bluetooth::message_store().messages(
                        message.thread_key, 200, [&removed](const auto& m) { return !removed.hides(m); });
                    const bool replied =
                        std::any_of(thread.begin(), thread.end(), [](const auto& m) { return m.outgoing; });
                    unknown = tether::bluetooth::contact_store().is_unknown_sender(message.thread_key, replied);
                }
            }
            // hidden sender still pops up with a code,
            if (unknown && otp.empty() && !tether::bluetooth::is_short_code(message.thread_key))
                return;
            if (hidden && otp.empty())
                return;
            if (who.empty())
                who = message.peer_name.empty() ? message.peer_address : message.peer_name;
            tether::bluetooth::ancs::Notification as_notification;
            as_notification.app_id = tether::bluetooth::ancs::APP_ID_MESSAGES;
            if (config.app_icons_enabled)
                as_notification.icon_file = tether::app_icons::cached_icon(as_notification.app_id);
            // The reply action is only offered for a thread that has a route back.
            tether::bluetooth::Recipient recipient;
            std::string reply_error;
            const bool repliable =
                !unknown && tether::bluetooth::recipient_from_thread_key(message.thread_key, recipient, reply_error);
            notifier.notify({_("Messages"),
                             who.empty() ? "iPhone" : who,
                             tether::popup_previews_enabled() ? message.body : std::string{},
                             tether::bluetooth::ancs::icon_candidates(as_notification),
                             false,
                             repliable ? message.thread_key : std::string{},
                             otp,
                             as_notification.app_id,
                             message.handle});
        });

    auto bt_config = tether::bluetooth::load_config();

    tether::secret::set_retention(bt_config.retention);
    tether::set_desktop_popups_enabled(bt_config.desktop_popups_enabled);
    tether::set_popup_previews_enabled(bt_config.popup_previews_enabled);
    tether::set_dismiss_clears_phone(bt_config.dismiss_clears_phone);
    tether::set_clipboard_auto_share(bt_config.clipboard_auto_share);

    // Pick the controller before the first capability, a second adapter never comes up bound to the wrong one.
    bluez.set_preferred_adapter(bt_config.adapter);

    // Handing the buds to the iPhone and taking them back after.
    struct Handoff {
        mutable std::mutex mutex;
        std::string released;
        bool busy = false;
        bool own_output = false;
        std::string profile;
        std::string volume;

        bool holding_buds() const {
            std::lock_guard<std::mutex> lock(mutex);
            return !released.empty();
        }
    };
    auto handoff = std::make_shared<Handoff>();

    // Set when the controller presents itself as Apple hardware, which is what makes
    // the buds offer ownership to this machine instead of only to the phone.
    std::atomic<bool> native_handoff{false};

    // Apple's own handoff: ownership moves over AAP with the link left up, driven by what the other
    // hosts report through the buds. Runs on the AirPods worker, the MPRIS watcher and the end of each
    // handoff thread, so deciding and marking busy is one step.
    std::function<void(const tether::bluetooth::AirPodsState&)> run_ownership;

    // Takes the buds back on its own thread; the caller has set `busy`. `for_play` is a player that
    // just started here, which the caller has paused: it takes the buds over from whoever holds them
    // and resumes once the sink is back.
    const auto reclaim = [handoff, &run_ownership](bool for_play) {
        std::thread([handoff, for_play, &run_ownership] {
            std::string address;
            std::string profile;
            std::string volume;
            bool ours = false;
            {
                std::lock_guard<std::mutex> lock(handoff->mutex);
                address = handoff->released;
                profile = handoff->profile;
                volume = handoff->volume;
                ours = handoff->own_output;
            }

            auto* airpods = tether::bluetooth::g_airpods;
            const bool reclaimed = airpods && (for_play || !airpods->state().peer_busy());
            if (reclaimed && for_play)
                airpods->take_over();
            else if (reclaimed)
                airpods->set_ownership(true);

            // Buds given up without taking the card down only need the claim.
            if (reclaimed && !address.empty()) {
                if (profile.empty())
                    profile = tether::audio::release_bluez_card(address);
                bool sink_back = true;
                if (!profile.empty()) {
                    sink_back = tether::audio::restore_bluez_card(address, profile);
                    if (!sink_back)
                        debug::log(WARN, "airpods: the Bluetooth card for {} did not return to {}", address, profile);
                }
                if (sink_back && ours)
                    sink_back = tether::audio::restore_default_sink(address, SINK_RETURN_TIMEOUT_MS);
                if (sink_back && !profile.empty())
                    std::this_thread::sleep_for(std::chrono::seconds(SINK_SETTLE_SECONDS));
                if (!volume.empty() && !tether::audio::set_sink_volume(tether::audio::bluez_sink(address), volume))
                    debug::log(WARN, "airpods: could not restore the volume on the new sink for {}", address);
                debug::log(sink_back ? INFO : WARN,
                           sink_back ? "airpods: took the buds back"
                                     : "airpods: took the buds back, but their sink did not return");
            }
            if (!reclaimed)
                debug::log(INFO, "airpods: the other host is playing through the buds again; leaving them to it");
            else if (tether::g_media)
                tether::g_media->resume();

            {
                std::lock_guard<std::mutex> lock(handoff->mutex);
                if (reclaimed) {
                    handoff->released.clear();
                    handoff->profile.clear();
                    handoff->volume.clear();
                } else {
                    handoff->profile = profile;
                }
                handoff->busy = false;
            }
            if (tether::bluetooth::g_airpods)
                run_ownership(tether::bluetooth::g_airpods->state());
        }).detach();
    };

    run_ownership = [handoff, reclaim, &run_ownership](const tether::bluetooth::AirPodsState& state) {
        const auto config = tether::bluetooth::load_config();

        std::string target;
        auto action = tether::bluetooth::HandoffAction::None;
        {
            std::lock_guard<std::mutex> lock(handoff->mutex);
            if (handoff->busy || !tether::bluetooth::g_airpods)
                return;
            const bool released_now = !handoff->released.empty();
            target = released_now ? handoff->released : state.address;
            if (target.empty())
                return;
            action = tether::bluetooth::ownership_action(
                state.peer_busy(), released_now, config.airpods_handoff && config.airpods_enabled);
            if (action == tether::bluetooth::HandoffAction::None)
                return;
            handoff->busy = true;
            if (action == tether::bluetooth::HandoffAction::Release)
                handoff->released = target;
        }

        if (action == tether::bluetooth::HandoffAction::Reclaim) {
            reclaim(false);
            return;
        }

        // Pause first: a card switched off under a playing stream sends it to the speakers.
        const bool streaming = state.local_audio;
        std::thread([handoff, target, streaming, &run_ownership] {
            const size_t paused = tether::g_media ? tether::g_media->pause() : 0;
            const std::string sink = tether::audio::bluez_sink(target);
            const bool ours = !sink.empty() && tether::audio::default_sink() == sink;
            const std::string volume = tether::audio::sink_volume(sink);
            const bool held = streaming || paused > 0 || (tether::g_media && tether::g_media->holding());
            if (held)
                tether::audio::sink_quiet(sink, SINK_QUIET_TIMEOUT_MS);
            const std::string profile = held ? tether::audio::release_bluez_card(target) : std::string{};
            if (tether::bluetooth::g_airpods)
                tether::bluetooth::g_airpods->set_ownership(false);
            debug::log(INFO,
                       "airpods: gave the buds to the other host (paused {}, card {}, volume {})",
                       paused,
                       profile.empty() ? "left alone" : profile + " -> off",
                       volume.empty() ? "unknown" : volume);
            {
                std::lock_guard<std::mutex> lock(handoff->mutex);
                handoff->own_output = ours;
                handoff->volume = volume;
                handoff->profile = profile;
                handoff->busy = false;
            }
            if (tether::bluetooth::g_airpods)
                run_ownership(tether::bluetooth::g_airpods->state());
        }).detach();
    };

    // A player starting here takes the buds, the way playing on a Mac does. With the card down the
    // player is paused at once, so nothing reaches the speakers, and the reclaim resumes it.
    const auto on_local_play = [handoff, reclaim, &native_handoff](const std::string& player, bool playing) {
        auto* airpods = tether::bluetooth::g_airpods;
        if (!airpods || !tether::g_media)
            return;
        airpods->set_streaming(!tether::g_media->playing().empty());
        const auto config = tether::bluetooth::load_config();
        if (!playing || !native_handoff.load() || !config.airpods_enabled || !config.airpods_handoff)
            return;
        const auto state = airpods->state();
        if (state.status != tether::bluetooth::AirPodsStatus::Live)
            return;

        bool released = false;
        {
            std::lock_guard<std::mutex> lock(handoff->mutex);
            if (!tether::bluetooth::takes_over_for_play(state.owns, state.peer_call, handoff->busy))
                return;
            handoff->busy = true;
            released = !handoff->released.empty();
        }
        debug::log(INFO, "airpods: {} started playing here, taking the buds", player);
        // The players the release paused stay paused: the user already chose what plays.
        if (released) {
            tether::g_media->forget();
            tether::g_media->pause();
        }
        reclaim(true);
    };

    // AirPods battery arrives on its own L2CAP channel, not through BlueZ.
    tether::MediaControl media;

    struct {
        tether::bluetooth::EarState ear;
        std::optional<bool> owns;
    } prev;

    tether::bluetooth::AirPodsWatcher airpods(
        [&media, &prev, handoff, &native_handoff, &run_ownership](const tether::bluetooth::AirPodsState& state) {
            const auto config = tether::bluetooth::load_config();
            const auto mode = config.airpods_enabled ? config.airpods_pause : tether::bluetooth::PauseMode::Never;
            switch (tether::bluetooth::ear_media_action(prev.ear, state.ear, mode, media.holding())) {
            case tether::bluetooth::MediaAction::Pause:
                if (const size_t paused = media.pause())
                    debug::log(INFO, "airpods: paused {} player(s), a bud came out", paused);
                break;
            case tether::bluetooth::MediaAction::Resume:
                if (const size_t resumed = media.resume())
                    debug::log(INFO, "airpods: resumed {} player(s), the buds went back in", resumed);
                break;
            case tether::bluetooth::MediaAction::None:
                break;
            }

            if (state.address.empty() && !handoff->holding_buds())
                media.forget();

            // Losing the owner bit is the first sign another host has taken the buds.
            if (native_handoff.load() && prev.owns.value_or(false) && state.owns == false && state.local_audio &&
                !handoff->holding_buds()) {
                if (const size_t paused = media.pause())
                    debug::log(INFO, "airpods: paused {} player(s), the phone took the buds", paused);
            }
            prev.owns = state.owns;

            if (native_handoff.load())
                run_ownership(state);

            prev.ear = state.ear;

            tether::broadcast_local_event(tether::bluetooth::to_json(state).dump());
        },
        [&media](tether::bluetooth::StemPress press) {
            if (press != tether::bluetooth::StemPress::Single)
                return;
            debug::log(INFO, "airpods: stem press, toggled {} player(s)", media.toggle());
        });
    const auto run_handoff = [&bluez, &media, handoff, &native_handoff](const nlohmann::json& calls) {
        // Ownership handoff follows the phone's own smart-routing reports instead.
        if (native_handoff.load())
            return;

        const auto config = tether::bluetooth::load_config();
        const bool active = tether::bluetooth::call_wants_audio(calls);

        std::string target;
        bool released_now = false;
        {
            std::lock_guard<std::mutex> lock(handoff->mutex);
            if (handoff->busy)
                return;
            released_now = !handoff->released.empty();
            target = handoff->released;
        }

        // The snapshot has to outlive the pointer into it.
        const auto snapshot = bluez.snapshot();
        const auto* device = tether::bluetooth::find_airpods(snapshot);
        if (!released_now && device)
            target = device->address;

        const auto action = tether::bluetooth::handoff_action(
            active, device != nullptr, released_now, config.airpods_handoff && config.airpods_enabled);
        if (action == tether::bluetooth::HandoffAction::None || target.empty())
            return;

        {
            std::lock_guard<std::mutex> lock(handoff->mutex);
            handoff->busy = true;
        }

        if (action == tether::bluetooth::HandoffAction::Release) {
            media.pause();
            const bool ours = tether::audio::default_sink() == tether::audio::bluez_sink(target);
            {
                std::lock_guard<std::mutex> lock(handoff->mutex);
                handoff->released = target;
                handoff->own_output = ours;
            }
            std::string err;
            const bool ok = tether::bluetooth::disconnect_device(bluez, target, err);
            std::lock_guard<std::mutex> lock(handoff->mutex);
            handoff->busy = false;
            if (ok) {
                debug::log(INFO, "airpods: handed the buds to the iPhone for a call");
            } else {
                handoff->released.clear();
                debug::log(WARN, "airpods: could not release the buds: {}", err);
            }
            return;
        }

        std::thread([handoff, target] {
            // The phone does not drop them the instant the call ends.
            std::this_thread::sleep_for(std::chrono::seconds(HANDOFF_SETTLE_SECONDS));
            bool ok = false;
            for (int attempt = 0; attempt < HANDOFF_RECLAIM_ATTEMPTS && !ok; ++attempt) {
                std::string err;
                ok = tether::bluetooth::g_bluez &&
                     tether::bluetooth::connect_device(*tether::bluetooth::g_bluez, target, err);
                if (!ok) {
                    debug::log(DEBUG, "airpods: reclaim attempt {} failed: {}", attempt + 1, err);
                    std::this_thread::sleep_for(std::chrono::seconds(HANDOFF_SETTLE_SECONDS));
                }
            }
            bool ours = false;
            {
                std::lock_guard<std::mutex> lock(handoff->mutex);
                ours = handoff->own_output;
            }
            // The buds are back on the link, but their sink takes a moment longer.
            if (ok && ours)
                tether::audio::restore_default_sink(target, SINK_RETURN_TIMEOUT_MS);
            if (tether::g_media) {
                if (ok)
                    tether::g_media->resume();
                else
                    tether::g_media->forget();
            }
            debug::log(ok ? INFO : WARN,
                       ok ? "airpods: took the buds back after the call"
                          : "airpods: the buds did not come back; leaving them to the phone");
            std::lock_guard<std::mutex> lock(handoff->mutex);
            handoff->released.clear();
            handoff->busy = false;
        }).detach();
    };

    // The buds this callback last saw connected, so the profile check runs on the connect edge.
    std::string airpods_at;
    const auto follow_airpods = [&bluez, &airpods, &native_handoff, handoff, &airpods_at]() {
        const auto snapshot = bluez.snapshot();
        const auto* device = tether::bluetooth::find_airpods(snapshot);
        // The buds report this machine back in their own peer list.
        const auto* adapter = tether::bluetooth::preferred_adapter(snapshot, bluez.preferred_adapter_id());
        native_handoff.store(adapter != nullptr && adapter->presents_as_apple());
        const std::string now_at = device != nullptr ? device->address : std::string{};
        if (!now_at.empty() && now_at != airpods_at && !handoff->holding_buds())
            tether::audio::revive_bluez_card(now_at);
        airpods_at = now_at;
        airpods.set_device(device ? device->address : std::string{},
                           device ? device->name : std::string{},
                           adapter ? adapter->address : std::string{});
    };
    airpods.set_enabled(bt_config.airpods_enabled);

    // Tells a bonded phone where to dial when mDNS is blocked.
    std::optional<tether::bluetooth::LanInfoService> lan_info;
    const auto place_lan_info = [&bluez, &lan_info]() {
        const auto snapshot = bluez.snapshot();
        const auto* adapter = tether::bluetooth::preferred_adapter(snapshot, bluez.preferred_adapter_id());
        lan_info->set_adapter(adapter ? adapter->path : std::string{});
    };

    if (bluez.start()) {
        tether::bluetooth::g_bluez = &bluez;
        lan_info.emplace(bluez, hostname, port, tether::Crypto::instance().get_my_fingerprint());
        // bonded phone reads this only when it found no daemon on its network
        lan_info->set_read_handler([&loop, &suggest_network] {
            loop.post([&suggest_network] {
                const auto networks = tether::lan_networks();
                const bool any_trusted =
                    std::any_of(networks.begin(), networks.end(), [](const auto& n) { return n.trusted; });
                const std::string uplink = tether::default_route_ifname();
                if (suggest_network && !any_trusted && !uplink.empty())
                    suggest_network(static_cast<int>(if_nametoindex(uplink.c_str())), "bluetooth read");
            });
        });
        // wakes a suspended phone to fetch files or offer the clipboard; the data then goes over TLS
        lan_info->set_ring_subscription_handler(
            [&loop](bool) { loop.post([] { tether::broadcast_local_event(tether::build_bt_status().dump()); }); });
        tether::set_doorbell([&lan_info](const std::string& kind, const std::string& to) { lan_info->ring(kind, to); },
                             [&lan_info] { return lan_info->ring_subscribed(); });
        place_lan_info();
        tether::bluetooth::g_airpods = &airpods;
        tether::g_media = &media;
        media.watch(on_local_play);
        phone_audio.configure(tether::bluetooth::supervised_address(bt_config), bt_config.phone_audio);
        tether::bluetooth::g_phone_audio = &phone_audio;
        loop.addFd(bluez.event_fd(), [&bluez, &follow_airpods, &phone_audio, &place_lan_info](int) {
            bluez.drain();
            place_lan_info();
            tether::broadcast_local_event(tether::build_bt_devices().dump());
            tether::broadcast_local_event(tether::build_bt_status().dump());
            follow_airpods();
            phone_audio.update(bluez.snapshot(), bluez.connection());
        });
        follow_airpods();
        phone_audio.update(bluez.snapshot(), bluez.connection());
        auto cap = bluez.capability();
        debug::log(INFO, "Bluetooth: {} mode", tether::bluetooth::to_string(cap.mode));
        for (const auto& reason : cap.reasons)
            debug::log(INFO, "Bluetooth: {}", reason);

        // Supervise the selected iPhone's bearers and OBEX sessions. ANCS is only
        // attempted when the controller can carry it and pairing produced a bond
        // that covers LE.
        tether::bluetooth::g_bt_connections = &connections;

        tether::bluetooth::set_group_replies_enabled(bt_config.group_messages_enabled &&
                                                     bt_config.ancs_content_enabled && bt_config.ancs_enabled);
        tether::bluetooth::reload_group_rosters();

        {
            connections.set_notification_handlers(
                [&notifier](const tether::bluetooth::ancs::Notification& notification) {
                    // Messages notifications are the only side channel that says
                    // which conversation a MAP message belongs to.
                    if (!notification.pre_existing && notification.app_id == tether::bluetooth::ancs::APP_ID_MESSAGES) {
                        tether::bluetooth::observe_message_notification(notification.title,
                                                                        notification.subtitle,
                                                                        notification.body,
                                                                        static_cast<int64_t>(std::time(nullptr)));
                    }

                    // A code in the backlog is stale.
                    std::string otp;
                    if (!notification.pre_existing)
                        otp = tether::otp_extract(notification.title + "\n" + notification.subtitle + "\n" +
                                                  notification.body);
                    tether::otp_publish(otp);

                    nlohmann::json event = tether::bluetooth::ancs::to_json(notification);
                    event["command"] = "bt_notification";
                    tether::broadcast_local_event(event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));

                    // Messages already arrive over MAP with read state that stays
                    // in sync, so a popup here would be the second copy.
                    if (!tether::bluetooth::ancs::should_show_desktop_popup(notification) ||
                        tether::bluetooth::load_config().muted_apps.contains(notification.app_id))
                        return;

                    const std::string title = notification.title.empty() ? notification.app_name : notification.title;
                    // Some apps put the whole notification in the subtitle and leave the message empty.
                    const std::string body = notification.body.empty() ? notification.subtitle : notification.body;
                    notifier.notify({notification.app_name,
                                     title.empty() ? "iPhone" : title,
                                     tether::popup_previews_enabled() ? body : std::string{},
                                     tether::bluetooth::ancs::icon_candidates(notification),
                                     notification.silent,
                                     "",
                                     otp,
                                     notification.app_id,
                                     "",
                                     notification.uid,
                                     tether::bluetooth::ancs::clears_on_dismiss(notification)});
                },
                [&notifier](uint32_t uid) {
                    notifier.withdraw(uid);
                    nlohmann::json event;
                    event["command"] = "bt_notification_removed";
                    event["uid"] = uid;
                    tether::broadcast_local_event(event.dump());
                });
        }

        connections.set_call_handler([&run_handoff](const nlohmann::json& calls) {
            run_handoff(calls);

            nlohmann::json event;
            event["command"] = "bt_calls";
            event["calls"] = calls;
            tether::broadcast_local_event(event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        });

        connections.set_call_history_handler([](const nlohmann::json& history) {
            nlohmann::json event;
            event["command"] = "bt_call_history";
            event["calls"] = history;
            tether::broadcast_local_event(event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        });

        connections.start(tether::bluetooth::supervised_address(bt_config), bt_config.ancs_enabled);
    } else {
        debug::log(INFO, "Bluetooth unavailable; messages and notifications are disabled");
    }

    debug::log(INFO, "tetherd is running. Press Ctrl-C to stop.");
    loop.run();

    tether::set_lan_trust_changed_handler(nullptr);
    // discovery destructor calls unpublish() automatically
    debug::log(INFO, "tetherd shutdown complete.");

    // explicitly null globals to be safe during final stack unwinding
    tether::bluetooth::g_bt_connections = nullptr;
    connections.stop();
    tether::bluetooth::g_bluez = nullptr;
    tether::bluetooth::g_phone_audio = nullptr;
    tether::set_doorbell({}, {});
    lan_info.reset();
    bluez.stop();
    tether::g_wayland = nullptr;
    tether::g_file_manager = nullptr;
    g_loop = nullptr;

    return g_exit_code;
}
