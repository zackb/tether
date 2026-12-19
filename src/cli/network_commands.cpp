#include "commands.hpp"
#include "daemon_io.hpp"
#include "output.hpp"

#include <cstdio>
#include <string>
#include <tether/core.hpp>
#include <tether/crypto.hpp>
#include <tether/discovery.hpp>
#include <tether/i18n.hpp>
#include <tether/log.hpp>
#include <vector>

namespace tether::cli {

    namespace {

        // Where Tether shows itself, from the state snapshot.
        std::string lan_summary(const nlohmann::json& snap) {
            const std::string scope = snap.value("lan_scope", "trusted");
            if (scope == "off")
                return _("Off, Bluetooth only");
            if (scope == "all")
                return _("shown on every network");
            std::string shown;
            std::string hidden;
            for (const auto& net : snap.value("lan_networks", nlohmann::json::array())) {
                std::string& list = net.value("trusted", false) ? shown : hidden;
                list += (list.empty() ? "" : ", ") + net.value("name", std::string{});
            }
            if (!shown.empty())
                return tr_format(_("shown on {}"), shown);
            if (!hidden.empty())
                return tr_format(_("hidden on {} (tether --trust-network)"), hidden);
            return _("no network");
        }

    } // namespace

    int print_status(Client& client, const Args&) {
        const auto snap = state_snapshot(client);
        if (!snap)
            return 1;

        // Defaults rather than lookups: a daemon that predates a field should
        // still give a readable status.
        const auto paired = snap->value("paired_devices", nlohmann::json::array());
        const auto pending = snap->value("pending_pairs", nlohmann::json::array());
        const auto clients = snap->value("connected_clients", nlohmann::json::array());

        const bool lan_off = snap->value("lan_scope", "trusted") == "off";
        std::vector<Field> fields;
        fields.emplace_back(_("Version"), get_version());
        fields.emplace_back(_("Daemon"), _("running"));
        fields.emplace_back(_("Clipboard"),
                            lan_off ? _("Off, Bluetooth only")
                            : snap->value("clipboard_available", false)
                                ? _("syncing")
                                : _("off, no Wayland data-control or X11 session"));
        fields.emplace_back(_("mDNS"),
                            lan_off                                ? _("Off, Bluetooth only")
                            : snap->value("mdns_available", false) ? _("advertising")
                                                                   : _("unavailable"));
        fields.emplace_back(_("Networks"), lan_summary(*snap));
        if (!lan_off)
            fields.emplace_back(_("Firewall"),
                                snap->value("firewall_active", false) ? _("active, inbound 5134/tcp must be allowed")
                                                                      : _("none detected"));
        fields.emplace_back(_("Paired devices"), std::to_string(paired.size()));
        fields.emplace_back(_("Pending requests"), std::to_string(pending.size()));
        fields.emplace_back(_("Connected now"), std::to_string(clients.size()));
        print_fields(fields);

        for (const auto& c : clients) {
            fprintf(stdout,
                    "\n  %s  %s  %s\n",
                    c.value("device_name", "?").c_str(),
                    c.value("address", "?").c_str(),
                    c.value("paired", false) ? _("paired") : _("unpaired"));
        }

        const auto files = snap->value("recent_received_files", nlohmann::json::array());
        if (!files.empty()) {
            fprintf(stdout, "\n%s\n", _("Recently received:"));
            for (const auto& f : files)
                fprintf(stdout, "  %s\n", f.value("path", "").c_str());
        }

        // The count is already a field above, so this only says what to do about it.
        if (!pending.empty())
            fprintf(stdout, _("\nRun 'tether --pending' to see what is waiting to be accepted.\n"));

        return 0;
    }

    // The headless half of pairing: with no GTK app to show the prompt, this is how
    // a request is seen before 'tether --accept' takes it.
    int print_pending(Client& client, const Args&) {
        const auto snap = state_snapshot(client);
        if (!snap)
            return 1;

        const auto pending = snap->value("pending_pairs", nlohmann::json::array());
        if (pending.empty()) {
            fprintf(stdout, _("No pairing requests are waiting.\n"));
            return 0;
        }

        for (const auto& item : pending)
            fprintf(
                stdout, "  %-20s  %s\n", item.value("device_name", "?").c_str(), item.value("fingerprint", "").c_str());

        fprintf(stdout, _("\nAccept one with: tether --accept <fingerprint>\n"));
        return 0;
    }

