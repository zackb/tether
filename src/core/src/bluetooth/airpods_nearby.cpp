#include "tether/bluetooth/airpods_nearby.hpp"
#include "dbus_util.hpp"
#include "tether/bluetooth/airpods.hpp"
#include "tether/bluetooth/airpods_keys.hpp"
#include "tether/bluetooth/monitor.hpp"
#include "tether/bluetooth/objects.hpp"
#include "tether/log.hpp"

#include <algorithm>
#include <map>
#include <utility>

namespace tether::bluetooth {

    WearAction
        WearTracker::on_advert(bool worn, std::optional<int16_t> rssi, std::chrono::steady_clock::time_point now) {
        if (!worn_) {
            worn_ = worn;
            return WearAction::First;
        }
        if (!worn) {
            if (!*worn_)
                return WearAction::None;
            if (!out_since_)
                out_since_ = now;
            if (now - *out_since_ < WEAR_OUT_AFTER)
                return WearAction::None;
            worn_ = false;
            return WearAction::TakenOut;
        }
        out_since_.reset();
        if (std::exchange(*worn_, true))
            return WearAction::None;
        if (connect_at_ && now - *connect_at_ < WEAR_MIN_INTERVAL)
            return WearAction::TooSoon;
        if (!rssi || *rssi < WEAR_MIN_RSSI)
            return WearAction::Weak;
        connect_at_ = now;
        return WearAction::Connect;
    }

    const char* connect_refusal(const WearContext& context) {
        if (context.connected)
            return "already connected";
        if (context.handed_over)
            return "handed to the phone";
        if (context.phone_call)
            return "the phone has a call";
        if (context.disconnected_here)
            return "disconnected here, waiting for them to be put away";
        if (context.adapter_busy)
            return "pairing or scanning";
        return nullptr;
    }

    struct AirPodsNearbyState {
        struct Pair {
            std::string address;
            AirPodsKey key;
            WearTracker tracker;
        };
        // An address in range. The buds change theirs, so one pair shows up as several.
        struct Sender {
            Pair* pair = nullptr;
            std::optional<int16_t> rssi;
        };

        explicit AirPodsNearbyState(BluezMonitor& monitor) : monitor(monitor) {}

        BluezMonitor& monitor;
        std::function<void(const std::string&)> on_put_in;
        GDBusConnection* conn = nullptr;
        guint root_id = 0;
        guint monitor_id = 0;
        GCancellable* cancellable = nullptr;

        // Empty while not listening.
        std::string adapter;
        std::vector<guint> subscriptions;
        std::vector<Pair> pairs;
        std::map<std::string, Sender> senders;
    };

    namespace {

        constexpr const char* MONITOR_MANAGER = "org.bluez.AdvertisementMonitorManager1";
        constexpr const char* IFACE_MONITOR = "org.bluez.AdvertisementMonitor1";
        constexpr const char* APP_PATH = "/org/tether/nearby";
        constexpr const char* MONITOR_PATH = "/org/tether/nearby/airpods";

        constexpr const char* NEARBY_XML = R"XML(
<node>
  <interface name='org.freedesktop.DBus.ObjectManager'>
    <method name='GetManagedObjects'>
      <arg type='a{oa{sa{sv}}}' direction='out'/>
    </method>
  </interface>
  <interface name='org.bluez.AdvertisementMonitor1'>
    <method name='Release'/>
    <method name='Activate'/>
    <method name='DeviceFound'>
      <arg type='o' direction='in'/>
    </method>
    <method name='DeviceLost'>
      <arg type='o' direction='in'/>
    </method>
  </interface>
</node>)XML";

        // BlueZ reads the monitor's properties only from this reply.
        GVariant* managed_objects() {
            // Manufacturer data starting with Apple's company id and the proximity type.
            constexpr guint8 MANUFACTURER_DATA = 0xff;
            constexpr guint8 PROXIMITY[] = {0x4c, 0x00, 0x07};
            GVariantBuilder patterns;
            g_variant_builder_init(&patterns, G_VARIANT_TYPE("a(yyay)"));
            g_variant_builder_add(&patterns,
                                  "(yy@ay)",
                                  0,
                                  MANUFACTURER_DATA,
                                  g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, PROXIMITY, sizeof(PROXIMITY), 1));

            GVariantBuilder props;
            g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
            g_variant_builder_add(&props, "{sv}", "Type", g_variant_new_string("or_patterns"));
            g_variant_builder_add(&props, "{sv}", "Patterns", g_variant_builder_end(&patterns));

            GVariantBuilder interfaces;
            g_variant_builder_init(&interfaces, G_VARIANT_TYPE("a{sa{sv}}"));
            g_variant_builder_add(&interfaces, "{sa{sv}}", IFACE_MONITOR, &props);

            GVariantBuilder objects;
            g_variant_builder_init(&objects, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
            g_variant_builder_add(&objects, "{oa{sa{sv}}}", MONITOR_PATH, &interfaces);
            return g_variant_new("(a{oa{sa{sv}}})", &objects);
        }

