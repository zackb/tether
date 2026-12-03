#include "tether/bluetooth/phone_media.hpp"

#include "tether/bluetooth/monitor.hpp"
#include "tether/bluetooth/phone_audio.hpp"
#include "tether/log.hpp"
#include "tether/mpris.hpp"

#include <algorithm>
#include <limits>
#include <string_view>

namespace tether::bluetooth {

    namespace {

        constexpr char MPRIS_PATH[] = "/org/mpris/MediaPlayer2";
        constexpr char PLAYER_IFACE[] = "org.mpris.MediaPlayer2.Player";
        constexpr char PROPERTIES_IFACE[] = "org.freedesktop.DBus.Properties";
        constexpr char BLUEZ_PLAYER_IFACE[] = "org.bluez.MediaPlayer1";
        constexpr char NO_TRACK[] = "/org/mpris/MediaPlayer2/TrackList/NoTrack";

        constexpr char INTROSPECTION[] = R"xml(
<node>
  <interface name="org.mpris.MediaPlayer2">
    <method name="Raise"/>
    <method name="Quit"/>
    <property name="CanQuit" type="b" access="read"/>
    <property name="CanRaise" type="b" access="read"/>
    <property name="HasTrackList" type="b" access="read"/>
    <property name="Identity" type="s" access="read"/>
    <property name="SupportedUriSchemes" type="as" access="read"/>
    <property name="SupportedMimeTypes" type="as" access="read"/>
  </interface>
  <interface name="org.mpris.MediaPlayer2.Player">
    <method name="Next"/>
    <method name="Previous"/>
    <method name="Pause"/>
    <method name="PlayPause"/>
    <method name="Stop"/>
    <method name="Play"/>
    <method name="Seek"><arg type="x" direction="in"/></method>
    <method name="SetPosition"><arg type="o" direction="in"/><arg type="x" direction="in"/></method>
    <method name="OpenUri"><arg type="s" direction="in"/></method>
    <property name="PlaybackStatus" type="s" access="read"/>
    <property name="Rate" type="d" access="read"/>
    <property name="MinimumRate" type="d" access="read"/>
    <property name="MaximumRate" type="d" access="read"/>
    <property name="Metadata" type="a{sv}" access="read"/>
    <property name="Volume" type="d" access="read"/>
    <property name="Position" type="x" access="read">
      <annotation name="org.freedesktop.DBus.Property.EmitsChangedSignal" value="false"/>
    </property>
    <property name="CanGoNext" type="b" access="read"/>
    <property name="CanGoPrevious" type="b" access="read"/>
    <property name="CanPlay" type="b" access="read"/>
    <property name="CanPause" type="b" access="read"/>
    <property name="CanSeek" type="b" access="read"/>
    <property name="CanControl" type="b" access="read"/>
  </interface>
</node>
)xml";

        std::string_view playback_status(std::string_view status) {
            if (status == "playing" || status == "forward-seek" || status == "reverse-seek")
                return "Playing";
            return status == "paused" ? "Paused" : "Stopped";
        }

