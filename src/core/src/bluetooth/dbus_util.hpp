#pragma once

#include "../strings.hpp"

#include <gio/gio.h>
#include <string>

namespace tether::bluetooth {

    inline constexpr const char* BLUEZ_NAME = "org.bluez";
    inline constexpr const char* IFACE_ADAPTER = "org.bluez.Adapter1";
    inline constexpr const char* IFACE_DEVICE = "org.bluez.Device1";
    inline constexpr const char* IFACE_BEARER_LE = "org.bluez.Bearer.LE1";
    inline constexpr const char* IFACE_BEARER_BREDR = "org.bluez.Bearer.BREDR1";
    inline constexpr const char* IFACE_CHARACTERISTIC = "org.bluez.GattCharacteristic1";
    inline constexpr const char* IFACE_TELEPHONY = "org.bluez.Telephony1";
    inline constexpr const char* IFACE_CALL = "org.bluez.Call1";

    inline constexpr const char* OBEX_NAME = "org.bluez.obex";

    inline constexpr const char* IFACE_PROPS = "org.freedesktop.DBus.Properties";
    inline constexpr const char* OBJECT_MANAGER = "org.freedesktop.DBus.ObjectManager";

    // The form Bluetooth addresses are compared in.
    inline std::string normalize_address(const std::string& address) { return upper(address); }

    // Moves the message out of a failed call and frees the error. Always false, to return directly.
    inline bool take_error(GError*& error, std::string& err_out) {
        err_out = error ? error->message : "unknown error";
        g_clear_error(&error);
        return false;
    }

    // Calls a method whose reply carries nothing of interest. Blocks for up to timeout_ms.
    // On failure, err_out gets the D-Bus error message.
    inline bool call_void(GDBusConnection* conn,
                          const char* bus_name,
                          const std::string& path,
                          const char* iface,
                          const char* method,
                          GVariant* args,
                          int timeout_ms,
                          std::string* err_out = nullptr) {
        GError* error = nullptr;
        GVariant* reply = g_dbus_connection_call_sync(conn,
                                                      bus_name,
                                                      path.c_str(),
                                                      iface,
                                                      method,
                                                      args,
                                                      nullptr,
                                                      G_DBUS_CALL_FLAGS_NONE,
                                                      timeout_ms,
                                                      nullptr,
                                                      &error);
        if (reply) {
            g_variant_unref(reply);
            return true;
        }
        std::string message;
        take_error(error, message);
        if (err_out)
            *err_out = message;
        return false;
    }

} // namespace tether::bluetooth
