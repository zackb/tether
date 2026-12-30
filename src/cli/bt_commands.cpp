#include "commands.hpp"
#include "daemon_io.hpp"
#include "output.hpp"

#include <algorithm>
#include <cstdio>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <string>
#include <strings.h>
#include <tether/bluetooth/config.hpp>
#include <tether/i18n.hpp>
#include <tether/log.hpp>
#include <tether/version.hpp>
#include <unistd.h>
#include <vector>

namespace tether::cli {

    namespace {

        // A setting that is only on or off.
        struct Toggle {
            const char* flag;
            const char* command;
            const char* on; // what to print once it is set
            const char* off;
        };

        constexpr Toggle kToggles[] = {
            {"--bt-enable",
             "bt_set_enabled",
             N_("Bluetooth enabled.\n"),
             N_("Bluetooth disabled. Tether will not reconnect the iPhone. A link that is\n"
                "already up stays up until you disconnect it or the phone goes out of range.\n")},
            {"--bt-ancs", "bt_set_ancs", N_("Notification mirroring enabled."), N_("Notification mirroring disabled.")},
            {"--bt-ancs-content",
             "bt_set_ancs_content",
             N_("Notification contents enabled."),
             N_("Notification contents disabled.")},
            {"--bt-app-icons", "bt_set_app_icons", N_("Real app icons enabled."), N_("Real app icons disabled.")},
            {"--bt-calls-enable", "bt_set_calls", N_("Call control enabled."), N_("Call control disabled.")},
            {"--bt-lock-on-away",
             "bt_set_lock_on_away",
             N_("The session will lock when the iPhone goes out of range."),
             N_("Locking on the iPhone going out of range is off.")},
            {"--bt-yield-when-inactive",
             "bt_set_yield_when_inactive",
             N_("Messages and contacts will be released while this computer is locked or idle."),
             N_("Messages and contacts stay connected while this computer is locked or idle.")},
            {"--bt-airpods-enable",
             "bt_airpods_enable",
             N_("Tether is managing the AirPods."),
             N_("Tether has released the AirPods channel for another program.")},
            {"--bt-airpods-auto-connect",
             "bt_airpods_auto_connect",
             N_("AirPods will connect when they are put in near this computer."),
             N_("AirPods will not connect on their own.")},
            {"--bt-airpods-handoff",
             "bt_airpods_handoff",
             N_("An iPhone call will hand the AirPods to the phone and take them back after."),
             N_("AirPods handoff is off.")},
        };

        // /org/bluez/hci0 -> hci0
        std::string adapter_id(const std::string& path) {
            const auto slash = path.find_last_of('/');
            return slash == std::string::npos ? path : path.substr(slash + 1);
        }

        // Accepts either spelling: hciN or the address.
        bool adapter_known(const nlohmann::json& status, const std::string& id) {
            for (const auto& adapter : status.value("adapters", nlohmann::json::array())) {
                const std::string path = adapter.value("path", "");
                const std::string address = adapter.value("address", "");
                if (strcasecmp(adapter_id(path).c_str(), id.c_str()) == 0 ||
                    strcasecmp(address.c_str(), id.c_str()) == 0)
                    return true;
            }
            return false;
        }

        // Reports the daemon's own bt_call_result rather than assuming the send worked.
        int run_call_command(Client& client, const nlohmann::json& command, const char* done) {
            auto resp = request(client, command, _("Could not reach the daemon.\n"));
            if (!resp)
                return 1;
            if (!resp->value("success", false)) {
                debug::log(ERR, "{}\n", resp->value("message", _("The call could not be placed.")));
                return 1;
            }
            fprintf(stdout, "%s\n", done);
            return 0;
        }

        int print_phone_audio(Client& client) {
            const auto status =
                request(client, {{"command", "bt_status"}}, _("Could not read Bluetooth status from the daemon.\n"));
            if (!status)
                return 1;
            const std::string route = status->value("phone_audio_route", "unavailable");
            fprintf(stdout,
                    "%s\n%s\n",
                    route == "here"    ? _("The iPhone's audio plays on this computer.")
                    : route == "phone" ? _("The iPhone's audio stays on the iPhone.")
                                       : _("Unavailable: the iPhone is not connected over Classic, or the audio "
                                           "server does not offer the a2dp_sink role."),
                    tr_format(_("Remembered choice: {}"), status->value("phone_audio", "auto")).c_str());
            return 0;
        }

