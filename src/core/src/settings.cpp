#include "net_internal.hpp"
#include "tether/bluetooth/ancs/notifications.hpp"
#include "tether/bluetooth/config.hpp"
#include "tether/log.hpp"
#include "tether/net.hpp"
#include "tether/net_trust.hpp"

#include <atomic>
#include <cstdlib>
#include <string>

namespace tether {

    static std::atomic<bool> g_desktop_popups_enabled{true};

    bool desktop_popups_enabled() { return g_desktop_popups_enabled.load(); }

    void set_desktop_popups_enabled(bool enabled) { g_desktop_popups_enabled.store(enabled); }

    static std::atomic<bool> g_popup_previews_enabled{true};

    bool popup_previews_enabled() { return g_popup_previews_enabled.load(); }

    void set_popup_previews_enabled(bool enabled) { g_popup_previews_enabled.store(enabled); }

    static std::atomic<bool> g_dismiss_clears_phone{true};

    bool dismiss_clears_phone() { return g_dismiss_clears_phone.load(); }

    void set_dismiss_clears_phone(bool enabled) { g_dismiss_clears_phone.store(enabled); }

    static std::atomic<bool> g_mark_read_on_phone{true};

    bool mark_read_on_phone() { return g_mark_read_on_phone.load(); }

    void set_mark_read_on_phone(bool enabled) { g_mark_read_on_phone.store(enabled); }

    static std::atomic<bool> g_clipboard_auto_share{true};

    bool clipboard_auto_share() { return g_clipboard_auto_share.load(); }

    void set_clipboard_auto_share(bool enabled) { g_clipboard_auto_share.store(enabled); }

    bluetooth::Config update_config(const std::function<void(bluetooth::Config&)>& change) {
        auto config = bluetooth::load_config();
        change(config);
        bluetooth::save_config(config);
        return config;
    }

    void set_app_muted(const std::string& app_id, const std::string& app_name, bool muted) {
        if (app_id.empty())
            return;
        update_config([&](auto& config) {
            if (muted)
                config.muted_apps[app_id] = app_name.empty() ? bluetooth::ancs::derive_app_name(app_id) : app_name;
            else
                config.muted_apps.erase(app_id);
        });
        publish_bt_status();
    }

    void update_lan_trust(const nlohmann::json& j) {
        const std::string command = j.value("command", "");
        const std::string key = j.value("key", "");
        auto config = bluetooth::load_config();
        if (command == "set_lan_scope") {
            config.lan_scope = bluetooth::lan_scope_from_string(j.value("scope", ""));
            if (const char* env = std::getenv("TETHER_LAN_SCOPE"); env && *env)
                debug::log(WARN, "TETHER_LAN_SCOPE={} is set and overrides the saved network scope", env);
        } else if (key.empty()) {
            return;
        } else if (command == "trust_network") {
            std::string name = key;
            for (const auto& net : lan_networks())
                if (net.key == key)
                    name = net.name;
            config.trusted_networks[key] = name;
            config.declined_networks.erase(key);
        } else if (command == "untrust_network") {
            config.trusted_networks.erase(key);
        } else if (command == "decline_network") {
            config.declined_networks.insert(key);
        }
        bluetooth::save_config(config);
        lan_trust_refresh();
        publish_bt_status();
    }

} // namespace tether
