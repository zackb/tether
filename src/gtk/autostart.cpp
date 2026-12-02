#include "autostart.hpp"

#include <cerrno>
#include <glib/gstdio.h>

namespace tether::ui {

    namespace {

        constexpr const char* DESKTOP_GROUP = G_KEY_FILE_DESKTOP_GROUP;
        constexpr const char* PROGRAM = "tether-gtk";
        constexpr const char* TRAY_COMMAND = "tether-gtk --tray";

        std::filesystem::path autostart_path(const std::filesystem::path& config_home) {
            auto dir = config_home;
            if (dir.empty()) {
                dir = g_get_user_config_dir();
                if (!dir.is_absolute())
                    dir = std::filesystem::path(g_get_home_dir()) / ".config";
            }
            return dir / "autostart" / "io.github.zackb.tether-autostart.desktop";
        }

    } // namespace

    AutostartSettings read_autostart_settings(const std::filesystem::path& config_home) {
        const auto path = autostart_path(config_home);
        GKeyFile* entry = g_key_file_new();
        AutostartSettings settings;
        if (g_key_file_load_from_file(entry, path.c_str(), G_KEY_FILE_NONE, nullptr)) {
            gchar* command = g_key_file_get_string(entry, DESKTOP_GROUP, "Exec", nullptr);
            settings.start_in_tray = g_strcmp0(command, TRAY_COMMAND) == 0;
            settings.enabled = (settings.start_in_tray || g_strcmp0(command, PROGRAM) == 0) &&
                               !g_key_file_get_boolean(entry, DESKTOP_GROUP, "Hidden", nullptr);
            g_free(command);
        }
        g_key_file_unref(entry);
        return settings;
    }

    bool
        write_autostart_settings(AutostartSettings settings, GError** error, const std::filesystem::path& config_home) {
        const auto path = autostart_path(config_home);
        const auto dir = path.parent_path();
        if (g_mkdir_with_parents(dir.c_str(), 0700) != 0) {
            const int code = errno;
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(code), "%s: %s", dir.c_str(), g_strerror(code));
            return false;
        }

        GKeyFile* entry = g_key_file_new();
        g_key_file_set_string(entry, DESKTOP_GROUP, "Type", "Application");
        g_key_file_set_string(entry, DESKTOP_GROUP, "Name", "Tether");
        g_key_file_set_string(entry, DESKTOP_GROUP, "Icon", "tether");
        g_key_file_set_string(entry, DESKTOP_GROUP, "TryExec", PROGRAM);
        g_key_file_set_string(entry, DESKTOP_GROUP, "Exec", settings.start_in_tray ? TRAY_COMMAND : PROGRAM);
        // Keep the Exec line when disabled so re-enabling restores the launch mode.
        g_key_file_set_boolean(entry, DESKTOP_GROUP, "Hidden", !settings.enabled);
        const bool saved = g_key_file_save_to_file(entry, path.c_str(), error);
        g_key_file_unref(entry);
        return saved;
    }

} // namespace tether::ui