        // Asks whether the iPhone shows the same code. Never true without a terminal to ask on.
        bool confirm_pairing_code(const std::string& code) {
            if (!isatty(STDIN_FILENO)) {
                fprintf(stdout, _("\n  Cannot confirm the pairing code: input is not a terminal.\n"));
                fflush(stdout);
                return false;
            }
            fprintf(stdout, _("\n  The iPhone should be showing this code: %s\n  Does it match? [y/N] "), code.c_str());
            fflush(stdout);
            char answer[16] = {0};
            return fgets(answer, sizeof(answer), stdin) && (answer[0] == 'y' || answer[0] == 'Y');
        }

        // Pairing takes tens of seconds and reports progress as it goes, so this prints
        // events until the terminal result arrives.
        int run_bt_transaction(Client& client, nlohmann::json command) {
            const std::string name = command["command"];
            const std::string operation_id = name + "-" + std::to_string(getpid()) + "-0";
            command["operation_id"] = operation_id;

            return run_operation(
                client,
                command,
                _("Daemon closed the connection before the operation finished.\n"),
                [&](const nlohmann::json& event) -> std::optional<int> {
                    if (event.contains("operation_id") && event.value("operation_id", "") != operation_id)
                        return std::nullopt;

                    const std::string cmd = event.value("command", "");
                    if (cmd == "bt_pair_progress") {
                        fprintf(
                            stdout, "  %-12s %s\n", event.value("step", "").c_str(), event.value("detail", "").c_str());
                        fflush(stdout);
                    } else if (cmd == "bt_pair_confirm_request") {
                        const bool accept = confirm_pairing_code(event.value("code", ""));
                        client.send(
                            nlohmann::json(
                                {{"command", "bt_pair_confirm"}, {"operation_id", operation_id}, {"accept", accept}})
                                .dump() +
                            "\n");
                    } else if (cmd == name + "_result") {
                        fprintf(stdout, "\n%s\n", event.value("message", "").c_str());
                        return event.value("success", false) ? 0 : 1;
                    }
                    return std::nullopt;
                });
        }

    } // namespace

    // A package upgrade replaces the binaries but leaves the old tetherd running.
    void warn_if_daemon_is_older(Client& client) {
        std::string running;
        try {
            auto status = nlohmann::json::parse(client.send_and_wait("{\"command\":\"bt_status\"}\n"));
            running = status.value("version", "");
        } catch (const std::exception&) {
            return;
        }
        if (running == TETHER_VERSION)
            return;

        // No version field at all means a daemon older than the field itself.
        debug::log(ERR,
                   _("The running tetherd is {}, but this is tether {}. Stop it and it\n"
                     "restarts on demand:\n"
                     "    pkill tetherd\n"),
                   running.empty() ? _("an older build") : running.c_str(),
                   TETHER_VERSION);
    }

    // The two known gaps (adapter class, experimental API) change the machine
    // outside Tether, so they are printed for the user to run, never applied here.
    int print_bt_setup(Client& client, const Args&) {
        auto resp =
            request(client, {{"command", "bt_status"}}, _("Could not read Bluetooth status from the daemon.\n"));
        if (!resp)
            return 1;

        if (!resp->value("available", false)) {
            fprintf(stdout, _("Bluetooth: unavailable (is bluetoothd running?)\n"));
            return 1;
        }

        const auto& cap = (*resp)["capability"];
        const auto& setup = cap["setup"];
        if (setup.empty()) {
            fprintf(stdout, _("Bluetooth setup is complete. Nothing to do.\n"));
            return 0;
        }

        fprintf(stdout,
                P_("\n%zu step left before the iPhone Bluetooth features work:\n",
                   "\n%zu steps left before the iPhone Bluetooth features work:\n",
                   setup.size()),
                setup.size());

        size_t n = 0;
        for (const auto& step : setup) {
            fprintf(stdout, "\n%zu. %s\n\n", ++n, step.value("what", "").c_str());
            std::istringstream lines(step.value("command", ""));
            for (std::string line; std::getline(lines, line);)
                fprintf(stdout, "%s\n", line.c_str());
        }

        fprintf(stdout, _("\nRe-run 'tether --bt-setup' afterwards to confirm.\n"));
        return 0;
    }

