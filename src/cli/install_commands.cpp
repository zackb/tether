#include "commands.hpp"

#include <cstdio>
#include <fstream>
#include <tether/extension_host.hpp>
#include <tether/i18n.hpp>
#include <tether/log.hpp>
#include <tether/packaging.hpp>
#include <tether/service.hpp>
#include <unistd.h>

namespace tether::cli {

    namespace {

        // systemd is what runs the unit, so writing one where there is no systemd would
        // leave a dead file and instructions that go nowhere.
        bool has_systemd() {
            if (systemd_booted())
                return true;
            fprintf(stdout,
                    _("No systemd on this machine, so there is no user service to manage. Start tetherd from "
                      "whatever this system uses for services, or let a client start it on demand.\n"));
            return false;
        }

    } // namespace

    int install_extension_host_manifests(Client&, const Args&) {
        const auto result = install_extension_host();

        for (const auto& path : result.written)
            fprintf(stdout, _("Installed %s\n"), path.c_str());

        for (const auto& err : result.errors)
            debug::log(ERR, "{}\n", err);

        if (!result.errors.empty())
            return 1;

        if (result.written.empty()) {
            if (const auto overrides = extension_host_overrides(); !overrides.empty()) {
                fprintf(
                    stdout,
                    _("The Flatpak cannot see any browser or mail client yet. For each one you use, run its line, then "
                      "run this again:\n\n"));
                for (const auto& command : overrides)
                    fprintf(stdout, "  %s\n", command.c_str());
                return 1;
            }
            fprintf(stdout,
                    _("No browser or mail client profile was found for this user, so nothing was installed. Start "
                      "Firefox, Thunderbird, or Chromium once and run this again.\n"));
            return 1;
        }

        fprintf(stdout, _("\nRestart the browser or mail client to pick this up.\n"));
        return 0;
    }

    // The unit the distro packages install. A portable (AppImage, Flatpak) build has no way to put it there, so the
    // binary gives the commands to run.
    int install_btclass_unit(Client&, const Args&) {
        static constexpr const char* kPath = "/etc/systemd/system/tether-btclass@.service";

        if (geteuid() != 0) {
            debug::log(ERR, _("Writing {} needs root. Run this with sudo.\n"), kPath);
            return 1;
        }

        std::ofstream out(kPath, std::ios::trunc);
        out << packaging::BTCLASS_UNIT;
        out.close();
        if (!out) {
            debug::log(ERR, _("Could not write {}.\n"), kPath);
            return 1;
        }

        fprintf(stdout, _("Installed %s\n"), kPath);
        fprintf(stdout,
                _("\nIt is not enabled. Run 'systemctl daemon-reload', then "
                  "'systemctl enable --now tether-btclass@hci0' to apply it.\n"));
        return 0;
    }

    int install_service(Client&, const Args&) {
        if (!has_systemd())
            return 1;

        const auto result = install_tetherd_service();

        for (const auto& err : result.errors)
            debug::log(ERR, "{}\n", err);
        if (!result.errors.empty())
            return 1;

        fprintf(stdout, _("Installed %s\n"), result.path.c_str());
        fprintf(stdout,
                _("\nTether does not enable it for you. To start the daemon now and on every login:\n\n"
                  "systemctl --user daemon-reload\n"
                  "systemctl --user enable --now tetherd.service\n\n"
                  "On a server you log out of, keep the user session alive too:\n\n"
                  "loginctl enable-linger $USER\n"));
        return 0;
    }

    int uninstall_service(Client&, const Args&) {
        if (!has_systemd())
            return 1;

        const auto result = uninstall_tetherd_service();

        for (const auto& err : result.errors)
            debug::log(ERR, "{}\n", err);
        if (!result.errors.empty())
            return 1;

        if (!result.changed) {
            fprintf(stdout, _("No tetherd user service was installed for this user.\n"));
            return 0;
        }

        fprintf(stdout, _("Removed %s\n"), result.path.c_str());
        fprintf(stdout, _("\nRun 'systemctl --user daemon-reload' to forget it.\n"));
        return 0;
    }

} // namespace tether::cli
