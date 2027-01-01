#include "net_internal.hpp"
#include "tether/bluetooth/airpods.hpp"
#include "tether/bluetooth/config.hpp"
#include "tether/bluetooth/connection.hpp"
#include "tether/bluetooth/contacts.hpp"
#include "tether/bluetooth/monitor.hpp"
#include "tether/bluetooth/phone_audio.hpp"
#include "tether/bluetooth/removed_threads.hpp"
#include "tether/crypto.hpp"
#include "tether/discovery.hpp"
#include "tether/log.hpp"
#include "tether/net.hpp"
#include "tether/net_trust.hpp"
#include "tether/secret_store.hpp"
#include "tether/wayland.hpp"

#include <atomic>
#include <mutex>
#include <tether/i18n.hpp>
#include <tether/version.hpp>
#include <vector>

namespace tether {

    // last known mdns peers.
    static std::mutex g_discovered_mutex;
    static nlohmann::json g_discovered_devices = nlohmann::json::array();

    void set_discovered_devices(const nlohmann::json& devices) {
        std::lock_guard<std::mutex> lock(g_discovered_mutex);
        g_discovered_devices = devices.is_array() ? devices : nlohmann::json::array();
    }

    void publish_discovered_devices(const std::vector<DiscoveredDevice>& discovered) {
        nlohmann::json devices = nlohmann::json::array();
        for (const auto& device : discovered) {
            nlohmann::json addresses = nlohmann::json::array();
            for (const auto& addr : device.addresses)
                addresses.push_back({{"address", addr.address}, {"port", addr.port}});
            devices.push_back(
                {{"name", device.name}, {"fingerprint", device.fingerprint}, {"addresses", std::move(addresses)}});
        }
        set_discovered_devices(devices);
        broadcast_local_event(nlohmann::json{{"command", "discovery_result"}, {"devices", std::move(devices)}});
    }

    struct ReceivedFileInfo {
        std::string path;
        std::string filename;
        size_t bytes_written = 0;
    };

    static std::vector<ReceivedFileInfo> recent_received_files;

    static constexpr size_t kMaxRecentReceivedFiles = 16;

    void record_received_file(const std::filesystem::path& path, size_t bytes_written) {
        ReceivedFileInfo file;
        file.path = path.string();
        file.filename = path.filename().string();
        file.bytes_written = bytes_written;

        recent_received_files.insert(recent_received_files.begin(), file);
        if (recent_received_files.size() > kMaxRecentReceivedFiles) {
            recent_received_files.resize(kMaxRecentReceivedFiles);
        }

        nlohmann::json event;
        event["command"] = "file_received";
        event["path"] = file.path;
        event["filename"] = file.filename;
        event["bytes_written"] = file.bytes_written;
        broadcast_local_event(event);
    }

    static std::atomic<bool> g_mdns_available{false};

    bool mdns_available() { return g_mdns_available.load(); }

    nlohmann::json build_mdns_status() {
        return nlohmann::json{{"command", "mdns_status"}, {"available", g_mdns_available.load()}};
    }

    void set_mdns_available(bool available) {
        if (g_mdns_available.exchange(available) == available)
            return;
        if (available)
            debug::log(INFO, "mDNS: avahi-daemon is available");
        else
            debug::log(ERR, "mDNS: avahi-daemon is unavailable; this machine cannot be discovered");
        broadcast_local_event(build_mdns_status());
    }

    nlohmann::json build_protocol_info() {
        nlohmann::json capabilities = {"airpods",
                                       "bluetooth.connection",
                                       "bluetooth.diagnostics",
                                       "bluetooth.pairing",
                                       "contacts",
                                       "files",
                                       "messages",
                                       "notifications",
                                       "otp",
                                       "peers",
                                       "settings"};
        const auto config = bluetooth::load_config();
        if (config.calls_enabled && bluetooth::g_bluez && bluetooth::g_bluez->running())
            capabilities.push_back("calls");
        if (g_wayland && g_wayland->clipboard_available())
            capabilities.push_back("clipboard");
        return {{"command", "protocol_info"}, {"version", 1}, {"capabilities", std::move(capabilities)}};
    }

