#pragma once

#include <filesystem>
#include <glib.h>

namespace tether::ui {

    struct AutostartSettings {
        bool enabled = false;
        bool start_in_tray = false;
    };

    // An empty config_home uses the user's XDG config directory.
    AutostartSettings read_autostart_settings(const std::filesystem::path& config_home = {});
    bool write_autostart_settings(AutostartSettings settings,
                                  GError** error,
                                  const std::filesystem::path& config_home = {});

} // namespace tether::ui
