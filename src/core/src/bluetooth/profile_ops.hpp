#pragma once

#include "dbus_util.hpp"
#include "tether/bluetooth/profile_supervisor.hpp"

#include <gio/gio.h>
#include <string>

namespace tether::bluetooth {

    // OBEX sessions live on the session bus, not the system bus.
    class ObexProfileOps : public ProfileOps {
    public:
        explicit ObexProfileOps(std::string address) : address_(normalize_address(std::move(address))) {}

        ~ObexProfileOps() override { g_clear_object(&conn_); }

        void set_address(const std::string& address) { address_ = normalize_address(address); }

        // The MAP session driver reuses this connection rather than opening a
        // second one to the same bus.
        GDBusConnection* bus() const { return conn_; }

        std::string create_session(const std::string& target, std::string& err) override;
        void remove_session(const std::string& path) override;

    private:
        bool ensure_connection(std::string& err);

        GDBusConnection* conn_ = nullptr;
        std::string address_;
    };

} // namespace tether::bluetooth
