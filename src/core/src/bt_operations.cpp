#include "net_internal.hpp"
#include "tether/bluetooth/bmessage.hpp"
#include "tether/bluetooth/config.hpp"
#include "tether/bluetooth/connection.hpp"
#include "tether/bluetooth/monitor.hpp"
#include "tether/bluetooth/pairing.hpp"
#include "tether/bluetooth/phone_audio.hpp"
#include "tether/net.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <tether/i18n.hpp>
#include <thread>

namespace tether {

    // Guards against two pairing transactions racing for the same agent and
    // advertisement object paths.
    static std::atomic<bool> g_bt_pair_busy{false};

    constexpr int BT_CONFIRM_TIMEOUT_SECONDS = 60;
    static std::mutex g_bt_confirm_mutex;
    static std::condition_variable g_bt_confirm_cv;
    static int g_bt_confirm_answer = -1; // -1 pending, 0 declined, 1 accepted
    static std::string g_bt_confirm_operation_id;

    // A second StartDiscovery while one is running just gets stopped early by the
    // first one's StopDiscovery.
    static std::atomic<bool> g_bt_scan_busy{false};

    static constexpr int BT_SCAN_SECONDS = 20;

    void run_bt_scan() {
        nlohmann::json event;
        event["command"] = "bt_scan_result";

        if (g_bt_scan_busy.exchange(true)) {
            event["success"] = false;
            event["message"] = _("A Bluetooth scan is already running.");
            broadcast_local_event(event.dump());
            return;
        }

        std::string err;
        // Each tick republishes the device list, so the UI fills in as the phone
        // shows up rather than only at the end of the scan.
        const bool ok =
            bluetooth::g_bluez &&
            bluetooth::scan_devices(
                *bluetooth::g_bluez, BT_SCAN_SECONDS, []() { broadcast_local_event(build_bt_devices().dump()); }, err);

        g_bt_scan_busy = false;
        event["success"] = ok;
        event["message"] = ok ? _("Bluetooth scan finished.") : (err.empty() ? _("Bluetooth is unavailable.") : err);
        broadcast_local_event(build_bt_devices().dump());
        broadcast_local_event(event.dump());
    }

    void set_operation_id(nlohmann::json& event, const std::string& operation_id) {
        if (!operation_id.empty())
            event["operation_id"] = operation_id;
    }

    void send_bt_message_async(const std::string& thread,
                               const std::string& body,
                               const std::string& operation_id,
                               std::function<void(bool sent, const std::string& error)> on_done) {
        // PushMessage is a blocking OBEX transfer, so it cannot
        // run on the loop that has to keep serving the UI.
        std::thread([thread, body, operation_id, on_done = std::move(on_done)]() {
            std::string err;
            bluetooth::Message sent;
            nlohmann::json event;
            event["command"] = "bt_send_result";
            event["thread"] = thread;
            set_operation_id(event, operation_id);
            const bool success = bluetooth::send_message(thread, body, sent, err);
            event["success"] = success;
            if (success) {
                nlohmann::json message = bluetooth::to_json(sent);
                message["command"] = "bt_message";
                broadcast_local_event(message.dump());
            } else {
                event["message"] = err;
            }
            broadcast_local_event(event.dump());
            if (on_done)
                on_done(success, err);
        }).detach();
    }

    void answer_bt_pair_confirm(const std::string& operation_id, bool accept) {
        {
            std::lock_guard<std::mutex> lock(g_bt_confirm_mutex);
            if (!g_bt_confirm_operation_id.empty() && operation_id != g_bt_confirm_operation_id)
                return;
            g_bt_confirm_answer = accept ? 1 : 0;
        }
        g_bt_confirm_cv.notify_all();
    }

    // Runs on the BlueZ monitor's GLib thread, same as the local dialog it replaces.
    static bool ask_client_to_confirm(const std::string& code, const std::string& operation_id) {
        {
            std::lock_guard<std::mutex> lock(g_bt_confirm_mutex);
            g_bt_confirm_answer = -1;
            g_bt_confirm_operation_id = operation_id;
        }

        nlohmann::json event;
        event["command"] = "bt_pair_confirm_request";
        event["code"] = code;
        set_operation_id(event, operation_id);
        broadcast_local_event(event.dump());

        std::unique_lock<std::mutex> lock(g_bt_confirm_mutex);
        g_bt_confirm_cv.wait_for(
            lock, std::chrono::seconds(BT_CONFIRM_TIMEOUT_SECONDS), [] { return g_bt_confirm_answer >= 0; });
        const bool accepted = g_bt_confirm_answer == 1;
        g_bt_confirm_operation_id.clear();
        return accepted;
    }