    int accept_device(Client& client, const Args& args) {
        if (args.value.empty() || !client.accept_device(args.value)) {
            debug::log(ERR, _("Could not reach the daemon.\n"));
            return 1;
        }
        debug::log(INFO, "Successfully paired device: {}", args.value);
        return 0;
    }

    int forget_device(Client& client, const Args& args) {
        if (args.value.empty()) {
            debug::log(ERR, _("--forget expects a fingerprint.\n"));
            return 1;
        }
        if (!client.forget_device(args.value)) {
            debug::log(ERR, _("No paired device with that fingerprint.\n"));
            return 1;
        }
        debug::log(INFO, "Forgot device: {}", args.value);
        return 0;
    }

    int request_pairing(Client& client, const Args&) {
        std::string err;
        const std::string resp = client.pair(local_hostname(), err);
        if (!err.empty()) {
            debug::log(ERR, "{}", err);
            return 1;
        }
        debug::log(INFO, "Pairing response: {}", resp);
        return 0;
    }

    int list_devices(Client& client, const Args&) {
        debug::log(INFO, "{}", client.list_devices());
        return 0;
    }

    int discover(Client&, const Args& args) {
        debug::log(INFO, "Scanning for tetherd instances on the local network...\n\n");

        Crypto::instance().init();

        Discovery discovery;
        auto hosts = discovery.discover(args.timeout_ms);
        auto devices = group_discovered_hosts(hosts, Crypto::instance().get_my_fingerprint());

        if (devices.empty()) {
            debug::log(INFO, _("  No tetherd instances found.\n"));
        } else {
            for (const auto& dev : devices) {
                std::string status = _("[new]");
                if (!dev.fingerprint.empty() && Crypto::instance().is_host_known(dev.fingerprint)) {
                    status = _("[known]");
                }
                fprintf(stdout, "  %-20s  %s\n", dev.name.c_str(), status.c_str());
                for (const auto& addr : dev.addresses) {
                    fprintf(stdout, "    %s:%d\n", addr.address.c_str(), addr.port);
                }
                fprintf(stdout, "\n");
            }
        }

        fprintf(stdout,
                P_("Found %zu device in %.1fs\n", "Found %zu devices in %.1fs\n", devices.size()),
                devices.size(),
                args.timeout_ms / 1000.0);
        return 0;
    }

    // --networks, --trust-network, --untrust-network and --lan-scope.
    int run_networks(Client& client, const Args& args) {
        auto status = request(client, {{"command", "bt_status"}}, _("Could not read status from the daemon.\n"));
        if (!status)
            return 1;
        const auto networks = status->value("lan_networks", nlohmann::json::array());

        const std::string scope = status->value("lan_scope", "trusted");

        if (args.flag == "--networks") {
            fprintf(stdout,
                    "%s\n",
                    scope == "off"   ? _("Wi-Fi is off. Tether uses Bluetooth only.")
                    : scope == "all" ? _("Tether shows on every network.")
                                     : _("Tether shows on trusted networks only."));
            for (const auto& net : networks)
                fprintf(stdout,
                        "  %s  %s (%s)  %s\n",
                        net.value("trusted", false) ? _("shown ") : _("hidden"),
                        net.value("name", "").c_str(),
                        net.value("interface", "").c_str(),
                        net.value("key", "").c_str());
            return 0;
        }

        std::string key = args.value;
        nlohmann::json command;
        if (args.flag == "--lan-scope") {
            if (key != "trusted" && key != "all" && key != "off") {
                debug::log(ERR, _("Expected trusted, all or off, e.g. --lan-scope trusted\n"));
                return 1;
            }
            command = {{"command", "set_lan_scope"}, {"scope", key}};
        } else {
            const bool trust = args.flag == "--trust-network";
            if (trust && scope == "off") {
                debug::log(ERR, _("Wi-Fi is off. Turn it on first: tether --lan-scope trusted\n"));
                return 1;
            }
            if (key.empty()) {
                // The one current network in the other state, if there is exactly one.
                std::vector<std::string> candidates;
                for (const auto& net : networks)
                    if (net.value("trusted", false) != trust)
                        candidates.push_back(net.value("key", ""));
                if (candidates.size() != 1) {
                    debug::log(ERR,
                               candidates.empty() ? _("No network to change.\n")
                                                  : _("More than one network; pass a key from --networks.\n"));
                    return 1;
                }
                key = candidates.front();
            }
            command = {{"command", trust ? "trust_network" : "untrust_network"}, {"key", key}};
        }

        if (!send_command(client, command))
            return 1;
        fprintf(stdout, "%s\n", _("Done."));
        return 0;
    }

} // namespace tether::cli