    nlohmann::json build_bt_connection_status() {
        if (bluetooth::g_bt_connections)
            return bluetooth::g_bt_connections->status();
        return nlohmann::json{{"command", "bt_connection_changed"},
                              {"device_present", false},
                              {"link_reason", _("Bluetooth is unavailable.")},
                              {"profile_reason", ""}};
    }

    static nlohmann::json lan_networks_json() {
        nlohmann::json networks = nlohmann::json::array();
        for (const auto& net : lan_networks())
            networks.push_back(
                {{"key", net.key}, {"name", net.name}, {"interface", net.ifname}, {"trusted", net.trusted}});
        return networks;
    }

    void publish_bt_status() { broadcast_local_event(build_bt_status()); }

    nlohmann::json build_bt_status() {
        nlohmann::json status;
        status["command"] = "bt_status";
        status["available"] = bluetooth::g_bluez != nullptr && bluetooth::g_bluez->running();
        const auto config = bluetooth::load_config();
        status["device_address"] = config.device_address;
        status["ancs_enabled"] = config.ancs_enabled;
        status["adapter"] = config.adapter;
        status["ancs_content_enabled"] = config.ancs_content_enabled;
        status["app_icons_enabled"] = config.app_icons_enabled;
        status["calls_enabled"] = config.calls_enabled;
        status["enabled"] = config.enabled;
        status["retention"] = to_string(config.retention);
        status["retention_ready"] = secret::have_key();
        status["desktop_popups_enabled"] = config.desktop_popups_enabled;
        status["popup_previews_enabled"] = config.popup_previews_enabled;
        status["dismiss_clears_phone"] = config.dismiss_clears_phone;
        status["mark_read_on_phone"] = config.mark_read_on_phone;
        status["clipboard_auto_share"] = config.clipboard_auto_share;
        status["doorbell_subscribed"] = doorbell_subscribed();
        status["hide_unknown_senders"] = config.hide_unknown_senders;
        status["muted_apps"] = nlohmann::json::array();
        for (const auto& [app_id, app_name] : config.muted_apps)
            status["muted_apps"].push_back({{"app_id", app_id}, {"app_name", app_name}});
        status["airpods_enabled"] = config.airpods_enabled;
        status["airpods_pause"] = to_string(config.airpods_pause);
        status["airpods_handoff"] = config.airpods_handoff;
        status["airpods_auto_connect"] = config.airpods_auto_connect;
        status["lock_on_away"] = config.lock_on_away;
        status["lock_away_seconds"] = config.lock_away_seconds;
        status["yield_when_inactive"] = config.yield_when_inactive;
        status["contacts_by_last_name"] = config.contacts_by_last_name;
        status["phone_audio"] = to_string(config.phone_audio);
        status["lan_scope"] = to_string(lan_scope());
        status["lan_networks"] = lan_networks_json();
        status["trusted_networks"] = nlohmann::json::array();
        for (const auto& [key, name] : config.trusted_networks)
            status["trusted_networks"].push_back({{"key", key}, {"name", name}});
        if (bluetooth::g_bluez && bluetooth::g_bluez->running()) {
            const auto objects = bluetooth::g_bluez->snapshot();
            status["phone_audio_route"] = bluetooth::phone_audio_route(objects, config.device_address);
        } else {
            status["phone_audio_route"] = "unavailable";
        }
        status["version"] = TETHER_VERSION;
        if (!bluetooth::g_bluez) {
            status["capability"] = nullptr;
            status["adapters"] = nlohmann::json::array();
            return status;
        }

        status["capability"] = bluetooth::to_json(bluetooth::g_bluez->capability());
        const auto objects = bluetooth::g_bluez->snapshot();
        nlohmann::json adapters = nlohmann::json::array();
        for (const auto& adapter : objects.adapters)
            adapters.push_back(bluetooth::to_json(adapter));
        status["adapters"] = adapters;
        // AirPods handoff needs the controller to present itself as Apple hardware.
        const auto* adapter = bluetooth::preferred_adapter(objects, bluetooth::g_bluez->preferred_adapter_id());
        status["apple_device_id"] = adapter != nullptr && adapter->presents_as_apple();
        status["airpods_auto_connect_available"] = adapter != nullptr && adapter->has_adv_monitor_manager;
        return status;
    }