    void run_bt_pair(const std::string& address,
                     std::optional<bluetooth::AuthStrategy> strategy,
                     const std::string& operation_id) {
        const auto fail = [&](const char* status, const char* message) {
            nlohmann::json event{
                {"command", "bt_pair_result"}, {"success", false}, {"status", status}, {"message", message}};
            set_operation_id(event, operation_id);
            broadcast_local_event(event.dump());
        };
        if (!bluetooth::g_bluez)
            return fail("error", _("Bluetooth is unavailable."));
        if (g_bt_pair_busy.exchange(true))
            return fail("busy", _("Another pairing attempt is already in progress."));

        auto config = bluetooth::load_config();
        auto result = bluetooth::pair_device(
            *bluetooth::g_bluez,
            address,
            strategy.value_or(config.auth_strategy),
            [operation_id](const std::string& step, const std::string& detail) {
                nlohmann::json event;
                event["command"] = "bt_pair_progress";
                event["step"] = step;
                event["detail"] = detail;
                set_operation_id(event, operation_id);
                broadcast_local_event(event.dump());
            },
            [operation_id](const std::string& code) { return ask_client_to_confirm(code, operation_id); },
            config.calls_enabled);

        if (result.success) {
            config.device_address = result.device_address;
            // A dual bond proves mirroring can work, so it turns the preference back on.
            // A BR/EDR-only bond must not turn it off.
            if (result.dual_bond)
                config.ancs_enabled = true;
            // Remember the transaction that bonded only when it produced a bond worth repeating.
            if (result.status == "paired" && result.dual_bond)
                config.auth_strategy = result.auth_strategy_used;
            config.enabled = true;
            bluetooth::save_config(config);
            // Point supervision at the device we just bonded with.
            if (bluetooth::g_bt_connections)
                bluetooth::g_bt_connections->set_device(bluetooth::supervised_address(config), config.ancs_enabled);
        }

        g_bt_pair_busy = false;
        nlohmann::json event = bluetooth::to_json(result);
        set_operation_id(event, operation_id);
        broadcast_local_event(event.dump());
        publish_bt_status();
    }

    void restart_supervision(bluetooth::Config config) {
        if (bluetooth::g_phone_audio)
            bluetooth::g_phone_audio->configure(bluetooth::supervised_address(config), config.phone_audio);
        if (bluetooth::g_bt_connections)
            bluetooth::g_bt_connections->set_device(bluetooth::supervised_address(config), config.ancs_enabled);
        publish_bt_status();
    }

    void run_bt_unpair(const std::string& address, const std::string& operation_id) {
        if (!bluetooth::g_bluez) {
            nlohmann::json event{
                {"command", "bt_unpair_result"}, {"success", false}, {"message", _("Bluetooth is unavailable.")}};
            set_operation_id(event, operation_id);
            broadcast_local_event(event.dump());
            return;
        }
        auto result = bluetooth::unpair_device(*bluetooth::g_bluez, address);
        nlohmann::json event = bluetooth::to_json(result);
        event["command"] = "bt_unpair_result";
        set_operation_id(event, operation_id);
        broadcast_local_event(event.dump());
        publish_bt_status();
    }

    // AirPods only: a manual disconnect of the supervised iPhone would fight its reconnects.
    void run_bt_airpods_connect(const std::string& address, bool connect) {
        bool ok = false;
        std::string err;
        if (!bluetooth::g_bluez) {
            err = _("Bluetooth is unavailable on this machine.");
        } else {
            bool airpods = false;
            for (const auto& device : bluetooth::g_bluez->snapshot().devices)
                airpods = airpods || (device.address == address && device.looks_like_airpods());
            if (!airpods)
                err = _("Not an AirPods device.");
            else if (connect)
                ok = bluetooth::connect_device(*bluetooth::g_bluez, address, err);
            else
                ok = bluetooth::disconnect_device(*bluetooth::g_bluez, address, err);
        }
        broadcast_local_event(
            nlohmann::json{{"command", "bt_airpods_connect_result"}, {"success", ok}, {"message", err}}.dump());
    }

    void run_bt_solicit() {
        nlohmann::json event;
        event["command"] = "bt_solicit_result";

        // The advert has two jobs: soliciting ANCS, and making iOS
        // reveal the Messages and Contacts toggles at all. A live
        // ANCS session says nothing about whether MAP's permission
        // has been granted, so refuse only when every profile the
        // advert could still surface is already open.
        const nlohmann::json live = build_bt_connection_status();
        if (live.value("ancs_ready", false) && live.value("map_open", false) && live.value("pbap_open", false)) {
            event["success"] = true;
            event["message"] = _("Notification mirroring is already active; nothing to do.");
            broadcast_local_event(event.dump());
            return;
        }

        std::string err;
        event["success"] = bluetooth::g_bluez && bluetooth::solicit_ancs(*bluetooth::g_bluez, err);
        event["message"] = event["success"]
                               // TRANSLATORS: "Show Message Notifications" and the Settings path are
                               // the iPhone's own wording; use Apple's for the target language.
                               ? _("Asked the iPhone to re-offer notification access. Watch the connection "
                                   "status. If it does not go active within a minute or two, toggle Show "
                                   "Message Notifications off and on in Settings > Bluetooth > (i) -- it can "
                                   "need re-granting even when it already looks enabled.")
                               : (err.empty() ? _("Bluetooth is unavailable.") : err);
        broadcast_local_event(event.dump());
    }

} // namespace tether
