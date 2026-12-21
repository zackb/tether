#pragma once

#include "dbus_util.hpp"
#include "tether/bluetooth/profile_supervisor.hpp"

#include <gio/gio.h>
#include <map>
#include <string>

namespace tether::bluetooth {

    inline constexpr int OBEX_CONNECT_TIMEOUT_MS = 30000;

    // OBEX sessions live on the session bus, not the system bus.
    // Each target has a private connection, closed when attempt fails
    class ObexProfileOps : public ProfileOps {
    public:
        explicit ObexProfileOps(std::string address, int connect_timeout_ms = OBEX_CONNECT_TIMEOUT_MS)
            : address_(normalize_address(std::move(address))), connect_timeout_ms_(connect_timeout_ms) {}
        ~ObexProfileOps() override;

        ObexProfileOps(const ObexProfileOps&) = delete;
        ObexProfileOps& operator=(const ObexProfileOps&) = delete;

        void set_address(const std::string& address) { address_ = normalize_address(address); }

        // The connection that owns `target`'s session, or null. obexd refuses
        // RemoveSession from any other.
        GDBusConnection* bus(const std::string& target) const;

        std::string create_session(const std::string& target, std::string& err) override;
        void remove_session(const std::string& target, const std::string& path) override;
        bool session_exists(const std::string& target, const std::string& path) override;

    private:
        GDBusConnection* ensure_connection(const std::string& target, std::string& err);
        void close_connection(const std::string& target);

        std::map<std::string, GDBusConnection*> connections_;
        std::string address_;
        int connect_timeout_ms_;
    };

} // namespace tether::bluetooth