    nlohmann::json build_bt_threads() {
        nlohmann::json result;
        result["command"] = "bt_threads";
        nlohmann::json threads = nlohmann::json::array();
        const bool hide_unknown = bluetooth::load_config().hide_unknown_senders;
        {
            std::lock_guard<std::mutex> lock(bluetooth::message_store_mutex());
            const auto& removed = bluetooth::removed_threads();
            const auto visible = [&removed](const bluetooth::Message& m) { return !removed.hides(m); };
            for (const auto& thread : bluetooth::message_store().threads(visible)) {
                if (hide_unknown && bluetooth::contact_store().is_unknown_sender(thread.key, thread.replied))
                    continue;
                auto entry = bluetooth::to_json(thread);
                // Contact names are applied for display only. Key on addresses, so a renamed or ambiguous contact can
                // never change which conversation a message belongs to.
                if (auto name = bluetooth::contact_store().name_for(thread.key); !name.empty())
                    entry["name"] = name;
                entry["group"] = thread.key.rfind("group:", 0) == 0;
                threads.push_back(std::move(entry));
            }
        }

        // Resolved after the store lock is released, not underneath it: deciding
        // who a group reply would go to reads the contacts, which the same lock
        // guards, and std::mutex is not recursive.
        for (auto& entry : threads) {
            if (!entry.value("group", false)) {
                // An alphanumeric sender ID has no route back, so the composer must not accept text the phone would
                // bounce.
                bluetooth::Recipient recipient;
                std::string reason;
                const bool repliable =
                    bluetooth::recipient_from_thread_key(entry.value("thread", ""), recipient, reason);
                entry["repliable"] = repliable;
                if (!repliable)
                    entry["reply_reason"] = reason;
                continue;
            }
            std::string reason;
            const auto eligibility = bluetooth::group_reply_status(entry.value("thread", ""), reason);
            entry["repliable"] = eligibility == bluetooth::ReplyEligibility::Allowed;
            entry["reply_status"] = bluetooth::to_string(eligibility);
            if (!reason.empty())
                entry["reply_reason"] = reason;
        }

        result["threads"] = threads;
        return result;
    }

    nlohmann::json build_bt_messages(const std::string& thread_key) {
        nlohmann::json result;
        result["command"] = "bt_messages";
        result["thread"] = thread_key;
        nlohmann::json messages = nlohmann::json::array();
        {
            std::lock_guard<std::mutex> lock(bluetooth::message_store_mutex());
            const std::string name = bluetooth::contact_store().name_for(thread_key);
            const auto& removed = bluetooth::removed_threads();
            const auto visible = [&removed](const bluetooth::Message& m) { return !removed.hides(m); };
            for (const auto& message : bluetooth::message_store().messages(thread_key, 200, visible)) {
                auto entry = bluetooth::to_json(message);
                if (!name.empty() && !message.outgoing)
                    entry["name"] = name;
                messages.push_back(std::move(entry));
            }
        }
        result["messages"] = messages;
        return result;
    }