        void forward_reply(GObject* source, GAsyncResult* result, gpointer data) {
            auto* invocation = G_DBUS_METHOD_INVOCATION(data);
            GError* error = nullptr;
            if (GVariant* reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error)) {
                g_variant_unref(reply);
                g_dbus_method_invocation_return_value(invocation, nullptr);
            } else {
                g_dbus_method_invocation_return_gerror(invocation, error);
                g_clear_error(&error);
            }
        }

    } // namespace

    struct PhoneMedia::State {
        explicit State(BluezMonitor& monitor) : bluez(monitor) {}

        BluezMonitor& bluez;
        GDBusConnection* session = nullptr;
        guint owner = 0;
        guint root_id = 0;
        guint player_id = 0;
        MediaPlayer player;
        uint64_t track_serial = 0;

        void update();
        void publish();
        void withdraw();
        GVariant* metadata() const;
        gint64 position() const;

        static GVariant* get_property(
            GDBusConnection*, const char*, const char*, const char*, const char* property, GError**, gpointer data);
        static void call_method(GDBusConnection*,
                                const char*,
                                const char*,
                                const char*,
                                const char* method,
                                GVariant*,
                                GDBusMethodInvocation* invocation,
                                gpointer data);
    };

    GVariant* PhoneMedia::State::metadata() const {
        GVariantBuilder metadata;
        g_variant_builder_init(&metadata, G_VARIANT_TYPE_VARDICT);
        const std::string id =
            player.track ? "/org/mpris/MediaPlayer2/Track/" + std::to_string(track_serial) : NO_TRACK;
        g_variant_builder_add(&metadata, "{sv}", "mpris:trackid", g_variant_new_object_path(id.c_str()));
        if (player.track) {
            const auto& track = *player.track;
            if (!track.title.empty())
                g_variant_builder_add(&metadata, "{sv}", "xesam:title", g_variant_new_string(track.title.c_str()));
            if (!track.artist.empty()) {
                const char* artists[] = {track.artist.c_str()};
                g_variant_builder_add(&metadata, "{sv}", "xesam:artist", g_variant_new_strv(artists, 1));
            }
            if (!track.album.empty())
                g_variant_builder_add(&metadata, "{sv}", "xesam:album", g_variant_new_string(track.album.c_str()));
            if (track.duration_ms && track.duration_ms != std::numeric_limits<uint32_t>::max())
                g_variant_builder_add(&metadata,
                                      "{sv}",
                                      "mpris:length",
                                      g_variant_new_int64(static_cast<gint64>(track.duration_ms) * 1000));
        }
        return g_variant_builder_end(&metadata);
    }

    gint64 PhoneMedia::State::position() const {
        if (player.path.empty() || !player.track)
            return 0;
        // Read on demand. Position changes alone do not need a snapshot update or an MPRIS signal.
        GVariant* reply = g_dbus_connection_call_sync(bluez.connection(),
                                                      "org.bluez",
                                                      player.path.c_str(),
                                                      PROPERTIES_IFACE,
                                                      "Get",
                                                      g_variant_new("(ss)", BLUEZ_PLAYER_IFACE, "Position"),
                                                      G_VARIANT_TYPE("(v)"),
                                                      G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                                      1000,
                                                      nullptr,
                                                      nullptr);
        if (!reply)
            return 0;

        GVariant* value = nullptr;
        g_variant_get(reply, "(v)", &value);
        uint32_t milliseconds = g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(value) : 0;
        g_variant_unref(value);
        g_variant_unref(reply);
        const uint32_t duration = player.track->duration_ms;
        if (duration && duration != std::numeric_limits<uint32_t>::max())
            milliseconds = std::min(milliseconds, duration);
        else if (milliseconds == std::numeric_limits<uint32_t>::max())
            return 0;
        return static_cast<gint64>(milliseconds) * 1000;
    }

    GVariant* PhoneMedia::State::get_property(
        GDBusConnection*, const char*, const char*, const char*, const char* property, GError**, gpointer data) {
        const auto& state = *static_cast<State*>(data);
        const std::string_view name = property;
        if (name == "Identity")
            return g_variant_new_string("iPhone");
        if (name == "SupportedUriSchemes" || name == "SupportedMimeTypes")
            return g_variant_new_strv(nullptr, 0);
        if (name == "PlaybackStatus")
            return g_variant_new_string(playback_status(state.player.status).data());
        if (name == "Metadata")
            return state.metadata();
        if (name == "Position")
            return g_variant_new_int64(state.position());
        if (name == "Rate" || name == "MinimumRate" || name == "MaximumRate" || name == "Volume")
            return g_variant_new_double(1.0);
        return g_variant_new_boolean(name == "CanPlay" || name == "CanPause" || name == "CanGoNext" ||
                                     name == "CanGoPrevious" || name == "CanControl");
    }

    void PhoneMedia::State::call_method(GDBusConnection*,
                                        const char*,
                                        const char*,
                                        const char*,
                                        const char* method,
                                        GVariant*,
                                        GDBusMethodInvocation* invocation,
                                        gpointer data) {
        auto& state = *static_cast<State*>(data);
        const std::string_view name = method;
        if (name == "Raise" || name == "Quit" || name == "Seek" || name == "SetPosition") {
            g_dbus_method_invocation_return_value(invocation, nullptr);
            return;
        }
        if (name == "OpenUri") {
            g_dbus_method_invocation_return_error_literal(
                invocation, G_DBUS_ERROR, G_DBUS_ERROR_NOT_SUPPORTED, "The iPhone player cannot open a URI");
            return;
        }

        const auto objects = state.bluez.snapshot();
        const auto* current = phone_media_player(objects, supervised_address(load_config()));
        if (!current || current->device_path != state.player.device_path) {
            g_dbus_method_invocation_return_error_literal(
                invocation, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "The iPhone audio route is no longer available");
            return;
        }

        if (name == "PlayPause")
            method = playback_status(current->status) == "Playing" ? "Pause" : "Play";
        g_dbus_connection_call(state.bluez.connection(),
                               "org.bluez",
                               current->path.c_str(),
                               BLUEZ_PLAYER_IFACE,
                               method,
                               nullptr,
                               G_VARIANT_TYPE_UNIT,
                               G_DBUS_CALL_FLAGS_NO_AUTO_START,
                               3000,
                               nullptr,
                               forward_reply,
                               invocation);
    }

    void PhoneMedia::State::publish() {
        GError* error = nullptr;
        session = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
        if (session) {
            constexpr GDBusInterfaceVTable vtable = {call_method, get_property, nullptr, {nullptr}};
            GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(INTROSPECTION, &error);
            if (info) {
                root_id = g_dbus_connection_register_object(
                    session, MPRIS_PATH, info->interfaces[0], &vtable, this, nullptr, &error);
                if (root_id)
                    player_id = g_dbus_connection_register_object(
                        session, MPRIS_PATH, info->interfaces[1], &vtable, this, nullptr, &error);
                g_dbus_node_info_unref(info);
            }
            if (player_id) {
                owner = g_bus_own_name_on_connection(
                    session, PHONE_MPRIS_NAME, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, nullptr, nullptr, nullptr, nullptr);
                return;
            }
        }

        debug::log(DEBUG, "phone media: cannot publish MPRIS player: {}", error ? error->message : "unknown error");
        g_clear_error(&error);
        withdraw();
    }

    void PhoneMedia::State::withdraw() {
        if (owner)
            g_bus_unown_name(owner);
        if (root_id)
            g_dbus_connection_unregister_object(session, root_id);
        if (player_id)
            g_dbus_connection_unregister_object(session, player_id);
        owner = root_id = player_id = 0;
        g_clear_object(&session);
        player = {};
    }

    void PhoneMedia::State::update() {
        const auto objects = bluez.snapshot();
        const auto* next = phone_media_player(objects, supervised_address(load_config()));
        if (!next) {
            withdraw();
            return;
        }

        if (session && g_dbus_connection_is_closed(session))
            withdraw();

        const bool track_changed = player.track != next->track || player.path != next->path;
        const bool status_changed = playback_status(player.status) != playback_status(next->status);
        player = *next;
        if (track_changed)
            ++track_serial;

        if (!owner) {
            publish();
        } else if (track_changed || status_changed) {
            GVariantBuilder changed;
            g_variant_builder_init(&changed, G_VARIANT_TYPE_VARDICT);
            if (track_changed)
                g_variant_builder_add(&changed, "{sv}", "Metadata", metadata());
            if (status_changed)
                g_variant_builder_add(
                    &changed, "{sv}", "PlaybackStatus", g_variant_new_string(playback_status(player.status).data()));
            g_dbus_connection_emit_signal(
                session,
                nullptr,
                MPRIS_PATH,
                PROPERTIES_IFACE,
                "PropertiesChanged",
                g_variant_new(
                    "(s@a{sv}@as)", PLAYER_IFACE, g_variant_builder_end(&changed), g_variant_new_strv(nullptr, 0)),
                nullptr);
        }
    }

    PhoneMedia::PhoneMedia(BluezMonitor& bluez) : state_(std::make_unique<State>(bluez)) {}

    PhoneMedia::~PhoneMedia() { stop(); }

    void PhoneMedia::update() {
        state_->bluez.invoke_sync([this] { state_->update(); });
    }

    void PhoneMedia::stop() {
        state_->bluez.invoke_sync([this] { state_->withdraw(); });
    }

} // namespace tether::bluetooth
