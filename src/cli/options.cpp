#include "options.hpp"
#include "output.hpp"
#include "verbs.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <sstream>
#include <tether/core.hpp>
#include <tether/i18n.hpp>
#include <tether/log.hpp>

namespace tether::cli {

    namespace {

        const Option kOptions[] = {
            {"-h, --help", N_("Show this help message.")},
            {"-v, --version", N_("Print the tether version.")},
            {"-g, --get-clipboard", N_("Retrieve the current Wayland clipboard text."), get_clipboard},
            {"-s, --set-clipboard",
             N_("Take string input and copy it to the local Wayland clipboard."),
             set_clipboard,
             Takes::ValueOrStdin},
            {"--share-clipboard", N_("Send the current Wayland clipboard to connected devices."), share_clipboard},
            {"-f, --send-file", N_("Send a file through tether."), send_file, Takes::Value},
            {"--to <name>", N_("With --send-file, send to one paired device (name or fingerprint).")},
            {"-n, --native-host", N_("Start the browser Native Messaging Host proxy loop."), run_native_host},
            {"-d, --discover",
             N_("Scan the local network for tetherd instances via mDNS."),
             discover,
             Takes::Nothing,
             Daemon::Unused},
            {"--host <ip>", N_("Connect over TCP to daemon ip instead of UNIX Socket.")},
            {"--port <num>", N_("Connect over TCP port (default 5134).")},
            {"--timeout <ms>", N_("Discovery scan duration in milliseconds (default 3000).")},
            {"--list-devices", N_("List all paired connection devices."), list_devices, Takes::Nothing, Daemon::Unused},
            {"--networks", N_("List the networks this computer is on and whether Tether shows on them."), run_networks},
            {"--trust-network [key]",
             N_("Show Tether on a network. Without a key, the one hidden network."),
             run_networks,
             Takes::Value},
            {"--untrust-network [key]", N_("Hide Tether on a network again."), run_networks, Takes::Value},
            {"--lan-scope <trusted|all|off>",
             N_("Show Tether on trusted networks only, on every network, or use Bluetooth only."),
             run_networks,
             Takes::Value},
            {"--bt-setup", N_("Show the one-time system setup Bluetooth still needs."), print_bt_setup},
            {"--bt-status", N_("Show Bluetooth adapter capability and delivery mode."), print_bt_status},
            {"--bt-devices", N_("List Bluetooth devices known to BlueZ."), print_bt_devices},
            {"--bt-connection", N_("Show Bluetooth link and profile connection state."), print_bt_connection},
            {"--bt-airpods", N_("Show AirPods and case battery."), print_bt_airpods},
            {"--bt-airpods-enable", N_("Manage AirPods from Tether at all: on or off."), set_bt_toggle, Takes::Value},
            {"--bt-airpods-mode",
             N_("Set the AirPods listening mode: off, anc, transparency, adaptive."),
             set_bt_airpods_mode,
             Takes::Value},
            {"--bt-airpods-pause",
             N_("Pause local playback when an AirPod is removed: never, one-removed, both-removed."),
             set_bt_airpods_pause,
             Takes::Value},
            {"--bt-airpods-auto-connect",
             N_("Connect the AirPods when they are put in near this computer: on or off."),
             set_bt_toggle,
             Takes::Value},
            {"--bt-airpods-handoff",
             N_("Hand the AirPods to the iPhone during a call: on or off."),
             set_bt_toggle,
             Takes::Value},
            {"--bt-lock-on-away",
             N_("Lock the session when the iPhone goes out of range: on or off."),
             set_bt_toggle,
             Takes::Value},
            {"--bt-yield-when-inactive",
             N_("Release messages and contacts while this computer is locked or idle: on or off."),
             set_bt_toggle,
             Takes::Value},
            {"--bt-release",
             N_("Release a profile for another computer until claimed: map, pbap, ancs, or all."),
             set_bt_hold,
             Takes::Value},
            {"--bt-claim", N_("Take back a released profile: map, pbap, ancs, or all."), set_bt_hold, Takes::Value},
            {"--bt-threads", N_("List iPhone message conversations."), print_bt_threads},
            {"--bt-messages <thread>", N_("Show messages in one conversation."), print_bt_messages, Takes::Value},
            {"--bt-send <thread> <text>", N_("Reply in one conversation."), send_bt_message, Takes::TwoValues},
            {"--bt-contacts [query]",
             N_("List iPhone contacts, or search them by name or number."),
             print_bt_contacts,
             Takes::Value},
            {"--bt-contacts-sort <first|last>",
             N_("List contacts by first or last name."),
             set_bt_contacts_sort,
             Takes::Value},
            {"--bt-pair <addr> [--explicit-pair]",
             N_("Pair with an iPhone over Bluetooth."),
             pair_bluetooth,
             Takes::Value},
            {"--explicit-pair",
             N_("Ask the iPhone to authenticate directly instead of connecting first. Tether falls back to this on "
                "its own; use it to skip straight there.")},
            {"--bt-unpair <addr>", N_("Remove a Bluetooth bond."), pair_bluetooth, Takes::Value},
            {"--bt-solicit",
             N_("Re-advertise for ANCS so the iPhone shows its permission toggles again, without removing "
                "the bond."),
             solicit_ancs},
            {"--bt-enable <on|off>", N_("Connect to the iPhone over Bluetooth, or stop."), set_bt_toggle, Takes::Value},
            {"--bt-ancs <on|off>", N_("Turn notification mirroring on or off."), set_bt_toggle, Takes::Value},
            {"--bt-ancs-content <on|off>",
             N_("Mirror notification titles and bodies, not just the app."),
             set_bt_toggle,
             Takes::Value},
            {"--bt-app-icons <on|off>",
             N_("Download each notifying app's real icon from Apple's App Store. Only the app's identifier is sent."),
             set_bt_toggle,
             Takes::Value},
            {"--bt-ancs-mute <app>",
             N_("Stop desktop popups from an iPhone app, by name or bundle id. It still lists in --bt-notifications."),
             set_app_muted,
             Takes::AnyValue},
            {"--bt-ancs-unmute <app>",
             N_("Show desktop popups from a muted iPhone app again."),
             set_app_muted,
             Takes::AnyValue},
            {"--bt-retention <encrypted|plaintext|none>",
             N_("How message history and contacts are kept on disk. Encrypted uses a key from the desktop keyring; "
                "none deletes what is stored and keeps nothing further."),
             set_bt_retention,
             Takes::Value},
            {"--bt-adapter <hciN|auto>", N_("Choose which Bluetooth controller to use."), set_bt_adapter, Takes::Value},
            {"--bt-notifications", N_("List mirrored iPhone notifications."), print_bt_notifications},
            {"--bt-calls", N_("List calls on the iPhone."), print_bt_calls},
            {"--bt-call <number>", N_("Place a call from the iPhone."), place_call, Takes::Value},
            {"--bt-answer", N_("Answer the ringing call."), answer_call},
            {"--bt-hangup", N_("Hang up every call."), hang_up_calls},
            {"--bt-calls-enable <on|off>",
             N_("Turn call control on or off. Calls run over Bluetooth Hands-Free; the audio stays on the iPhone."),
             set_bt_toggle,
             Takes::Value},
            {"--bt-call-audio <on|off>",
             N_("Play call audio on this computer, or leave it on the iPhone. Needs PipeWire to be the stack holding "
                "Hands-Free; off applies from the next call."),
             set_call_audio,
             Takes::AnyValue},
            {"--bt-phone-audio [here|phone|auto]",
             N_("Play the iPhone's music and sounds on this computer, or keep them on the iPhone. auto leaves it to "
                "the iPhone and the audio server. Without an argument, show where it plays."),
             bt_phone_audio,
             Takes::Value},
            {"--bt-diagnostics", N_("Print a redacted Bluetooth report for a bug report."), print_bt_diagnostics},
            {"--install-extension-host",
             N_("Install the browser and mail extension's native messaging manifests for this user. Needed only for "
                "portable builds; the distro packages install them system-wide."),
             install_extension_host_manifests,
             Takes::Nothing,
             Daemon::Unused},
            {"--install-btclass-unit",
             N_("Write the tether-btclass@.service unit, which sets the Bluetooth adapter class iOS requires. Needs "
                "root, and never enables it. Needed only for portable builds; the distro packages install it."),
             install_btclass_unit,
             Takes::Nothing,
             Daemon::Unused},
            {"--install-service",
             N_("Write the tetherd systemd user service for this user, and print how to enable it. Needed only for "
                "portable builds; the distro packages install it."),
             install_service,
             Takes::Nothing,
             Daemon::Unused},
            {"--uninstall-service",
             N_("Remove the tetherd systemd user service this user installed."),
             uninstall_service,
             Takes::Nothing,
             Daemon::Unused},
            {"--status", N_("Show what the daemon is doing: devices, links, and recent transfers."), print_status},
            {"--pending", N_("List Wi-Fi pairing requests waiting to be accepted."), print_pending},
            {"--accept <fingerprint>", N_("Accept a pending pairing request locally."), accept_device, Takes::Value},
            {"--forget <fingerprint>", N_("Remove a Wi-Fi pairing and drop its session."), forget_device, Takes::Value},
            {"--pair", N_("Send a pair_request over TCP to the daemon."), request_pairing},
        };

