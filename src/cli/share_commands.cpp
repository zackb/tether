#include "commands.hpp"
#include "daemon_io.hpp"

#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <strings.h>
#include <system_error>
#include <tether/i18n.hpp>
#include <tether/log.hpp>
#include <unistd.h>

namespace tether::cli {

    namespace {

        // Matches a paired peer by fingerprint or case-insensitive name. It need not be connected: the daemon queues a
        // file for a phone that is asleep.
        std::optional<std::string> resolve_send_target(Client& client, const std::string& wanted) {
            const auto snap = state_snapshot(client);
            if (!snap)
                return std::nullopt;

            std::set<std::string> matches;
            for (const auto& c : snap->value("paired_devices", nlohmann::json::array())) {
                const std::string print = c.value("fingerprint", "");
                if (print.empty())
                    continue;
                if (print == wanted || strcasecmp(c.value("device_name", "").c_str(), wanted.c_str()) == 0)
                    matches.insert(print);
            }

            if (matches.size() == 1)
                return *matches.begin();
            if (matches.empty())
                debug::log(ERR, _("No paired device named {}. Run 'tether status' to see them.\n"), wanted);
            else
                debug::log(ERR, _("More than one device is named {}; pass its fingerprint instead.\n"), wanted);
            return std::nullopt;
        }

        // Send the file path to the daemon via send_file. Queues the file and wakes the phone if needed.
        int send_file_via_daemon(Client& client, const std::string& path, const std::string& target) {
            std::error_code ec;
            if (path.empty() || !std::filesystem::is_regular_file(path, ec)) {
                debug::log(ERR, _("Transfer Failed: {}"), "Invalid or missing file path.\n");
                return 1;
            }
            const std::string absolute = std::filesystem::absolute(path, ec).string();
            const std::string operation_id = "send_file-" + std::to_string(getpid());

            nlohmann::json command{{"command", "send_file"}, {"path", absolute}, {"operation_id", operation_id}};
            if (!target.empty())
                command["target"] = target;

            return run_operation(client,
                                 command,
                                 _("Daemon closed the connection before the file was sent.\n"),
                                 [&](const nlohmann::json& event) -> std::optional<int> {
                                     if (event.value("command", "") != "file_send_complete" ||
                                         event.value("operation_id", "") != operation_id)
                                         return std::nullopt;
                                     const bool sent = event.value("success", false);
                                     debug::log(sent ? INFO : ERR, "{}\n", event.value("message", ""));
                                     return sent ? 0 : 1;
                                 });
        }

    } // namespace

    int get_clipboard(Client& client, const Args&) {
        std::string err;
        const std::string clip = client.get_clipboard(err);
        if (!err.empty()) {
            debug::log(ERR, "{}", err);
            return 1;
        }
        debug::log(INFO, "{}", clip);
        return 0;
    }

    int set_clipboard(Client& client, const Args& args) {
        std::string err;
        if (!client.set_clipboard(args.value, err)) {
            debug::log(ERR, "{}", err);
            return 1;
        }
        return 0;
    }

    int share_clipboard(Client& client, const Args&) {
        // clipboard_send is local-socket only
        if (client.send_and_wait("{\"command\":\"clipboard_send\"}\n").empty()) {
            debug::log(ERR, _("Could not reach the daemon.\n"));
            return 1;
        }
        return 0;
    }

    int send_file(Client& client, const Args& args) {
        std::string target;
        if (!args.send_to.empty()) {
            const auto fingerprint = resolve_send_target(client, args.send_to);
            if (!fingerprint)
                return 1;
            target = *fingerprint;
        }

        debug::log(INFO, "Sending {}...", args.value);
        // --host streams the bytes
        if (args.host.empty())
            return send_file_via_daemon(client, args.value, target);

        std::string err;
        if (!client.send_file(args.value, err, target)) {
            debug::log(ERR, _("Transfer Failed: {}"), err);
            return 1;
        }
        debug::log(INFO, "File transfer delivered.\n");
        return 0;
    }

} // namespace tether::cli
