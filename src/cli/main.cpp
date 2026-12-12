#include "options.hpp"
#include "verbs.hpp"

#include <iostream>
#include <string>
#include <string_view>
#include <tether/client.hpp>
#include <tether/i18n.hpp>
#include <tether/log.hpp>

using namespace tether::cli;

static std::string read_stdin() {
    std::string text;
    for (std::string line; std::getline(std::cin, line);)
        text += line + "\n";
    if (text.ends_with('\n'))
        text.pop_back();
    return text;
}

static bool connect(tether::Client& client, const Args& args) {
    if (client.connect(args.host, args.port))
        return true;

    // status and pending are what someone runs to find out whether the daemon is up
    const bool asks_if_up = args.action->run == print_status || args.action->run == print_pending;
    if (!asks_if_up)
        debug::log(
            ERR,
            _("Explicit framework connection locally rejected! Did you target explicitly invalid TLS or is daemon "
              "broken?\n"));
    else if (args.host.empty())
        debug::log(ERR,
                   _("The daemon is not running, and could not be started. Check the log in "
                     "$XDG_STATE_HOME/tether, or start it with 'systemctl --user start "
                     "tetherd.service'.\n"));
    else
        debug::log(ERR, _("No daemon answered at {}:{}.\n"), args.host, args.port);
    return false;
}

int main(int argc, char* argv[]) {
    tether::init_locale();

    // Subcommands are rewritten into flags, so there is one parser.
    const auto words = expand_verbs({argv, argv + argc});
    if (words.size() < 2) {
        print_help();
        return 0;
    }

    Args args;
    if (const auto exit_code = parse_args(words, args))
        return *exit_code;

    const Option& action = *args.action;
    tether::Client client;
    if (action.daemon == Daemon::Needed) {
        if (action.takes == Takes::ValueOrStdin && args.value.empty())
            args.value = read_stdin();
        if (!connect(client, args))
            return 1;
        // The Bluetooth commands are what we're checking for version conflicts
        if (std::string_view(action.flags).starts_with("--bt-"))
            warn_if_daemon_is_older(client);
    }
    return action.run(client, args);
}