    int print_bt_status(Client& client, const Args&) {
        auto resp =
            request(client, {{"command", "bt_status"}}, _("Could not read Bluetooth status from the daemon.\n"));
        if (!resp)
            return 1;

        if (!resp->value("available", false)) {
            fprintf(stdout, _("Bluetooth: unavailable (is bluetoothd running?)\n"));
            return 1;
        }

        const auto& cap = (*resp)["capability"];
        std::vector<Field> fields;
        fields.emplace_back(_("Mode"), cap.value("mode", "unknown"));
        fields.emplace_back(_("Bearer API"), cap.value("bearer_api", "unknown"));

        const std::string secure = cap.contains("secure_connections") && cap["secure_connections"].is_boolean()
                                       ? (cap["secure_connections"].get<bool>() ? "on" : "OFF")
                                       : _("unknown");
        const std::string in_use = cap.value("adapter_id", "");
        fields.emplace_back(_("Adapter"),
                            (in_use.empty() ? std::string{} : in_use + "  ") +
                                tr_format(_("powered={0} central={1} peripheral={2} advertising={3} class={4}"),
                                          yn(cap.value("powered", false)),
                                          yn(cap.value("le_central", false)),
                                          yn(cap.value("le_peripheral", false)),
                                          yn(cap.value("advertising", false)),
                                          cap.value("class_ok", false) ? _("ok") : _("wrong")) +
                                "\n" + tr_format(_("secure-connections={}"), secure));

        if (cap.value("bonded_device_present", false))
            fields.emplace_back(_("Bond"),
                                cap.value("bond_has_le", false)         ? "BR/EDR + LE"
                                : cap.value("bond_carries_ancs", false) ? _("BR/EDR, notifications live")
                                                                        : "BR/EDR only");
        // Mirroring off is otherwise invisible here, and it takes the ANCS
        // solicitation off air, so the iPhone never offers notification access.
        fields.emplace_back(_("Notifications"),
                            resp->value("ancs_enabled", true) ? _("mirroring on")
                                                              : _("mirroring off (tether --bt-ancs on)"));
        std::string muted;
        for (const auto& app : resp->value("muted_apps", nlohmann::json::array()))
            muted += (muted.empty() ? "" : "\n") + app.value("app_name", "") + " (" + app.value("app_id", "") + ")";
        if (!muted.empty())
            fields.emplace_back(_("Muted"), muted);
        std::string link = _("off (--bt-enable on)");
        if (resp->value("enabled", true)) {
            const auto conn = request(client,
                                      {{"command", "bt_connection"}},
                                      _("Could not read Bluetooth connection state from the daemon.\n"));
            if (!conn)
                return 1;
            link = conn->value("classic_connected", false) || conn->value("le_connected", false) ? _("connected")
                                                                                                 : _("connecting");
        }
        fields.emplace_back(_("Tether"), link);

        if (resp->value("retention", "encrypted") == "encrypted" && !resp->value("retention_ready", true))
            fields.emplace_back(_("History"),
                                _("paused - the desktop keyring has no key to offer yet.\n"
                                  "Unlock it, or run 'tether --bt-retention plaintext'."));
        print_fields(fields);

        for (const auto& adapter : (*resp)["adapters"]) {
            const std::string id = adapter_id(adapter.value("path", ""));
            const std::string marker = id == in_use ? std::string("  <- ") + _("in use") : std::string{};
            fprintf(stdout,
                    "  %-5s  %s  %s%s\n",
                    id.c_str(),
                    adapter.value("address", "").c_str(),
                    adapter.value("name", "").c_str(),
                    marker.c_str());
        }

        const std::string pinned = resp->value("adapter", "");
        if (!pinned.empty() && !adapter_known(*resp, pinned))
            fprintf(stdout,
                    "\n  %s\n",
                    tr_format(_("Controller {} is not present; using the first powered one instead."), pinned).c_str());

        if (cap.contains("reasons") && !cap["reasons"].empty()) {
            fprintf(stdout, "\n");
            for (const auto& reason : cap["reasons"])
                fprintf(stdout, "  - %s\n", reason.get<std::string>().c_str());
        }

        const size_t pending = cap.contains("setup") ? cap["setup"].size() : 0;
        if (pending > 0)
            fprintf(stdout,
                    P_("\n%zu setup step remaining. Run: tether --bt-setup\n",
                       "\n%zu setup steps remaining. Run: tether --bt-setup\n",
                       pending),
                    pending);
        return 0;
    }

