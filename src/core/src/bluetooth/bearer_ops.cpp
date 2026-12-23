#include "bearer_ops.hpp"
#include "tether/bluetooth/pairing.hpp"

namespace tether::bluetooth {

    static constexpr int CONNECT_TIMEOUT_MS = 30000;
    // BlueZ keeps working on a connect long after a caller gives up, and every
    // later attempt then collides with it. The LE connect is issued
    // asynchronously and left to run to completion rather than abandoned, so
    // this is generous on purpose.
    static constexpr int LE_CONNECT_TIMEOUT_MS = 45000;

    bool BluezBearerOps::device_present() const { return lookup().has_value(); }

    bool BluezBearerOps::device_paired() const {
        auto device = lookup();
        return device && device->paired;
    }

    bool BluezBearerOps::classic_connected() const {
        auto device = lookup();
        return device && device->classic_link_up();
    }

    bool BluezBearerOps::le_bearer_available() const {
        auto device = lookup();
        return device && device->has_le_bearer;
    }

    bool BluezBearerOps::le_connected() const {
        auto device = lookup();
        return device && link_up(*device);
    }

    uint64_t BluezBearerOps::le_link_drops() const {
        auto device = lookup();
        return device ? monitor_.le_link_drop_count(device->path) : 0;
    }

    std::string BluezBearerOps::preferred_bearer() const {
        auto device = lookup();
        return device ? device->preferred_bearer : std::string();
    }

    void BluezBearerOps::set_preferred_bearer(const std::string& bearer) {
        auto device = lookup();
        if (!device)
            return;
        // Absent on older BlueZ; not having it is not an error.
        call_void(monitor_.connection(),
                  BLUEZ_NAME,
                  device->path,
                  IFACE_PROPS,
                  "Set",
                  g_variant_new("(ssv)", IFACE_DEVICE, "PreferredBearer", g_variant_new_string(bearer.c_str())),
                  5000);
    }

    ConnectResult BluezBearerOps::connect_classic(std::string& err) {
        auto device = lookup();
        if (!device) {
            err = "device not present";
            return ConnectResult::Failed;
        }
        // bluez only exposes the per-bearer Connect while the device is connected on some bearer
        std::string bearer_err;
        if (device->has_classic_bearer && device->connected) {
            if (call(device->path, IFACE_BEARER_BREDR, "Connect", bearer_err))
                return ConnectResult::Requested;
            if (bearer_err.find("InProgress") != std::string::npos ||
                bearer_err.find("AlreadyConnected") != std::string::npos) {
                err = bearer_err;
                return ConnectResult::Failed;
            }
        }

        // Never over an LE dial in flight: the write aborts it.
        if (!link_up(*device) && !le_connect_outstanding())
            set_preferred_bearer("bredr");
        if (call(device->path, IFACE_DEVICE, "Connect", err))
            return ConnectResult::Requested;
        // per-bearer refusal is the more specific one
        if (!bearer_err.empty())
            err = bearer_err;
        return ConnectResult::Failed;
    }

    bool BluezBearerOps::le_connect_outstanding() const {
        std::lock_guard<std::mutex> lock(le_->mutex);
        return le_->pending;
    }

    bool BluezBearerOps::telephony_present() const {
        if (telephony_probe_)
            return telephony_probe_();
        auto device = lookup();
        return device && monitor_.snapshot().find_telephony(device->path) != nullptr;
    }

    bool BluezBearerOps::retry_hands_free(std::string& err) {
        auto device = lookup();
        if (!device) {
            err = "device not present";
            return false;
        }
        const auto profile_call = [&](const char* method, std::string& error) {
            return call_void(monitor_.connection(),
                             BLUEZ_NAME,
                             device->path,
                             IFACE_DEVICE,
                             method,
                             g_variant_new("(s)", UUID_HFP_AG),
                             CONNECT_TIMEOUT_MS,
                             &error);
        };
        // BlueZ keeps the profile marked connected after a failed handshake, and
        // ConnectProfile does nothing until that is cleared.
        std::string ignored;
        profile_call("DisconnectProfile", ignored);
        return profile_call("ConnectProfile", err);
    }

    bool BluezBearerOps::solicitation_on_air() const {
        if (!ancs_solicitation_active())
            return false;
        const auto objects = monitor_.snapshot();
        auto device = lookup();
        const Adapter* adapter = device ? objects.find_adapter(device->adapter_path) : nullptr;
        return adapter && adapter->advertising_active_instances > 0;
    }

    ConnectResult BluezBearerOps::connect_le(std::string& err) {
        auto device = lookup();
        if (!device) {
            err = "device not present";
            return ConnectResult::Failed;
        }
        if (!device->has_le_bearer) {
            err = "no LE bearer";
            return ConnectResult::Failed;
        }

        {
            std::lock_guard<std::mutex> lock(le_->mutex);
            if (le_->pending)
                return ConnectResult::Busy;
            if (!le_->error.empty()) {
                err = le_->error;
                le_->error.clear();
                return ConnectResult::Failed;
            }
            le_->pending = true;
        }

        // Some BlueZ builds publish Bearer.LE1 without Connect; the first
        // reply says which, and every later attempt uses the one that
        // exists.
        if (le_->bearer_connect_missing)
            set_preferred_bearer("le");
        const char* iface = le_->bearer_connect_missing ? IFACE_DEVICE : IFACE_BEARER_LE;
        auto* holder = new std::shared_ptr<LeConnect>(le_);
        const std::string path = device->path;
        monitor_.invoke_sync([this, path, iface, holder] {
            g_dbus_connection_call(monitor_.connection(),
                                   BLUEZ_NAME,
                                   path.c_str(),
                                   iface,
                                   "Connect",
                                   nullptr,
                                   nullptr,
                                   G_DBUS_CALL_FLAGS_NONE,
                                   LE_CONNECT_TIMEOUT_MS,
                                   nullptr,
                                   on_le_connected,
                                   holder);
        });
        return ConnectResult::Requested;
    }

    void BluezBearerOps::on_le_connected(GObject* source, GAsyncResult* result, gpointer user_data) {
        std::unique_ptr<std::shared_ptr<LeConnect>> holder(static_cast<std::shared_ptr<LeConnect>*>(user_data));
        GError* error = nullptr;
        GVariant* reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
        std::string message;
        if (reply)
            g_variant_unref(reply);
        else {
            message = error ? error->message : "unknown error";
            g_clear_error(&error);
        }

        std::lock_guard<std::mutex> lock((*holder)->mutex);
        (*holder)->pending = false;
        // Not a failure of the connect, just the wrong interface. Retry on
        // the next tick against Device1 and report nothing.
        if (message.find("UnknownMethod") != std::string::npos)
            (*holder)->bearer_connect_missing = true;
        else
            (*holder)->error = message;
    }

    std::optional<Device> BluezBearerOps::lookup() const {
        for (const auto& device : monitor_.snapshot().devices) {
            if (normalize_address(device.address) == address_)
                return device;
        }
        return std::nullopt;
    }

    bool BluezBearerOps::link_up(const Device& device) const {
        if (device.le_connected)
            return true;
        return device.le_link_up() && gatt_link_alive(monitor_.connection(), device.gap_name_path);
    }

    bool BluezBearerOps::call(const std::string& path, const char* iface, const char* method, std::string& err) {
        return call_void(monitor_.connection(), BLUEZ_NAME, path, iface, method, nullptr, CONNECT_TIMEOUT_MS, &err);
    }

} // namespace tether::bluetooth
