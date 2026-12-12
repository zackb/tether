#pragma once

#include <string>
#include <tether/client.hpp>

namespace tether::cli {

    struct Option;

    // What the command line asked for.
    struct Args {
        const Option* action = nullptr; // the last one given
        std::string flag;               // how the action was spelled
        std::string value;
        std::string second_value;

        std::string host; // empty for the local daemon
        int port = 5134;
        int timeout_ms = 3000;
        std::string send_to;
        bool explicit_pair = false;
    };

    // Every command below runs one action and returns the exit code.

    // Clipboard and files
    int get_clipboard(Client& client, const Args& args);
    int set_clipboard(Client& client, const Args& args);
    int share_clipboard(Client& client, const Args& args);
    int send_file(Client& client, const Args& args);

    // The browser's native messaging host, until either side hangs up.
    int run_native_host(Client& client, const Args& args);

    // Daemon state, Wi-Fi pairing and networks
    int print_status(Client& client, const Args& args);
    int print_pending(Client& client, const Args& args);
    int accept_device(Client& client, const Args& args);
    int forget_device(Client& client, const Args& args);
    int request_pairing(Client& client, const Args& args);
    int list_devices(Client& client, const Args& args);
    int discover(Client& client, const Args& args);
    int run_networks(Client& client, const Args& args);

    // Bluetooth
    void warn_if_daemon_is_older(Client& client);
    int print_bt_setup(Client& client, const Args& args);
    int print_bt_status(Client& client, const Args& args);
    int print_bt_devices(Client& client, const Args& args);
    int print_bt_connection(Client& client, const Args& args);
    int print_bt_airpods(Client& client, const Args& args);
    int print_bt_diagnostics(Client& client, const Args& args);
    int print_bt_threads(Client& client, const Args& args);
    int print_bt_contacts(Client& client, const Args& args);
    int print_bt_messages(Client& client, const Args& args);
    int print_bt_notifications(Client& client, const Args& args);
    int print_bt_calls(Client& client, const Args& args);
    int set_bt_toggle(Client& client, const Args& args);
    int set_bt_contacts_sort(Client& client, const Args& args);
    int set_bt_airpods_mode(Client& client, const Args& args);
    int set_bt_airpods_pause(Client& client, const Args& args);
    int set_bt_hold(Client& client, const Args& args);
    int set_app_muted(Client& client, const Args& args);
    int set_bt_retention(Client& client, const Args& args);
    int set_bt_adapter(Client& client, const Args& args);
    int bt_phone_audio(Client& client, const Args& args);
    int place_call(Client& client, const Args& args);
    int answer_call(Client& client, const Args& args);
    int hang_up_calls(Client& client, const Args& args);
    int set_call_audio(Client& client, const Args& args);
    int send_bt_message(Client& client, const Args& args);
    int pair_bluetooth(Client& client, const Args& args);
    int solicit_ancs(Client& client, const Args& args);

    // Installing what a distro package would; these never connect.
    int install_extension_host_manifests(Client& client, const Args& args);
    int install_btclass_unit(Client& client, const Args& args);
    int install_service(Client& client, const Args& args);
    int uninstall_service(Client& client, const Args& args);

} // namespace tether::cli