    int print_bt_devices(Client& client, const Args&) {
        auto resp =
            request(client, {{"command", "bt_list_devices"}}, _("Could not read Bluetooth devices from the daemon.\n"));
        if (!resp)
            return 1;

        const auto& devices = (*resp)["devices"];
        if (devices.empty()) {
            fprintf(stdout, _("No Bluetooth devices known to BlueZ.\n"));
            return 0;
        }

        for (const auto& d : devices) {
            std::string flags;
            auto add = [&flags](const char* name) {
                if (!flags.empty())
                    flags += ",";
                flags += name;
            };
            if (d.value("bonded", false))
                add("bonded");
            if (d.value("connected", false))
                add("connected");
            if (d.value("le_connected", false))
                add("le");
            if (d.value("map", false))
                add("map");
            if (d.value("pbap", false))
                add("pbap");
            if (d.value("ancs", false))
                add("ancs");
            if (d.value("airpods", false))
                add("airpods");
            if (d.value("preferred_bearer", std::string()) == "bredr" && !d.value("le_connected", false))
                add("pinned-bredr");

            fprintf(stdout,
                    "  %-18s %-24s %s%s\n",
                    d.value("address", "").c_str(),
                    d.value("name", "").c_str(),
                    flags.c_str(),
                    d.value("iphone", false) ? "  <- iPhone" : "");
        }
        return 0;
    }

    int print_bt_connection(Client& client, const Args&) {
        auto resp = request(
            client, {{"command", "bt_connection"}}, _("Could not read Bluetooth connection state from the daemon.\n"));
        if (!resp)
            return 1;

        std::vector<Field> fields;
        fields.emplace_back(_("Device present"), yn(resp->value("device_present", false)));
        fields.emplace_back(_("BR/EDR"), yn(resp->value("classic_connected", false)));
        fields.emplace_back(
            _("LE"),
            std::string(yn(resp->value("le_connected", false))) +
                (resp->value("le_available", false) ? "" : " " + std::string(_("(bearer unavailable)"))));

        std::string map = yn(resp->value("map_open", false));
        if (resp->value("map_error", std::string("none")) != "none")
            map += "  [" + resp->value("map_error", "") + "]";
        fields.emplace_back(_("Messages (MAP)"), map);

        std::string pbap = yn(resp->value("pbap_open", false));
        if (resp->value("pbap_error", std::string("none")) != "none")
            pbap += "  [" + resp->value("pbap_error", "") + "]";
        fields.emplace_back(_("Contacts (PBAP)"), pbap);

        fields.emplace_back(_("Notifications"), yn(resp->value("ancs_ready", false)));

        // Null while call control is off, which is the common case.
        const nlohmann::json calls = resp->value("calls", nlohmann::json());
        std::string call_state = yn(calls.is_object() && calls.value("available", false));
        // PipeWire's gateway reports no cellular indicators :(
        if (calls.is_object() && calls.value("available", false) && calls.value("indicators", true)) {
            // Carrier and signal come from the phone over HFP.
            const std::string carrier = calls.value("operator", "");
            call_state += "  [" + (carrier.empty() ? std::string(_("no carrier")) : carrier) +
                          tr_format(_(" signal {}/5"), std::to_string(calls.value("signal", 0))) +
                          (calls.value("roaming", false) ? std::string(" ") + _("roaming") : std::string{}) + "]";
        }
        fields.emplace_back(_("Calls (HFP)"), call_state);
        const auto battery = resp->find("battery");
        fields.emplace_back(_("Battery"),
                            battery != resp->end() && battery->is_number_integer()
                                ? std::to_string(battery->get<int>()) + "%"
                                : _("unknown"));
        print_fields(fields);

        const std::string link = resp->value("link_reason", "");
        const std::string profiles = resp->value("profile_reason", "");
        const std::string notifications = resp->value("ancs_reason", "");
        const std::string call_reason = calls.is_object() ? calls.value("reason", "") : "";
        if (!link.empty())
            fprintf(stdout, "\n  %s\n", link.c_str());
        if (!profiles.empty())
            fprintf(stdout, "  %s\n", profiles.c_str());
        if (!notifications.empty())
            fprintf(stdout, "  %s\n", notifications.c_str());
        if (!call_reason.empty())
            fprintf(stdout, "  %s\n", call_reason.c_str());
        return 0;
    }

