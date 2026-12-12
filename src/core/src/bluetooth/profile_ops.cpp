#include "profile_ops.hpp"

namespace tether::bluetooth {

    static constexpr const char* OBEX_ROOT = "/org/bluez/obex";
    static constexpr const char* OBEX_CLIENT = "org.bluez.obex.Client1";
    static constexpr int CONNECT_TIMEOUT_MS = 30000;

    std::string ObexProfileOps::create_session(const std::string& target, std::string& err) {
        if (!ensure_connection(err))
            return {};

        GVariantBuilder args;
        g_variant_builder_init(&args, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&args, "{sv}", "Target", g_variant_new_string(target.c_str()));

        GError* error = nullptr;
        GVariant* reply = g_dbus_connection_call_sync(conn_,
                                                      OBEX_NAME,
                                                      OBEX_ROOT,
                                                      OBEX_CLIENT,
                                                      "CreateSession",
                                                      g_variant_new("(sa{sv})", address_.c_str(), &args),
                                                      G_VARIANT_TYPE("(o)"),
                                                      G_DBUS_CALL_FLAGS_NONE,
                                                      CONNECT_TIMEOUT_MS,
                                                      nullptr,
                                                      &error);
        if (!reply) {
            take_error(error, err);
            return {};
        }

        const gchar* path = nullptr;
        g_variant_get(reply, "(&o)", &path);
        std::string session = path ? path : "";
        g_variant_unref(reply);
        return session;
    }

    void ObexProfileOps::remove_session(const std::string& path) {
        if (path.empty() || !conn_)
            return;
        call_void(conn_, OBEX_NAME, OBEX_ROOT, OBEX_CLIENT, "RemoveSession", g_variant_new("(o)", path.c_str()), 5000);
    }

    bool ObexProfileOps::ensure_connection(std::string& err) {
        if (conn_)
            return true;
        GError* error = nullptr;
        conn_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
        if (!conn_) {
            err = std::string("session bus unavailable: ") + (error ? error->message : "unknown");
            g_clear_error(&error);
            return false;
        }
        return true;
    }

} // namespace tether::bluetooth
