#include "airpods_handoff.hpp"
#include "message_popups.hpp"
#include "network_suggester.hpp"
#include "notification.hpp"
#ifdef TETHER_CAMERA
#include "camera.hpp"
#endif
#include <algorithm>
#include <atomic>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <tether/audio.hpp>
#include <tether/bluetooth/airpods.hpp>
#include <tether/bluetooth/airpods_nearby.hpp>
#include <tether/bluetooth/config.hpp>
#include <tether/bluetooth/connection.hpp>
#include <tether/bluetooth/lan_info.hpp>
#include <tether/bluetooth/monitor.hpp>
#include <tether/bluetooth/pairing.hpp>
#include <tether/bluetooth/phone_audio.hpp>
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

using namespace tether;

EpollEventLoop* g_loop = nullptr;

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

// The state dir log that stdout and stderr go to
static std::string g_log_path;
constexpr off_t LOG_MAX_BYTES = 5 * 1024 * 1024;
constexpr time_t LOG_CHECK_SECONDS = 3600;

static bool env_enabled(const char* name) {
    const char* value = std::getenv(name);
    return value && std::string_view(value) == "1";
}

// Points stdout and stderr at the log via dup2
static bool open_log() {
    const int fd = open(g_log_path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    dup2(fd, STDERR_FILENO);
    dup2(fd, STDOUT_FILENO);
    close(fd);
    return true;
}

// Append stderr/stdout to the log unless attached to a terminal
static void redirect_output_to_log() {
    if (env_enabled("TETHER_LOG_STDERR") || isatty(STDERR_FILENO))
        return;
    try {
        g_log_path = get_state_dir() + "/tetherd.log";
        if (!open_log())
            g_log_path.clear();
    } catch (const std::exception&) {
        // Losing the log is survivable; failing to start is not.
        g_log_path.clear();
    }
}

// Keeps one previous log once the current one is over the limit
static void rotate_log() {
    struct stat st{};
    if (g_log_path.empty() || stat(g_log_path.c_str(), &st) != 0 || st.st_size <= LOG_MAX_BYTES)
        return;
    if (std::rename(g_log_path.c_str(), (g_log_path + ".1").c_str()) == 0)
        open_log();
}

// Only the instance holding the lock may call this, it replaces the log file
static void maintain_log(EpollEventLoop& loop) {
    if (g_log_path.empty())
        return;
    struct stat st{};
    if (stat(g_log_path.c_str(), &st) == 0 && (st.st_mode & 077) && unlink(g_log_path.c_str()) == 0)
        open_log();
    rotate_log();

    const int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (timer < 0)
        return;
    itimerspec spec{};
    spec.it_value.tv_sec = LOG_CHECK_SECONDS;
    spec.it_interval.tv_sec = LOG_CHECK_SECONDS;
    timerfd_settime(timer, 0, &spec, nullptr);
    loop.addFd(timer, [](int fd) {
        uint64_t ticks = 0;
        (void)!read(fd, &ticks, sizeof(ticks));
        rotate_log();
    });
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

// Stops the loop with a failure when the session bus goes away, so systemd restarts us on the new one.
class SessionBusGuard {
public:
    explicit SessionBusGuard(EpollEventLoop& loop) {
        if (lost_.fd < 0)
            return;
        loop.addFd(lost_.fd, [&loop](int fd) {
            uint64_t count = 0;
            (void)!read(fd, &count, sizeof(count));
            debug::log(WARN, "The session bus went away; stopping so that a fresh tetherd starts on the new one.");
            loop.stop();
        });
        watcher_.start();
    }

private:
    struct EventFd {
        int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        ~EventFd() {
            if (fd >= 0)
                close(fd);
        }
    };

    // Declared before the watcher so the fd is closed only after its thread has joined.
    EventFd lost_;
    SessionBusWatcher watcher_{[fd = lost_.fd] {
        g_exit_code = 1;
        const uint64_t one = 1;
        (void)!write(fd, &one, sizeof(one));
    }};
};

static void start_camera(TcpServer& tcp_srv) {
#ifdef TETHER_CAMERA
    if (camera_supported()) {
        tcp_srv.set_camera_handler(start_camera_stream);
        start_camera_node();
    } else {
        debug::log(WARN, "camera: this FFmpeg has no H.264 decoder; the phone camera is disabled");
    }
#else
    (void)tcp_srv;
#endif
}

static void warn_if_hidden() {
    if (lan_off())
        debug::log(INFO, "Wi-Fi is off; Bluetooth only. Turn it on with tether --lan-scope trusted");
    if (lan_scope() != bluetooth::LanScope::Trusted)
        return;
    std::string hidden;
    bool any_trusted = false;
    for (const auto& net : lan_networks()) {
        any_trusted |= net.trusted;
        hidden += (hidden.empty() ? "" : ", ") + net.name + " (" + net.key + ")";
    }
    if (!any_trusted && !hidden.empty())
        debug::log(WARN,
                   "Tether is hidden on every current network: {}. Show it on one with "
                   "tether --trust-network <key>, or everywhere with tether --lan-scope all",
                   hidden);
}

// Reestablishes sessions with the peers we already trust, on trusted networks only.
// Runs on avahi's poll thread.
static void dial_known_peers(EpollEventLoop& loop,
                             TcpServer& tcp_srv,
                             NetworkSuggester& suggester,
                             const std::vector<DiscoveredDevice>& devices) {
    const std::string my_fp = Crypto::instance().get_my_fingerprint();
    for (const auto& dev : devices) {
        if (dev.addresses.empty() || !Crypto::instance().is_host_known(dev.fingerprint))
            continue;

        const auto trusted = std::find_if(
            dev.addresses.begin(), dev.addresses.end(), [](const auto& a) { return lan_ifindex_trusted(a.ifindex); });
        if (trusted == dev.addresses.end()) {
            loop.post(
                [&suggester, ifindex = dev.addresses.front().ifindex] { suggester.suggest(ifindex, "peer seen"); });
            continue;
        }
        if (!should_dial_peer(my_fp, dev.fingerprint, true))
            continue;

        loop.post([&tcp_srv, host = trusted->address, port = trusted->port, name = dev.name, fp = dev.fingerprint]() {
            tcp_srv.connect_peer(host, port, name, fp);
        });
    }
}

// Advertises this daemon on the local network via mDNS and looks for its peers.
static void start_discovery(Discovery& discovery,
                            EpollEventLoop& loop,
                            TcpServer& tcp_srv,
                            NetworkSuggester& suggester,
                            const std::string& hostname,
                            uint16_t port) {
    discovery.publish(hostname, port, Crypto::instance().get_my_fingerprint());

    discovery.start_continuous_browse([&loop, &tcp_srv, &suggester](const std::vector<DiscoveredDevice>& devices) {
        dial_known_peers(loop, tcp_srv, suggester, devices);
        publish_discovered_devices(devices);
    });
}

// Closes the listener and every session, and leaves mDNS.
static void go_offline(Discovery& discovery, TcpServer& tcp_srv) {
    discovery.stop_continuous_browse();
    discovery.unpublish();
    tcp_srv.stop();
    publish_discovered_devices({});
    debug::log(INFO, "Wi-Fi is off; Bluetooth only");
}

// Sends what is copied here to the paired devices.
static void share_clipboard(WaylandContext& wayland) {
    wayland.set_clipboard_callback([](const std::string& text) {
        if (!clipboard_auto_share())
            return;
        nlohmann::json j;
        j["command"] = "clipboard_updated";
        j["content"] = text;
        // replace bad UTF-8 instead of throwing; a clipboard
        // app can still mislabel binary as text/plain. Don't abort the daemon.
        broadcast_message(dump_lossy(j));
        if (!text.empty())
            ring_doorbell(bluetooth::RING_CLIPBOARD);
    });
    wayland.set_clipboard_image_callback([](const std::string& png) {
        if (!clipboard_auto_share())
            return;
        broadcast_clipboard_image(png);
        ring_doorbell(bluetooth::RING_CLIPBOARD);
    });
}

// What the buttons on a desktop popup do.
static void wire_notifier(DesktopNotifier& notifier, EpollEventLoop& loop) {
    notifier.set_copy_handler([&loop](const std::string& code, const std::string& handle) {
        // libnotify dispatches actions on its own thread; the clipboard belongs to the loop.
        loop.post([code] {
            if (g_wayland)
                g_wayland->copy_to_clipboard(code);
        });

        // copying the code is having read the message
        if (!handle.empty())
            bluetooth::mark_messages_read_async({handle}, true);
    });

    notifier.set_network_trust_handler([&loop](const std::string& key, bool trust) {
        loop.post([key, trust] {
            update_lan_trust({{"command", trust ? "trust_network" : "decline_network"}, {"key", key}});
        });
    });

    notifier.set_dismiss_handler([&loop](uint32_t uid) {
        if (!dismiss_clears_phone())
            return;
        loop.post([uid] {
            if (bluetooth::g_bt_connections)
                bluetooth::g_bt_connections->perform_notification_action(uid, bluetooth::ancs::ActionId::Negative);
        });
    });

    notifier.set_reply_handler([&notifier](const std::string& thread, const std::string& body) {
        send_bt_message_async(thread, body, {}, [&notifier](bool sent, const std::string& error) {
            if (!sent)
                notifier.notify({.app_name = _("Messages"),
                                 .summary = _("Reply not sent"),
                                 .body = error,
                                 .icons = {"dialog-error"}});
        });
    });
}

// Tells the user when avahi-daemon has still not answered 15 seconds from now.
static void warn_if_mdns_missing(EpollEventLoop& loop, DesktopNotifier& notifier) {
    const int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (timer < 0)
        return;
    itimerspec spec{};
    spec.it_value.tv_sec = 15;
    timerfd_settime(timer, 0, &spec, nullptr);
    loop.addFd(timer, [&loop, &notifier](int fd) {
        uint64_t ticks = 0;
        (void)!read(fd, &ticks, sizeof(ticks));
        loop.removeFd(fd);
        close(fd);
        if (mdns_available() || lan_off())
            return;
        debug::log(ERR, "mDNS: still unavailable after 15s; notifying the user");
        notifier.notify({.app_name = _("Tether"),
                         .summary = _("This PC can't be discovered"),
                         .body = _("avahi-daemon isn't running, so Tether can't advertise itself on the "
                                   "network. Start it with: sudo systemctl enable --now avahi-daemon"),
                         .icons = {"network-wireless-offline", "network-offline", "dialog-warning"}});
    });
}

static void on_message(DesktopNotifier& notifier, const bluetooth::Message& message, bool backfill) {
    nlohmann::json event = bluetooth::to_json(message);
    event["command"] = "bt_message";
    broadcast_local_event(event);

    std::string otp;
    if (!backfill && !message.outgoing) {
        otp = otp_extract(message.body);
        otp_publish(otp);
    }

    // ANCS deliberately shows no popup for Messages, because MAP is the
    // copy whose read state stays in sync with the phone. This is that popup.
    // A backfill is announced as a batch, by the backfill handler.
    if (backfill)
        return;
    if (auto popup = message_popup(message, otp))
        notifier.notify(*popup);
}

static void on_notification(DesktopNotifier& notifier, const bluetooth::ancs::Notification& notification) {
    // Messages notifications are the only side channel that says
    // which conversation a MAP message belongs to.
    if (!notification.pre_existing && notification.app_id == bluetooth::ancs::APP_ID_MESSAGES) {
        bluetooth::observe_message_notification(
            notification.title, notification.subtitle, notification.body, static_cast<int64_t>(std::time(nullptr)));
    }

    if (!notification.pre_existing)
        bluetooth::observe_message_text(notification, static_cast<int64_t>(std::time(nullptr)));

    // A code in the backlog is stale.
    std::string otp;
    if (!notification.pre_existing)
        otp = otp_extract(notification.title + "\n" + notification.subtitle + "\n" + notification.body);
    otp_publish(otp);

    nlohmann::json event = bluetooth::ancs::to_json(notification);
    event["command"] = "bt_notification";
    broadcast_local_event(event);

    if (auto popup = notification_popup(notification, otp))
        notifier.notify(*popup);
}

static void on_notification_removed(DesktopNotifier& notifier, uint32_t uid) {
    notifier.withdraw(uid);
    broadcast_local_event(nlohmann::json{{"command", "bt_notification_removed"}, {"uid", uid}});
}

// Tells the user once per outage that texts have stopped while notifications work.
// supervisor / GLib threads
static void announce_stuck_messages(DesktopNotifier& notifier, const nlohmann::json& status) {
    static std::atomic<bool> announced{false};
    if (status.value("classic_connected", false) || status.value("map_open", false) ||
        status.value("pbap_open", false)) {
        announced = false;
        return;
    }
    if (!status.value("classic_stuck", false) || announced.exchange(true))
        return;
    NotificationSpec spec;
    spec.app_name = "Tether";
    spec.summary = _("iPhone messages are not arriving");
    spec.body = status.value("link_reason", "");
    spec.icons = {"bluetooth-disabled-symbolic"};
    notifier.notify(spec);
}

// Sends what the phone reports to local clients, the desktop and the AirPods handoff.
static void
    wire_connections(bluetooth::ConnectionManager& connections, DesktopNotifier& notifier, AirPodsHandoff& handoff) {
    connections.set_notification_handlers(
        [&notifier](const bluetooth::ancs::Notification& notification) { on_notification(notifier, notification); },
        [&notifier](uint32_t uid) { on_notification_removed(notifier, uid); });

    connections.set_call_handler([&handoff](const nlohmann::json& calls) {
        handoff.on_calls(calls);

        nlohmann::json event;
        event["command"] = "bt_calls";
        event["calls"] = calls;
        broadcast_local_event(event);
    });

    connections.set_call_history_handler([](const nlohmann::json& history) {
        nlohmann::json event;
        event["command"] = "bt_call_history";
        event["calls"] = history;
        broadcast_local_event(event);
    });

    connections.set_backfill_handler(
        [&notifier](const std::vector<bluetooth::Message>& messages, std::optional<int64_t> newest_known) {
            announce_missed_messages(notifier, messages, newest_known);
        });
}

static void apply_config(const bluetooth::Config& config) {
    secret::set_retention(config.retention);
    set_desktop_popups_enabled(config.desktop_popups_enabled);
    set_popup_previews_enabled(config.popup_previews_enabled);
    set_dismiss_clears_phone(config.dismiss_clears_phone);
    set_mark_read_on_phone(config.mark_read_on_phone);
    set_clipboard_auto_share(config.clipboard_auto_share);
}

// With wifi off dont advertise the gatt, so the doorbell doesnt wake the phone to dial a closed port
static void follow_adapter(bluetooth::LanInfoService& lan_info, const bluetooth::BluezMonitor& bluez) {
    const auto snapshot = bluez.snapshot();
    const auto* adapter = bluetooth::preferred_adapter(snapshot, bluez.preferred_adapter_id());
    lan_info.set_adapter(adapter && !lan_off() ? adapter->path : std::string{});
}

// Listens for paired AirPods while none is connected here.
static void follow_nearby(bluetooth::AirPodsNearby& nearby, const bluetooth::BluezMonitor& bluez) {
    const auto config = bluetooth::load_config();
    const auto snapshot = bluez.snapshot();
    const auto* adapter = bluetooth::preferred_adapter(snapshot, bluez.preferred_adapter_id());
    std::vector<std::string> buds;
    if (config.airpods_enabled && config.airpods_auto_connect && adapter && adapter->powered &&
        !bluetooth::find_airpods(snapshot)) {
        for (const auto& device : snapshot.devices)
            if (device.paired && device.adapter_path == adapter->path && device.looks_like_airpods())
                buds.push_back(device.address);
    }
    nearby.watch(buds.empty() ? std::string{} : adapter->path, buds);
}

// Connects buds that were just put in, once: a refusal or a failure waits for the next time.
static void connect_worn_buds(const std::string& address, const AirPodsHandoff& handoff) {
    auto* bluez = bluetooth::g_bluez;
    if (!bluez)
        return;
    const bluetooth::WearContext context{
        .connected = bluetooth::find_airpods(bluez->snapshot()) != nullptr,
        .disconnected_here = bluez->last_disconnect_reason(address) == bluetooth::REASON_LOCAL,
        .handed_over = handoff.handed_over(),
        .phone_call = bluetooth::g_bt_connections && bluetooth::call_wants_audio(bluetooth::g_bt_connections->calls()),
        .adapter_busy = bt_adapter_busy(),
    };
    if (const char* refusal = bluetooth::connect_refusal(context)) {
        debug::log(INFO, "airpods: not connecting the buds: {}", refusal);
        return;
    }
    debug::log(INFO, "airpods: connecting the buds");
    std::thread([bluez, address] {
        std::string err;
        if (!bluetooth::connect_device(*bluez, address, err))
            debug::log(INFO, "airpods: could not connect the buds: {}", err);
    }).detach();
}

static void wire_lan_info(bluetooth::LanInfoService& lan_info, EpollEventLoop& loop, NetworkSuggester& suggester) {
    // bonded phone reads this only when it found no daemon on its network
    lan_info.set_read_handler(
        [&loop, &suggester] { loop.post([&suggester] { suggester.suggest_uplink("bluetooth read"); }); });
    // wakes a suspended phone to fetch files or offer the clipboard; the data then goes over TLS
    lan_info.set_ring_subscription_handler([&loop](bool) { loop.post(publish_bt_status); });
    set_doorbell([&lan_info](const std::string& kind, const std::string& to) { lan_info.ring(kind, to); },
                 [&lan_info] { return lan_info.ring_subscribed(); });
}

static void log_capability(const bluetooth::Capability& capability) {
    debug::log(INFO, "Bluetooth: {} mode", bluetooth::to_string(capability.mode));
    for (const auto& reason : capability.reasons)
        debug::log(INFO, "Bluetooth: {}", reason);
}

int main(int argc, char** argv) {
    redirect_output_to_log();
    debug::verbose = env_enabled("TETHER_LOG_TRACE");
    init_locale();

    try {
        ensure_single_instance();
    } catch (const std::exception& e) {
        debug::log(ERR, "Initialization error: {}", e.what());
        return 1;
    }

    EpollEventLoop loop;
    maintain_log(loop);
    debug::log(INFO, "tetherd version {}", get_version());

    if (!Crypto::instance().init()) {
        debug::log(ERR, "Fatal: Failed to initialize OpenSSL mTLS engine.");
        return 1;
    }

    // Capture signals gracefully
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    std::signal(SIGPIPE, SIG_IGN); // Ignore SIGPIPE to prevent crash on closed connections

    SessionBusGuard session_bus(loop);
    g_loop = &loop;

    const uint16_t port = listen_port();
    if (port == 0) {
        debug::log(ERR, "Invalid TETHER_PORT: {}", std::getenv("TETHER_PORT"));
        return 1;
    }

    TcpServer tcp_srv(loop, port);
    start_camera(tcp_srv);
    UnixServer unix_srv(loop, tcp_srv);
    if (!unix_srv.start()) {
        debug::log(ERR, "Failed to start Unix server");
        return 1;
    }

    // The scope decides whether the port opens at all.
    lan_trust_start(loop);
    bool online = !lan_off();
    if (online && !tcp_srv.start()) {
        debug::log(ERR, "Failed to start TCP server");
        return 1;
    }
    warn_if_hidden();

    const std::string hostname = local_hostname();

    NetworkSuggester suggester;
    Discovery discovery;
    discovery.set_state_callback([](bool available) { set_mdns_available(available); });
    tcp_srv.set_peers_changed_callback([&discovery] { discovery.refresh(); });
    if (online)
        start_discovery(discovery, loop, tcp_srv, suggester, hostname, port);

    WaylandContext wayland_srv(loop);
    g_wayland = &wayland_srv;
    share_clipboard(wayland_srv);
    wayland_srv.init();

    FileReceiveManager file_mgr;
    DesktopNotifier notifier;
    const bool notifier_ready = notifier.init();
    if (!notifier_ready) {
        debug::log(ERR, "Warning: desktop notifications unavailable");
    }
    file_mgr.set_on_complete([&notifier, notifier_ready](const std::filesystem::path& path, size_t bytes_written) {
        record_received_file(path, bytes_written);
        if (notifier_ready)
            notifier.notify_file_arrived(path);
    });
    g_file_manager = &file_mgr;

    wire_notifier(notifier, loop);
    if (notifier_ready) {
        suggester.set_notifier(&notifier);
        warn_if_mdns_missing(loop, notifier);
    }

    // BlueZ runs on its own GLib thread and wakes the loop through an eventfd
    // whenever the adapter or device set changes.
    bluetooth::BluezMonitor bluez;
    bluetooth::PhoneAudioFollower phone_audio;
    bluetooth::ConnectionManager connections(
        bluez,
        [&notifier](const nlohmann::json& status) {
            broadcast_local_event(status);
            announce_stuck_messages(notifier, status);
        },
        [&notifier](const bluetooth::Message& message, bool backfill) { on_message(notifier, message, backfill); });

    const auto bt_config = bluetooth::load_config();

    apply_config(bt_config);
    // Pick the controller before the first capability, a second adapter never comes up bound to the wrong one.
    bluez.set_preferred_adapter(bt_config.adapter);

    // AirPods battery arrives on its own L2CAP channel, not through BlueZ.
    MediaControl media;
    AirPodsHandoff handoff(bluez, media);
    bluetooth::AirPodsWatcher airpods([&handoff](const bluetooth::AirPodsState& state) { handoff.on_state(state); },
                                      [&handoff](bluetooth::StemPress press) { handoff.on_stem(press); });
    airpods.set_enabled(bt_config.airpods_enabled);
    airpods.set_auto_connect(bt_config.airpods_auto_connect);
    std::optional<audio::StreamWatch> streams;

    // Tells a bonded phone where to dial when mDNS is blocked.
    std::optional<bluetooth::LanInfoService> lan_info;
    std::optional<bluetooth::AirPodsNearby> nearby;
    if (bluez.start()) {
        bluetooth::g_bluez = &bluez;
        lan_info.emplace(bluez, hostname, port, Crypto::instance().get_my_fingerprint());
        wire_lan_info(*lan_info, loop, suggester);
        follow_adapter(*lan_info, bluez);
        bluetooth::g_airpods = &airpods;
        nearby.emplace(bluez, [&loop, &handoff](const std::string& address) {
            loop.post([address, &handoff] { connect_worn_buds(address, handoff); });
        });
        follow_nearby(*nearby, bluez);
        g_media = &media;
        media.watch([&handoff](const std::string& player, bool playing) { handoff.on_local_play(player, playing); });
        streams.emplace([&handoff] { handoff.on_streams(); });
        phone_audio.configure(bluetooth::supervised_address(bt_config), bt_config.phone_audio);
        bluetooth::g_phone_audio = &phone_audio;
        loop.addFd(bluez.event_fd(), [&bluez, &handoff, &airpods, &phone_audio, &lan_info, &nearby](int) {
            bluez.drain();
            follow_adapter(*lan_info, bluez);
            broadcast_local_event(build_bt_devices());
            publish_bt_status();
            handoff.follow(airpods);
            follow_nearby(*nearby, bluez);
            phone_audio.update(bluez.snapshot(), bluez.connection());
        });
        handoff.follow(airpods);
        phone_audio.update(bluez.snapshot(), bluez.connection());
        log_capability(bluez.capability());

        // Supervise the selected iPhone's bearers and OBEX sessions. ANCS is only
        // attempted when the controller can carry it and pairing produced a bond
        // that covers LE.
        bluetooth::g_bt_connections = &connections;

        bluetooth::set_group_replies_enabled(bt_config.group_messages_enabled && bt_config.ancs_content_enabled &&
                                             bt_config.ancs_enabled);
        bluetooth::reload_group_rosters();

        wire_connections(connections, notifier, handoff);
        connections.start(bluetooth::supervised_address(bt_config), bt_config.ancs_enabled);
    } else {
        debug::log(INFO, "Bluetooth unavailable; messages and notifications are disabled");
    }

    set_lan_trust_changed_handler([&] {
        if (lan_off()) {
            if (online)
                go_offline(discovery, tcp_srv);
            online = false;
        } else if (!online) {
            online = tcp_srv.start();
            if (online)
                start_discovery(discovery, loop, tcp_srv, suggester, hostname, port);
        } else {
            discovery.republish();
            // dials known peers on a network that just became trusted
            discovery.refresh();
        }
        if (lan_info)
            follow_adapter(*lan_info, bluez);
        publish_bt_status();
    });

    debug::log(INFO, "tetherd is running. Press Ctrl-C to stop.");
    loop.run();

    set_lan_trust_changed_handler(nullptr);
    // discovery destructor calls unpublish() automatically
    debug::log(INFO, "tetherd shutdown complete.");

    // explicitly null globals to be safe during final stack unwinding
    bluetooth::g_bt_connections = nullptr;
    connections.stop();
    bluetooth::g_bluez = nullptr;
    bluetooth::g_phone_audio = nullptr;
    set_doorbell({}, {});
    lan_info.reset();
    nearby.reset();
    bluez.stop();
    g_wayland = nullptr;
    g_file_manager = nullptr;
    g_loop = nullptr;

    return g_exit_code;
}