    int print_bt_airpods(Client& client, const Args&) {
        const char* failure = _("Could not read the AirPods battery from the daemon.\n");
        auto resp = request(client, {{"command", "bt_airpods"}}, failure);
        if (!resp)
            return 1;
        auto status = request(client, {{"command", "bt_status"}}, failure);
        if (!status)
            return 1;

        if (resp->value("address", "").empty()) {
            fprintf(stdout,
                    "%s",
                    status->value("airpods_enabled", false) ? _("No AirPods connected.\n")
                                                            : _("AirPods management is off.\n"));
            return 0;
        }

        fprintf(stdout, "%s  (%s)\n", resp->value("name", "").c_str(), resp->value("address", "").c_str());

        const auto level = [&](const char* label, const char* key) {
            const int percent = resp->value(key, -1);
            if (percent >= 0)
                fprintf(stdout, "  %-6s %d%%\n", label, percent);
            else
                fprintf(stdout, "  %-6s --\n", label);
        };
        level(_("Left"), "left");
        level(_("Right"), "right");
        level(_("Case"), "case");

        if (resp->contains("anc") && (*resp)["anc"].is_string())
            fprintf(stdout, "  %-6s %s\n", _("Mode"), (*resp)["anc"].get<std::string>().c_str());

        if (resp->contains("ear") && (*resp)["ear"].is_object()) {
            const std::string primary = (*resp)["ear"].value("primary", "unknown");
            const std::string secondary = (*resp)["ear"].value("secondary", "unknown");
            if (primary != "unknown" || secondary != "unknown")
                fprintf(stdout, "  %-6s %s, %s\n", _("Worn"), primary.c_str(), secondary.c_str());
        }

        const std::string reason = resp->value("reason", "");
        if (!reason.empty())
            fprintf(stdout, "  %s\n", reason.c_str());

        if (!status->value("apple_device_id", false))
            fprintf(stdout,
                    "  %s\n",
                    _("This computer does not present itself as Apple hardware, so a call hands the buds over by "
                      "disconnecting them. See DeviceID in /etc/bluetooth/main.conf."));
        return 0;
    }

    // The daemon redacts; this only formats. Anything printed here is already safe
    // to paste into an issue.
    int print_bt_diagnostics(Client& client, const Args&) {
        auto resp = request(
            client, {{"command", "bt_diagnostics"}}, _("Could not read Bluetooth diagnostics from the daemon.\n"));
        if (!resp)
            return 1;

        fprintf(stdout, "%s\n", resp->dump(2).c_str());
        return 0;
    }

    int print_bt_threads(Client& client, const Args&) {
        auto resp =
            request(client, {{"command", "bt_list_threads"}}, _("Could not read conversations from the daemon.\n"));
        if (!resp)
            return 1;

        const auto& threads = (*resp)["threads"];
        if (threads.empty()) {
            fprintf(stdout, _("No conversations yet. Check 'tether --bt-connection'.\n"));
            return 0;
        }

        for (const auto& t : threads) {
            const int unread = t.value("unread", 0);
            std::string preview = t.value("preview", "");
            if (preview.size() > 48)
                preview = preview.substr(0, 45) + "...";
            for (char& c : preview)
                if (c == '\n' || c == '\r')
                    c = ' ';

            const std::string unread_note =
                unread > 0 ? "  " + tr_format(P_("({} unread)", "({} unread)", unread), unread) : "";
            fprintf(stdout,
                    "  %-24s %-18s %s%s\n",
                    t.value("name", "").c_str(),
                    format_time(t.value("timestamp", (int64_t)0)).c_str(),
                    preview.c_str(),
                    unread_note.c_str());
            fprintf(stdout, "      %s\n", t.value("thread", "").c_str());
        }
        return 0;
    }

    int print_bt_contacts(Client& client, const Args& args) {
        const std::string& query = args.value;
        auto resp = request(client,
                            {{"command", "bt_list_contacts"}, {"query", query}},
                            _("Could not read contacts from the daemon.\n"));
        if (!resp)
            return 1;

        const auto& contacts = (*resp)["contacts"];
        if (contacts.empty()) {
            if (query.empty())
                fprintf(stdout, _("No contacts yet. Check 'tether --bt-connection'.\n"));
            else
                fprintf(stdout, _("No contacts match %s\n"), query.c_str());
            return 0;
        }

        // Name then addresses, one address per line
        for (const auto& c : contacts) {
            // A vCard with addresses but no FN would start its block with a blank line
            const std::string name = c.value("name", "");
            if (!name.empty())
                fprintf(stdout, "  %s\n", name.c_str());
            for (const auto& address : c["addresses"])
                fprintf(stdout, "      %s\n", address.get<std::string>().c_str());
        }
        return 0;
    }

