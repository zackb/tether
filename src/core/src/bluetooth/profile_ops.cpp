#include "profile_ops.hpp"

namespace tether::bluetooth {

    static constexpr const char* OBEX_ROOT = "/org/bluez/obex";
    static constexpr const char* OBEX_CLIENT = "org.bluez.obex.Client1";

    std::string ObexProfileOps::create_session(const std::string& target, std::string& err) {
        GDBusConnection* conn = ensure_connection(target, err);
        if (!conn)
            return {};

        GVariantBuilder args;
        g_variant_builder_init(&args, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&args, "{sv}", "Target", g_variant_new_string(target.c_str()));

        GError* error = nullptr;
        GVariant* reply = g_dbus_connection_call_sync(conn,
                                                      OBEX_NAME,
                                                      OBEX_ROOT,
                                                      OBEX_CLIENT,
                                                      "CreateSession",
                                                      g_variant_new("(sa{sv})", address_.c_str(), &args),
                                                      G_VARIANT_TYPE("(o)"),
                                                      G_DBUS_CALL_FLAGS_NONE,
                                                      connect_timeout_ms_,
                                                      nullptr,
                                                      &error);
        if (!reply) {
            take_error(error, err);
            close_connection(target);
            return {};
        }

        const gchar* path = nullptr;
        g_variant_get(reply, "(&o)", &path);
        std::string session = path ? path : "";
        g_variant_unref(reply);
        return session;
    }

    void ObexProfileOps::remove_session(const std::string& target, const std::string& path) {
        GDBusConnection* conn = bus(target);
        if (path.empty() || !conn)
            return;
        call_void(conn, OBEX_NAME, OBEX_ROOT, OBEX_CLIENT, "RemoveSession", g_variant_new("(o)", path.c_str()), 5000);
    }

    // polled every tick. InterfacesRemoved watcher if the call ever costs too much.
    bool ObexProfileOps::session_exists(const std::string& target, const std::string& path) {
        GDBusConnection* conn = bus(target);
        if (path.empty() || !conn || g_dbus_connection_is_closed(conn))
            return false;

        GError* error = nullptr;
        GVariant* reply = g_dbus_connection_call_sync(conn,
                                                      OBEX_NAME,
                                                      path.c_str(),
                                                      "org.freedesktop.DBus.Properties",
                                                      "Get",
                                                      g_variant_new("(ss)", "org.bluez.obex.Session1", "Destination"),
                                                      G_VARIANT_TYPE("(v)"),
                                                      G_DBUS_CALL_FLAGS_NONE,
                                                      2000,
                                                      nullptr,
                                                      &error);
        if (reply) {
            g_variant_unref(reply);
            return true;
        }
        const bool gone = g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_OBJECT) ||
                          g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) ||
                          g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE) ||
                          g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
                          g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER) ||
                          g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CLOSED);
        g_clear_error(&error);
        return !gone;
    }

    ObexProfileOps::~ObexProfileOps() {
        for (auto& [target, conn] : connections_)
            g_object_unref(conn);
    }

    GDBusConnection* ObexProfileOps::bus(const std::string& target) const {
        const auto found = connections_.find(target);
        return found == connections_.end() ? nullptr : found->second;
    }

    GDBusConnection* ObexProfileOps::ensure_connection(const std::string& target, std::string& err) {
        if (GDBusConnection* conn = bus(target)) {
            if (!g_dbus_connection_is_closed(conn))
                return conn;
            close_connection(target);
        }

        GError* error = nullptr;
        GDBusConnection* conn = nullptr;
        if (gchar* address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, nullptr, &error)) {
            conn = g_dbus_connection_new_for_address_sync(
                address,
                static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                  G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                nullptr,
                nullptr,
                &error);
            g_free(address);
        }
        if (!conn) {
            err = std::string("session bus unavailable: ") + (error ? error->message : "unknown");
            g_clear_error(&error);
            return nullptr;
        }
        connections_[target] = conn;
        return conn;
    }

    void ObexProfileOps::close_connection(const std::string& target) {
        const auto found = connections_.find(target);
        if (found == connections_.end())
            return;
        // closed not released, MapSession still has a reference
        g_dbus_connection_close_sync(found->second, nullptr, nullptr);
        g_object_unref(found->second);
        connections_.erase(found);
    }

} // namespace tether::bluetooth