        void handle_method(GDBusConnection*,
                           const gchar*,
                           const gchar*,
                           const gchar*,
                           const gchar* method,
                           GVariant*,
                           GDBusMethodInvocation* invocation,
                           gpointer) {
            if (g_strcmp0(method, "GetManagedObjects") == 0) {
                g_dbus_method_invocation_return_value(invocation, managed_objects());
                return;
            }
            if (g_strcmp0(method, "Activate") == 0)
                debug::log(INFO, "airpods: listening for the buds nearby");
            else if (g_strcmp0(method, "Release") == 0)
                debug::log(INFO, "airpods: BlueZ stopped listening for the buds nearby");
            g_dbus_method_invocation_return_value(invocation, nullptr);
        }

        const GDBusInterfaceVTable NEARBY_VTABLE = {handle_method, nullptr, nullptr, {nullptr}};

        void on_registered(GObject* source, GAsyncResult* result, gpointer) {
            GError* error = nullptr;
            if (GVariant* reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error)) {
                g_variant_unref(reply);
                return;
            }
            // AlreadyExists: the adapter showed up while a registration was in flight.
            if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
                std::string(error->message).find("AlreadyExists") == std::string::npos)
                debug::log(INFO, "airpods: cannot listen for the buds nearby: {}", error->message);
            g_clear_error(&error);
        }

        // Async, because BlueZ calls GetManagedObjects back on this same thread.
        void call_manager(AirPodsNearbyState& state, const char* method, GAsyncReadyCallback done) {
            g_dbus_connection_call(state.conn,
                                   BLUEZ_NAME,
                                   state.adapter.c_str(),
                                   MONITOR_MANAGER,
                                   method,
                                   g_variant_new("(o)", APP_PATH),
                                   nullptr,
                                   G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                   10000,
                                   state.cancellable,
                                   done,
                                   nullptr);
        }

        // Forgets where the buds were, so that the next signal counts as the first.
        void forget(AirPodsNearbyState& state) {
            state.senders.clear();
            for (auto& pair : state.pairs)
                pair.tracker = {};
        }

        AirPodsNearbyState::Sender& sender_at(AirPodsNearbyState& state, const std::string& path) {
            const auto [entry, added] = state.senders.try_emplace(path);
            if (added) {
                constexpr size_t ADDRESS_CHARS = 17;
                std::string address = path.size() > ADDRESS_CHARS ? path.substr(path.size() - ADDRESS_CHARS) : "";
                std::replace(address.begin(), address.end(), '_', ':');
                const auto pair = std::find_if(state.pairs.begin(), state.pairs.end(), [&](const auto& p) {
                    return address_matches_key(address, p.key);
                });
                if (pair != state.pairs.end())
                    entry->second.pair = &*pair;
            }
            return entry->second;
        }

        void on_device(AirPodsNearbyState& state, const std::string& path, GVariant* props) {
            auto& sender = sender_at(state, path);
            gint16 rssi = 0;
            if (g_variant_lookup(props, "RSSI", "n", &rssi))
                sender.rssi = rssi;
            if (!sender.pair)
                return;
            const auto bytes = apple_manufacturer_data(props);
            const auto advert = parse_airpods_advert(bytes.data(), bytes.size());
            if (!advert)
                return;

            // Putting the buds away ends the wait after hanging up on them.
            if (advert->put_away && state.monitor.last_disconnect_reason(sender.pair->address) == REASON_LOCAL)
                state.monitor.clear_disconnect_reason(sender.pair->address);

            const std::string strength = sender.rssi ? std::to_string(*sender.rssi) + " dBm" : "unknown signal";
            switch (sender.pair->tracker.on_advert(advert->worn, sender.rssi, std::chrono::steady_clock::now())) {
            case WearAction::None:
                break;
            case WearAction::First:
                debug::log(
                    INFO, "airpods: found the buds nearby, {} ({})", advert->worn ? "worn" : "not worn", strength);
                break;
            case WearAction::Connect:
                debug::log(INFO, "airpods: buds put in ({})", strength);
                state.on_put_in(sender.pair->address);
                break;
            case WearAction::Weak:
                debug::log(INFO, "airpods: buds put in, not connecting: too far away ({})", strength);
                break;
            case WearAction::TooSoon:
                debug::log(INFO, "airpods: buds put in, not connecting: too soon after the last time");
                break;
            case WearAction::TakenOut:
                debug::log(INFO, "airpods: buds taken out ({})", strength);
                break;
            }
        }

        void on_changed(GDBusConnection*,
                        const gchar*,
                        const gchar* path,
                        const gchar*,
                        const gchar*,
                        GVariant* parameters,
                        gpointer user_data) {
            if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(sa{sv}as)")))
                return;
            GVariant* props = g_variant_get_child_value(parameters, 1);
            on_device(*static_cast<AirPodsNearbyState*>(user_data), path, props);
            g_variant_unref(props);
        }

        void on_added(GDBusConnection*,
                      const gchar*,
                      const gchar*,
                      const gchar*,
                      const gchar*,
                      GVariant* parameters,
                      gpointer user_data) {
            if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(oa{sa{sv}})")))
                return;
            auto& state = *static_cast<AirPodsNearbyState*>(user_data);
            const gchar* path = nullptr;
            GVariant* interfaces = nullptr;
            g_variant_get(parameters, "(&o@a{sa{sv}})", &path, &interfaces);
            if (GVariant* props = g_variant_lookup_value(interfaces, IFACE_DEVICE, G_VARIANT_TYPE("a{sv}"))) {
                on_device(state, path, props);
                g_variant_unref(props);
            }
            // bluetoothd restarted, or the adapter came back: either forgets the registration.
            GVariant* manager = g_variant_lookup_value(interfaces, MONITOR_MANAGER, nullptr);
            if (manager) {
                g_variant_unref(manager);
                if (state.adapter == path) {
                    forget(state);
                    call_manager(state, "RegisterMonitor", on_registered);
                }
            }
            g_variant_unref(interfaces);
        }

        void on_removed(GDBusConnection*,
                        const gchar*,
                        const gchar*,
                        const gchar*,
                        const gchar*,
                        GVariant* parameters,
                        gpointer user_data) {
            const gchar* path = nullptr;
            g_variant_get_child(parameters, 0, "&o", &path);
            static_cast<AirPodsNearbyState*>(user_data)->senders.erase(path);
        }

        void stop(AirPodsNearbyState& state) {
            if (state.adapter.empty())
                return;
            for (const guint id : state.subscriptions)
                g_dbus_connection_signal_unsubscribe(state.conn, id);
            state.subscriptions.clear();
            call_manager(state, "UnregisterMonitor", nullptr);
            state.adapter.clear();
            state.senders.clear();
            state.pairs.clear();
        }

        void start(AirPodsNearbyState& state, const std::string& adapter, const std::vector<std::string>& buds) {
            for (const auto& address : buds)
                if (const auto key = load_airpods_key(address))
                    state.pairs.push_back({address, *key, {}});
            if (state.pairs.empty()) {
                debug::log(INFO, "airpods: not listening for the buds nearby until they have connected here once");
                return;
            }
            state.adapter = adapter;
            const auto subscribe = [&](const char* iface,
                                       const char* signal,
                                       const char* path,
                                       const char* arg0,
                                       GDBusSignalCallback callback) {
                state.subscriptions.push_back(g_dbus_connection_signal_subscribe(state.conn,
                                                                                 BLUEZ_NAME,
                                                                                 iface,
                                                                                 signal,
                                                                                 path,
                                                                                 arg0,
                                                                                 G_DBUS_SIGNAL_FLAGS_NONE,
                                                                                 callback,
                                                                                 &state,
                                                                                 nullptr));
            };
            subscribe(IFACE_PROPS, "PropertiesChanged", nullptr, IFACE_DEVICE, on_changed);
            subscribe(OBJECT_MANAGER, "InterfacesAdded", "/", nullptr, on_added);
            subscribe(OBJECT_MANAGER, "InterfacesRemoved", "/", nullptr, on_removed);
            call_manager(state, "RegisterMonitor", on_registered);
        }

    } // namespace

    AirPodsNearby::AirPodsNearby(BluezMonitor& monitor, std::function<void(const std::string& address)> on_put_in)
        : monitor_(monitor), state_(std::make_unique<AirPodsNearbyState>(monitor)) {
        state_->on_put_in = std::move(on_put_in);
        state_->conn = monitor.connection();
        monitor_.invoke_sync([state = state_.get()] {
            state->cancellable = g_cancellable_new();
            GError* error = nullptr;
            if (GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(NEARBY_XML, &error)) {
                state->root_id = g_dbus_connection_register_object(
                    state->conn, APP_PATH, info->interfaces[0], &NEARBY_VTABLE, state, nullptr, &error);
                g_clear_error(&error);
                state->monitor_id = g_dbus_connection_register_object(
                    state->conn, MONITOR_PATH, info->interfaces[1], &NEARBY_VTABLE, state, nullptr, &error);
                g_dbus_node_info_unref(info);
            }
            if (state->root_id == 0 || state->monitor_id == 0)
                debug::log(ERR, "airpods: cannot export the advert monitor: {}", error ? error->message : "unknown");
            g_clear_error(&error);
        });
    }

    AirPodsNearby::~AirPodsNearby() {
        monitor_.invoke_sync([state = state_.get()] {
            stop(*state);
            if (state->monitor_id != 0)
                g_dbus_connection_unregister_object(state->conn, state->monitor_id);
            if (state->root_id != 0)
                g_dbus_connection_unregister_object(state->conn, state->root_id);
            g_cancellable_cancel(state->cancellable);
            g_clear_object(&state->cancellable);
        });
    }

    void AirPodsNearby::watch(const std::string& adapter_path, const std::vector<std::string>& buds) {
        if (adapter_path == adapter_ && buds == buds_)
            return;
        adapter_ = adapter_path;
        buds_ = buds;
        monitor_.invoke_sync([this] {
            stop(*state_);
            if (!adapter_.empty() && !buds_.empty() && state_->root_id != 0 && state_->monitor_id != 0)
                start(*state_, adapter_, buds_);
        });
    }

} // namespace tether::bluetooth