    int print_bt_messages(Client& client, const Args& args) {
        const std::string& thread = args.value;
        if (thread.empty()) {
            debug::log(ERR, _("A thread key is required, e.g. --bt-messages tel:+15551234567\n"));
            return 1;
        }

        auto resp = request(client,
                            {{"command", "bt_list_messages"}, {"thread", thread}},
                            _("Could not read messages from the daemon.\n"));
        if (!resp)
            return 1;

        const auto& messages = (*resp)["messages"];
        if (messages.empty()) {
            fprintf(stdout, _("No messages in %s\n"), thread.c_str());
            return 0;
        }

        for (const auto& m : messages) {
            fprintf(stdout,
                    "%s  %-8s %s%s\n",
                    format_time(m.value("timestamp", (int64_t)0)).c_str(),
                    m.value("outgoing", false) ? _("me") : _("them"),
                    m.value("body", "").c_str(),
                    m.value("read", true) ? "" : "  *");
        }
        return 0;
    }

    int print_bt_notifications(Client& client, const Args&) {
        auto resp = request(
            client, {{"command", "bt_list_notifications"}}, _("Could not read notifications from the daemon.\n"));
        if (!resp)
            return 1;

        const auto& notifications = (*resp)["notifications"];
        if (notifications.empty()) {
            fprintf(stdout, _("No notifications yet. Check 'tether --bt-connection'.\n"));
            return 0;
        }

        for (const auto& n : notifications) {
            const std::string app = n.value("app_name", n.value("app_id", ""));
            const std::string title = n.value("title", "");
            const std::string subtitle = n.value("subtitle", "");
            const std::string body = n.value("body", "");
            fprintf(stdout,
                    "%s  %s%s%s\n",
                    format_time(n.value("timestamp", static_cast<int64_t>(0))).c_str(),
                    app.c_str(),
                    title.empty() ? "" : "  -  ",
                    title.c_str());
            for (const std::string& line : {subtitle, body}) {
                if (!line.empty())
                    fprintf(stdout, "    %s\n", line.c_str());
            }
        }
        return 0;
    }

    int print_bt_calls(Client& client, const Args&) {
        auto resp = request(client, {{"command", "bt_list_calls"}}, _("Could not read calls from the daemon.\n"));
        if (!resp)
            return 1;

        const auto& calls = (*resp)["calls"];
        if (calls.empty()) {
            fprintf(stdout, _("No calls. Check 'tether --bt-connection'.\n"));
            return 0;
        }

        for (const auto& call : calls) {
            const std::string number = call.value("number", "");
            const std::string name = call.value("name", "");
            fprintf(stdout,
                    "%-12s %-24s %s\n",
                    call.value("state", "").c_str(),
                    (number.empty() ? _("withheld") : number.c_str()),
                    name.c_str());
            fprintf(stdout, "  %s\n", call.value("path", "").c_str());
        }
        return 0;
    }

    int set_bt_toggle(Client& client, const Args& args) {
        if (args.value != "on" && args.value != "off") {
            debug::log(ERR, _("Expected on or off, e.g. {} on\n"), args.flag);
            return 1;
        }
        const auto* toggle = std::ranges::find_if(kToggles, [&](const Toggle& t) { return args.flag == t.flag; });
        const bool on = args.value == "on";
        if (!send_command(client, {{"command", toggle->command}, {"enabled", on}}))
            return 1;

        const std::string text = _(on ? toggle->on : toggle->off);
        fprintf(stdout, "%s%s", text.c_str(), text.ends_with('\n') ? "" : "\n");
        return 0;
    }

    int set_bt_contacts_sort(Client& client, const Args& args) {
        if (args.value != "first" && args.value != "last") {
            debug::log(ERR, _("Expected first or last, e.g. --bt-contacts-sort last\n"));
            return 1;
        }
        const bool by_last = args.value == "last";
        if (!send_command(client, {{"command", "bt_set_contacts_by_last_name"}, {"enabled", by_last}}))
            return 1;
        fprintf(stdout, "%s\n", by_last ? _("Contacts sorted by last name.") : _("Contacts sorted by first name."));
        return 0;
    }

