#pragma once

// What the pieces of the daemon's network layer share with each other.

#include "tether/bluetooth/config.hpp"
#include "tether/otp.hpp"
#include "tether/outbox.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <openssl/ssl.h>
#include <optional>
#include <string>
#include <vector>

namespace tether {

    // What a command handler did about its sender.
    enum class Reply {
        Ok,     // nothing yet, so the caller answers "OK"
        Sent,   // answered already, or never answers
        Closed, // the session is gone; touch nothing of it
    };

    class TcpServer;

    // Runs one line from a local client. Throws on malformed JSON or a value of the wrong type.
    Reply run_unix_command(int client_fd, const std::string& line, TcpServer& tcp_server);

    // --- Sessions and framed writes (net.cpp) ---

    struct ConnectedClientSnapshot {
        std::string address;
        std::string fingerprint;
        std::string device_name;
        bool paired = false;
        // "phone", "tablet" or "computer"
        std::string device = "computer";
    };

    // Every TLS peer, trusted or not. Event loop thread only.
    extern std::map<int, ConnectedClientSnapshot> connected_remote_clients;

    // Generous against the ~683 KB base64 payloads file transfers push through,
    // and far short of what an unframed stream would cost.
    inline constexpr size_t MAX_CLIENT_BUFFER_BYTES = 16u * 1024 * 1024;

    // Both write all of packet, or give up on a peer that has stopped reading.
    void write_ssl_packet(SSL* ssl, const std::string& packet);
    void write_plain_packet(int fd, const std::string& packet);

    // Whether a trusted session is open with this peer, or with any peer when `fingerprint` is empty.
    bool peer_connected(const std::string& fingerprint);
    void set_session_clipboard_images(int fd);
    std::string lookup_known_host_name(const std::string& fingerprint);

    std::string otp_from_json(const nlohmann::json& value);
    nlohmann::json make_otp_event(const Otp& otp);

    // --- Replies and events (status.cpp) ---

    nlohmann::json build_bt_connection_status();
    nlohmann::json build_bt_threads();
    nlohmann::json build_bt_messages(const std::string& thread_key);
    nlohmann::json build_local_state_snapshot();
    // Pushes the current bt_status to local subscribers.
    void publish_bt_status();

    // --- Settings (settings.cpp) ---

    // Loads the saved config, applies `change`, saves it and returns the result.
    bluetooth::Config update_config(const std::function<void(bluetooth::Config&)>& change);

    // --- Wi-Fi pairing requests nobody has answered (pending_pairs.cpp) ---

    nlohmann::json load_pending_pairs();
    void save_pending_pairs(const nlohmann::json& pending);
    std::string pending_pair_name(const nlohmann::json& pending, const std::string& fingerprint);
    void erase_pending_pair(const std::string& fingerprint);

    // --- Files waiting for a phone to wake (outbox_delivery.cpp) ---

    // Sends a file, or queues it and wakes the phone when it is away. The result is a file_send_complete event.
    void send_file_to_phone(const std::string& path, const std::string& operation_id, const std::string& target);
    // Removes and returns what is queued for this phone.
    std::vector<Outbox::Entry> take_waiting_files(const std::string& fingerprint);
    // Sends what waited for `fingerprint`, now that it said hello. A file the session drops in the middle of goes
    // back in the queue with everything after it, for the next wake.
    void flush_outbox(const std::string& fingerprint, std::vector<Outbox::Entry> entries);

    // --- Bluetooth work that blocks, so callers run it on a thread (bt_operations.cpp) ---

    void set_operation_id(nlohmann::json& event, const std::string& operation_id);
    void run_bt_scan();
    void run_bt_pair(const std::string& address,
                     std::optional<bluetooth::AuthStrategy> strategy,
                     const std::string& operation_id);
    // The user's answer to a bt_pair_confirm_request. Ignored when it is for another operation.
    void answer_bt_pair_confirm(const std::string& operation_id, bool accept);
    void run_bt_unpair(const std::string& address, const std::string& operation_id);
    void run_bt_solicit();
    void run_bt_airpods_connect(const std::string& address, bool connect);
    void restart_supervision(bluetooth::Config config);

} // namespace tether
