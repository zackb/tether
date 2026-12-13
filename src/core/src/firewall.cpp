#include "strings.hpp"
#include "tether/net.hpp"

#include <chrono>
#include <fstream>
#include <gio/gio.h>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>

namespace tether {

    bool ufw_enabled(std::string_view ufw_conf) {
        std::istringstream lines{std::string(ufw_conf)};
        for (std::string line; std::getline(lines, line);) {
            const auto begin = line.find_first_not_of(" \t");
            if (begin == std::string::npos || line[begin] == '#')
                continue;
            const auto eq = line.find('=', begin);
            if (eq == std::string::npos)
                continue;

            auto trim = [](std::string_view v) {
                const auto first = v.find_first_not_of(" \t\r");
                if (first == std::string_view::npos)
                    return std::string_view{};
                return v.substr(first, v.find_last_not_of(" \t\r") - first + 1);
            };
            const std::string_view key = trim(std::string_view(line).substr(begin, eq - begin));
            if (key != "ENABLED")
                continue;

            return lower(std::string(trim(std::string_view(line).substr(eq + 1)))) == "yes";
        }
        return false;
    }

    // True when firewalld owns its well-known name on the system bus.
    static bool firewalld_running() {
        GError* error = nullptr;
        GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
        if (!bus) {
            g_clear_error(&error);
            return false;
        }

        GVariant* reply = g_dbus_connection_call_sync(bus,
                                                      "org.freedesktop.DBus",
                                                      "/org/freedesktop/DBus",
                                                      "org.freedesktop.DBus",
                                                      "NameHasOwner",
                                                      g_variant_new("(s)", "org.fedoraproject.FirewallD1"),
                                                      G_VARIANT_TYPE("(b)"),
                                                      G_DBUS_CALL_FLAGS_NONE,
                                                      1000,
                                                      nullptr,
                                                      &error);
        g_object_unref(bus);
        if (!reply) {
            g_clear_error(&error);
            return false;
        }

        gboolean owned = FALSE;
        g_variant_get(reply, "(b)", &owned);
        g_variant_unref(reply);
        return owned == TRUE;
    }

    bool firewall_active() {
        constexpr auto TTL = std::chrono::seconds(30);
        static std::mutex mutex;
        static std::chrono::steady_clock::time_point checked_at;
        static bool cached = false;

        std::lock_guard<std::mutex> lock(mutex);
        const auto now = std::chrono::steady_clock::now();
        if (checked_at != std::chrono::steady_clock::time_point{} && now - checked_at < TTL)
            return cached;

        cached = false;
        std::ifstream conf("/etc/ufw/ufw.conf");
        if (conf) {
            std::string contents((std::istreambuf_iterator<char>(conf)), std::istreambuf_iterator<char>());
            cached = ufw_enabled(contents);
        }
        if (!cached)
            cached = firewalld_running();
        checked_at = now;
        return cached;
    }

} // namespace tether