    int set_bt_airpods_mode(Client& client, const Args& args) {
        auto resp =
            request(client, {{"command", "bt_airpods_mode"}, {"mode", args.value}}, _("Could not reach the daemon.\n"));
        if (!resp)
            return 1;
        if (resp->value("success", false)) {
            fprintf(stdout, _("Listening mode set to %s.\n"), args.value.c_str());
            return 0;
        }
        debug::log(ERR, "{}\n", resp->value("message", std::string(_("The listening mode could not be set."))));
        return 1;
    }

    int set_bt_airpods_pause(Client& client, const Args& args) {
        const std::string& mode = args.value;
        if (bluetooth::to_string(bluetooth::pause_mode_from_string(mode)) != mode) {
            debug::log(ERR, _("Use never, one-removed or both-removed.\n"));
            return 1;
        }
        if (!send_command(client, {{"command", "bt_airpods_pause"}, {"mode", mode}}))
            return 1;
        fprintf(stdout, _("Pause on removal set to %s.\n"), mode.c_str());
        return 0;
    }

    // Holds are runtime only: restarting tetherd claims everything again.
    int set_bt_hold(Client& client, const Args& args) {
        const std::string& profile = args.value;
        const bool held = args.flag == "--bt-release";
        if (profile != "map" && profile != "pbap" && profile != "ancs" && profile != "all") {
            debug::log(ERR, _("Use map, pbap, ancs, or all.\n"));
            return 1;
        }
        if (!send_command(client, {{"command", "bt_hold"}, {"profile", profile}, {"held", held}}))
            return 1;
        if (held)
            fprintf(stdout, _("Released %s on this computer.\n"), profile.c_str());
        else
            fprintf(stdout, _("Claiming %s. If another computer holds it, release it there first.\n"), profile.c_str());
        return 0;
    }

    // Matches an app by bundle id or display name, from the muted list when
    // unmuting and from mirrored notifications when muting.
    int set_app_muted(Client& client, const Args& args) {
        const std::string& wanted = args.value;
        const bool muted = args.flag == "--bt-ancs-mute";
        if (wanted.empty()) {
            debug::log(ERR, _("Expected an app, e.g. {} Signal\n"), args.flag);
            return 1;
        }
        const auto resp = request(
            client, {{"command", muted ? "bt_list_notifications" : "bt_status"}}, _("Could not reach the daemon.\n"));
        if (!resp)
            return 1;

        std::string app_id;
        std::string app_name;
        for (const auto& app : resp->value(muted ? "notifications" : "muted_apps", nlohmann::json::array())) {
            const std::string id = app.value("app_id", "");
            const std::string name = app.value("app_name", "");
            if (id == wanted || strcasecmp(name.c_str(), wanted.c_str()) == 0) {
                app_id = id;
                app_name = name;
                break;
            }
        }
        // A bundle id can be muted before the app has sent anything.
        if (app_id.empty() && muted && wanted.find('.') != std::string::npos)
            app_id = wanted;
        if (app_id.empty()) {
            debug::log(
                ERR,
                muted ? _("No mirrored notification from '{}'. Use its bundle id, e.g. org.whispersystems.signal\n")
                      : _("'{}' is not muted.\n"),
                wanted);
            return 1;
        }

        const nlohmann::json command{
            {"command", "bt_mute_app"}, {"app_id", app_id}, {"app_name", app_name}, {"muted", muted}};
        if (!send_command(client, command))
            return 1;
        const std::string label = app_name.empty() ? app_id : app_name;
        fprintf(stdout,
                "%s\n",
                tr_format(muted ? _("Popups from {} muted.") : _("Popups from {} unmuted."), label).c_str());
        return 0;
    }

    int set_bt_retention(Client& client, const Args& args) {
        const std::string& retention = args.value;
        if (retention != "encrypted" && retention != "plaintext" && retention != "none") {
            debug::log(ERR, _("Expected encrypted, plaintext or none, e.g. --bt-retention encrypted\n"));
            return 1;
        }
        if (retention == "none")
            fprintf(stdout, _("Deleting stored messages and contacts.\n"));
        if (!send_command(client, {{"command", "bt_set_retention"}, {"retention", retention}}))
            return 1;
        fprintf(stdout, _("Retention set to %s.\n"), retention.c_str());
        return 0;
    }