        bool parse_int(const std::string& text, int& out) {
            const char* end = text.data() + text.size();
            int value = 0;
            auto [stop, ec] = std::from_chars(text.data(), end, value);
            if (ec != std::errc{} || stop != end)
                return false;
            out = value;
            return true;
        }

    } // namespace

    const Option* find_option(const std::string& flag) {
        if (!flag.starts_with('-'))
            return nullptr;
        for (const auto& option : kOptions) {
            std::istringstream words(option.flags);
            for (std::string word; words >> word;) {
                if (word.ends_with(','))
                    word.pop_back();
                if (word == flag)
                    return &option;
            }
        }
        return nullptr;
    }

    std::optional<int> parse_args(const std::vector<std::string>& words, Args& args) {
        size_t i = 1;
        // Each takes the next word as a value, and leaves `out` alone when there is none.
        const auto take_any = [&](std::string& out) {
            if (i + 1 >= words.size())
                return false;
            out = words[++i];
            return true;
        };
        const auto take = [&](std::string& out) {
            return i + 1 < words.size() && !words[i + 1].starts_with('-') && take_any(out);
        };

        for (; i < words.size(); ++i) {
            const std::string& word = words[i];
            std::string number;
            if (word == "-h" || word == "--help") {
                print_help();
                return 0;
            } else if (word == "-v" || word == "--version") {
                fprintf(stdout, "tether %s\n", get_version().c_str());
                return 0;
            } else if (word == "--explicit-pair") {
                args.explicit_pair = true;
            } else if (word == "--to") {
                take_any(args.send_to);
            } else if (word == "--host") {
                take(args.host);
            } else if (word == "--port") {
                if (take(number) && !parse_int(number, args.port)) {
                    debug::log(ERR, _("--port expects a number.\n"));
                    return 1;
                }
            } else if (word == "--timeout") {
                if (take(number) && !parse_int(number, args.timeout_ms)) {
                    debug::log(ERR, _("--timeout expects a number in milliseconds.\n"));
                    return 1;
                }
            } else if (const Option* option = find_option(word)) {
                args.action = option;
                args.flag = word;
                switch (option->takes) {
                case Takes::Nothing:
                    break;
                case Takes::Value:
                case Takes::ValueOrStdin:
                    take(args.value);
                    break;
                case Takes::AnyValue:
                    take_any(args.value);
                    break;
                case Takes::TwoValues:
                    take(args.value);
                    take_any(args.second_value);
                    break;
                }
            }
        }

        if (!args.action) {
            debug::log(ERR, _("Unknown action. Run tether --help for options\n"));
            return 1;
        }
        return std::nullopt;
    }