    nlohmann::json build_bt_contacts(const std::string& query, size_t limit) {
        nlohmann::json result;
        result["command"] = "bt_contacts";
        result["query"] = query;
        nlohmann::json contacts = nlohmann::json::array();
        const bool by_last_name = bluetooth::load_config().contacts_by_last_name;
        {
            std::lock_guard<std::mutex> lock(bluetooth::message_store_mutex());
            for (const auto& card : bluetooth::contact_store().search(query, limit, by_last_name)) {
                nlohmann::json entry;
                entry["name"] = card.name;
                entry["favorite"] = card.favorite;
                // Namespaced the same way threads are, so an address here can be
                // handed straight back as the thread of a bt_send_message.
                nlohmann::json addresses = nlohmann::json::array();
                for (const auto& tel : card.tels)
                    if (std::string normalized = bluetooth::normalize_phone(tel); !normalized.empty())
                        addresses.push_back("tel:" + normalized);
                for (const auto& email : card.emails)
                    if (std::string normalized = bluetooth::normalize_email(email); !normalized.empty())
                        addresses.push_back("email:" + normalized);
                if (addresses.empty())
                    continue;
                entry["addresses"] = std::move(addresses);
                contacts.push_back(std::move(entry));
            }
        }
        result["contacts"] = contacts;
        return result;
    }

    nlohmann::json build_bt_devices() {
        nlohmann::json result;
        result["command"] = "bt_devices";
        nlohmann::json devices = nlohmann::json::array();
        if (bluetooth::g_bluez) {
            for (const auto& device : bluetooth::g_bluez->snapshot().devices)
                devices.push_back(bluetooth::to_json(device));
        }
        result["devices"] = devices;
        return result;
    }

    nlohmann::json build_bt_airpods() {
        if (!bluetooth::g_airpods)
            return bluetooth::to_json(bluetooth::AirPodsState{});
        return bluetooth::to_json(bluetooth::g_airpods->state());
    }

    nlohmann::json build_local_state_snapshot() {
        nlohmann::json snapshot;
        snapshot["command"] = "state_snapshot";

        nlohmann::json paired_devices = nlohmann::json::array();
        try {
            auto known = nlohmann::json::parse(Crypto::instance().get_known_hosts_dump());
            for (auto& [fingerprint, name_value] : known.items()) {
                nlohmann::json device;
                device["fingerprint"] = fingerprint;
                device["device_name"] = name_value.is_string() ? name_value.get<std::string>() : "Unknown Device";
                paired_devices.push_back(device);
            }
        } catch (...) {
        }
        snapshot["paired_devices"] = paired_devices;

        nlohmann::json pending_pairs = nlohmann::json::array();
        auto pending = load_pending_pairs();
        for (auto& [fingerprint, entry] : pending.items()) {
            nlohmann::json item;
            item["fingerprint"] = fingerprint;
            const std::string name = entry.value("name", "");
            item["device_name"] = name.empty() ? "Unknown Device" : name;
            pending_pairs.push_back(item);
        }
        snapshot["pending_pairs"] = pending_pairs;

        nlohmann::json connected_clients = nlohmann::json::array();
        for (auto const& [fd, client] : connected_remote_clients) {
            nlohmann::json item;
            item["fd"] = fd;
            item["address"] = client.address;
            item["fingerprint"] = client.fingerprint;
            item["device_name"] = client.device_name;
            item["paired"] = client.paired;
            item["device"] = client.device;
            connected_clients.push_back(item);
        }
        snapshot["connected_clients"] = connected_clients;
        snapshot["recent_received_files"] = nlohmann::json::array();
        for (const auto& file : recent_received_files) {
            nlohmann::json item;
            item["path"] = file.path;
            item["filename"] = file.filename;
            item["bytes_written"] = file.bytes_written;
            snapshot["recent_received_files"].push_back(item);
        }

        {
            std::lock_guard<std::mutex> lock(g_discovered_mutex);
            snapshot["discovered_devices"] = g_discovered_devices;
        }

        snapshot["mdns_available"] = g_mdns_available.load();
        snapshot["lan_scope"] = to_string(lan_scope());
        snapshot["lan_networks"] = lan_networks_json();
        snapshot["clipboard_available"] = g_wayland && g_wayland->clipboard_available();
        snapshot["firewall_active"] = firewall_active();

        return snapshot;
    }

} // namespace tether