    int set_bt_adapter(Client& client, const Args& args) {
        if (args.value.empty()) {
            debug::log(ERR, _("Expected a controller, e.g. --bt-adapter hci1, or --bt-adapter auto\n"));
            return 1;
        }
        const bool automatic = args.value == "auto";

        const auto status =
            request(client, {{"command", "bt_status"}}, _("Could not read Bluetooth status from the daemon.\n"));
        if (!status)
            return 1;

        if (!automatic && !adapter_known(*status, args.value)) {
            debug::log(ERR, _("No Bluetooth controller matches '{}'. Available:\n"), args.value);
            for (const auto& adapter : status->value("adapters", nlohmann::json::array()))
                fprintf(stderr,
                        "  %s  %s  %s\n",
                        adapter_id(adapter.value("path", "")).c_str(),
                        adapter.value("address", "").c_str(),
                        adapter.value("name", "").c_str());
            return 1;
        }

        if (!send_command(client, {{"command", "bt_set_adapter"}, {"adapter", automatic ? "" : args.value}}))
            return 1;
        if (automatic)
            fprintf(stdout, _("Controller selection is automatic: the first powered one.\n"));
        else
            fprintf(stdout, "%s\n", tr_format(_("Using controller {}."), args.value).c_str());
        return 0;
    }

    int bt_phone_audio(Client& client, const Args& args) {
        const std::string& route = args.value;
        if (route.empty())
            return print_phone_audio(client);
        if (route != "here" && route != "phone" && route != "auto") {
            debug::log(ERR, _("Expected here, phone or auto, e.g. --bt-phone-audio here\n"));
            return 1;
        }
        if (!send_command(client, {{"command", "bt_set_phone_audio"}, {"route", route}}))
            return 1;
        fprintf(stdout,
                "%s\n",
                route == "here"    ? _("The iPhone's audio comes to this computer.")
                : route == "phone" ? _("The iPhone's audio goes back to the iPhone.")
                                   : _("Phone audio follows the iPhone and the audio server."));
        return 0;
    }

    int place_call(Client& client, const Args& args) {
        if (args.value.empty()) {
            debug::log(ERR, _("A number is required, e.g. --bt-call +15551234567\n"));
            return 1;
        }
        return run_call_command(client, {{"command", "bt_call_dial"}, {"number", args.value}}, _("Dialing."));
    }

    int answer_call(Client& client, const Args&) {
        return run_call_command(client, {{"command", "bt_call_action"}, {"action", "answer"}}, _("Answering."));
    }

    int hang_up_calls(Client& client, const Args&) {
        return run_call_command(client, {{"command", "bt_call_action"}, {"action", "hangup_all"}}, _("Hanging up."));
    }

    int set_call_audio(Client& client, const Args& args) {
        const bool here = args.value != "off";
        return run_call_command(client,
                                {{"command", "bt_call_action"}, {"action", here ? "audio_here" : "audio_phone"}},
                                here ? _("Call audio comes to this computer.") : _("Call audio stays on the iPhone."));
    }

    int send_bt_message(Client& client, const Args& args) {
        const std::string& thread = args.value;
        const std::string& body = args.second_value;
        if (thread.empty() || body.empty()) {
            debug::log(ERR, _("A conversation and a message are required, e.g. --bt-send tel:+15551234567 \"hi\"\n"));
            return 1;
        }

        // The daemon answers asynchronously once the phone has accepted or refused
        // the message, so the result arrives on the event stream rather than as a
        // reply to the request.
        return run_operation(client,
                             {{"command", "bt_send_message"}, {"thread", thread}, {"body", body}},
                             _("Daemon closed the connection before the message was sent.\n"),
                             [&](const nlohmann::json& event) -> std::optional<int> {
                                 if (event.value("command", "") != "bt_send_result")
                                     return std::nullopt;
                                 if (event.value("success", false)) {
                                     fprintf(stdout, _("Sent to %s\n"), thread.c_str());
                                     return 0;
                                 }
                                 debug::log(ERR, "{}\n", event.value("message", _("The message was not sent.")));
                                 return 1;
                             });
    }

    int pair_bluetooth(Client& client, const Args& args) {
        if (args.value.empty()) {
            debug::log(ERR, _("A Bluetooth address is required, e.g. --bt-pair AA:BB:CC:DD:EE:FF\n"));
            return 1;
        }
        const bool pairing = args.flag == "--bt-pair";
        nlohmann::json command{{"command", pairing ? "bt_pair" : "bt_unpair"}, {"address", args.value}};
        if (pairing && args.explicit_pair)
            command["strategy"] = "explicit-pair";
        return run_bt_transaction(client, command);
    }

    int solicit_ancs(Client& client, const Args&) { return run_bt_transaction(client, {{"command", "bt_solicit"}}); }

} // namespace tether::cli