    void print_help() {
        fprintf(stdout, "%s\n\n%s\n", _("tether - Wayland companion CLI"), _("Options:"));

        size_t col = 0;
        for (const auto& opt : kOptions)
            col = std::max(col, display_width(opt.flags));

        const size_t total = term_width();
        const size_t desc_width = total > col + 8 ? total - col - 4 : 40;
        for (const auto& opt : kOptions) {
            const std::string pad(col - display_width(opt.flags), ' ');
            const auto lines = wrap(_(opt.desc), desc_width);
            for (size_t i = 0; i < lines.size(); ++i) {
                const std::string prefix = i == 0 ? opt.flags + pad : std::string(col, ' ');
                fprintf(stdout, "  %s  %s\n", prefix.c_str(), lines[i].c_str());
            }
        }

        fprintf(stdout, "\n%s\n", _("Commands:"));

        size_t verb_col = 0;
        for (size_t i = 0; i < kVerbCount; ++i)
            verb_col = std::max(verb_col, display_width(kVerbs[i].usage));

        const size_t verb_desc_width = total > verb_col + 8 ? total - verb_col - 4 : 40;
        for (size_t i = 0; i < kVerbCount; ++i) {
            const auto& verb = kVerbs[i];
            const std::string pad(verb_col - display_width(verb.usage), ' ');
            // One description per capability: a subcommand borrows its flag's.
            const Option* option = find_option(verb.flag);
            auto lines = wrap(option ? _(option->desc) : "", verb_desc_width);
            if (lines.empty())
                lines.emplace_back();
            for (size_t line = 0; line < lines.size(); ++line) {
                const std::string prefix = line == 0 ? verb.usage + pad : std::string(verb_col, ' ');
                fprintf(stdout, "  %s  %s\n", prefix.c_str(), lines[line].c_str());
            }
        }

        // Literal invocations: never translated.
        fprintf(stdout,
                "  %-*s  %s\n",
                static_cast<int>(verb_col),
                "tether bt <name> ...",
                _("Any --bt-<name> flag, as a subcommand."));

        fprintf(stdout,
                "\n%s\n"
                "  tether paste\n"
                "  tether paste --host 127.0.0.1\n"
                "  echo \"pipe\" | tether copy\n"
                "  tether discover --timeout 5000\n"
                "  tether send ./report.pdf\n"
                "  tether accept 9a4f21...\n"
                "  tether bt pair AA:BB:CC:DD:EE:FF\n",
                _("Examples:"));
    }

} // namespace tether::cli
