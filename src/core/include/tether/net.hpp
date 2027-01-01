#pragma once

#include "tether/event_loop.hpp"
#include <filesystem>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <openssl/ssl.h>
#include <set>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace tether {

    // Check if tetherd is already running. Exits if another instance holds the lock.
    void ensure_single_instance();
    std::string get_runtime_dir();
    // $XDG_STATE_HOME/tether (or ~/.local/state/tether), created if absent.
    std::string get_state_dir();

    class TcpServer;
    class UnixServer;
    struct DiscoveredDevice;
    enum class Reply;

    // Simple registry for active clients to support broadcasting
    void register_client_fd(int fd);
    void register_client_ssl(int fd, SSL* ssl, const std::string& fingerprint);
    void unregister_client_fd(int fd);
    void broadcast_message(const std::string& msg, int exclude_fd = -1);
    void register_local_subscriber(int fd);
    void unregister_local_subscriber(int fd);
    // Invalid UTF-8 in the event is replaced: events carry names set by other devices.
    void broadcast_local_event(const nlohmann::json& event, int exclude_fd = -1);
    // Text converts to json implicitly and would go out as a JSON string, which clients ignore.
    void broadcast_local_event(const std::string& event, int exclude_fd = -1) = delete;
    void broadcast_local_event(const char* event, int exclude_fd = -1) = delete;

    // Sends an iPhone message over MAP on a worker thread and broadcasts the
    // result (and the sent message, on success) to local subscribers.
    // on_done, if set, runs on that worker thread afterwards.
    void send_bt_message_async(const std::string& thread,
                               const std::string& body,
                               const std::string& operation_id = {},
                               std::function<void(bool sent, const std::string& error)> on_done = {});

    // The mDNS peers the daemon currently knows of.
    void set_discovered_devices(const nlohmann::json& devices);
    // Records them and tells local subscribers with a discovery_result event.
    void publish_discovered_devices(const std::vector<DiscoveredDevice>& discovered);

    // Normalizes stored pairing requests to {fingerprint: {name, ts}} and drops
    // the ones older than the TTL.
    nlohmann::json prune_pending_pairs(const nlohmann::json& raw, int64_t now);

    // Store an OTP and push it to local subscribers (browser extension, GTK).
    // sender_domain is the registrable domain of the email sender, "" when the
    // code did not come from email.
    void otp_publish(const std::string& code, const std::string& sender_domain = "", int exclude_fd = -1);
    void record_received_file(const std::filesystem::path& path, size_t bytes_written);
    size_t broadcast_tcp_message(const std::string& msg, int exclude_fd = -1);
    // Writes to the trusted peer with this fingerprint; 0 when it is not connected.
    size_t send_tcp_message_to(const std::string& fingerprint, const std::string& msg);

    inline constexpr size_t CLIPBOARD_IMAGE_MAX_BYTES = 32u * 1024 * 1024;

    // A clipboard PNG as file_start/file_chunk/file_end messages tagged with
    // "clipboard": kind ("updated" or "content"). Empty when the image is too large.
    std::vector<std::string> clipboard_image_messages(const std::string& png, const std::string& kind);

    // Sends a clipboard PNG as "updated" to every session that announced
    // clipboard_image in its hello. Older clients would save it as a file.
    void broadcast_clipboard_image(const std::string& png, int exclude_fd = -1);
    bool session_accepts_clipboard_images(int fd);

    // Reassembles one clipboard image a peer sends as a file transfer.
    // A new start replaces any transfer in progress.
    class ClipboardImageReceiver {
    public:
        // `relay` is whether the finished image should go on to the other peers.
        bool start(const std::string& transfer_id, size_t size, bool relay = true);
        // False when the chunk is not part of this transfer.
        bool chunk(const std::string& transfer_id, const std::string& b64_data);
        // The PNG once every byte arrived, else empty.
        std::string finish(const std::string& transfer_id);
        bool relay() const { return relay_; }

    private:
        std::string id_;
        bool relay_ = true;
        size_t expected_ = 0;
        std::string data_;
    };

    // Versioned control-protocol features. Clients use this to hide unsupported
    // controls instead of guessing from the daemon version.
    nlohmann::json build_protocol_info();

    // Bluetooth state, read from the BluezMonitor snapshot.
    nlohmann::json build_bt_status();
    // Pushes the current bt_status to local subscribers.
    void publish_bt_status();
    // Whether a pairing or a device scan is running.
    bool bt_adapter_busy();
    nlohmann::json build_bt_devices();
    nlohmann::json build_bt_airpods();

    // How many contacts a bt_list_contacts answers with when the caller does not say.
    inline constexpr size_t BT_CONTACTS_DEFAULT_LIMIT = 100;
    nlohmann::json build_bt_contacts(const std::string& query, size_t limit = BT_CONTACTS_DEFAULT_LIMIT);

    // Whether mDNS is usable (avahi-daemon is running). False until the
    // Avahi client reports otherwise. Setting it pushes an "mdns_status" event
    // to local subscribers.
    // Whether the daemon shows desktop popups at all. Off silences every one:
    // mirrored iPhone alerts, incoming messages, and arriving files.
    void set_desktop_popups_enabled(bool enabled);
    bool desktop_popups_enabled();

    // Whether phone popups include the message text. Off keeps only the sender.
    void set_popup_previews_enabled(bool enabled);
    bool popup_previews_enabled();

    // Whether dismissing a mirrored popup clears the notification on the iPhone.
    void set_dismiss_clears_phone(bool enabled);
    bool dismiss_clears_phone();

    // Whether reading a message here marks it read on the iPhone.
    void set_mark_read_on_phone(bool enabled);
    bool mark_read_on_phone();

    // Adds or removes an iPhone app from the popup mute list and pushes bt_status.
    void set_app_muted(const std::string& app_id, const std::string& app_name, bool muted);

    // Applies set_lan_scope, trust_network, untrust_network or decline_network and pushes bt_status.
    void update_lan_trust(const nlohmann::json& command);

    // Whether a local copy is pushed to paired devices. Off shares only on clipboard_send.
    void set_clipboard_auto_share(bool enabled);
    bool clipboard_auto_share();

    // The Bluetooth doorbell that wakes a suspended phone (bluetooth::LanInfoService). `ring` takes a kind
    // (bluetooth::RING_CLIPBOARD or RING_FILE) and, for files, the target fingerprint. Empty handlers unset it.
    void set_doorbell(std::function<void(const std::string& kind, const std::string& to)> ring,
                      std::function<bool()> subscribed);
    void ring_doorbell(const std::string& kind, const std::string& to = "");
    // Whether a phone is listening on the doorbell, so a file for an absent phone can wait for it.
    bool doorbell_subscribed();

    void set_mdns_available(bool available);
    bool mdns_available();
    nlohmann::json build_mdns_status();

    // Whether a host firewall is running.
    bool ufw_enabled(std::string_view ufw_conf);
    bool firewall_active();

    // Whether this node should dial a peer it just saw over mDNS.
    bool should_dial_peer(const std::string& my_fingerprint, const std::string& peer_fingerprint, bool peer_is_known);

    class UnixServer {
    public:
        UnixServer(EpollEventLoop& loop, TcpServer& tcp_server);
        ~UnixServer();

        bool start();
        void stop();

    private:
        void handle_accept(int fd);
        void handle_client(int client_fd);
        void drop_client(int client_fd);

        EpollEventLoop& loop_;
        TcpServer& tcp_server_;
        int server_fd_ = -1;
        std::string socket_path_;
        std::map<int, std::string> client_buffers_;
    };

    class TcpServer {
    public:
        // bind_port = 0 binds to any available port
        TcpServer(EpollEventLoop& loop, int bind_port = 5134);
        ~TcpServer();

        bool start();
        void stop();

        // Trusts a fingerprint and promotes every matching live TLS session.
        // Returns true when at least one connected client was promoted.
        bool accept_device(const std::string& fingerprint, const std::string& fallback_name = "Paired Device");

        // Dial a peer and add the session into this server's client tables
        bool connect_peer(const std::string& host,
                          int port,
                          const std::string& peer_name = "",
                          const std::string& expected_fingerprint = "");

        // Drops a pairing: unpins the fingerprint and closes any live session with it.
        // Returns true when the fingerprint was pinned.
        bool forget_device(const std::string& fingerprint);

        // Invoked when the set of trusted peers gains a member with no live session.
        void set_peers_changed_callback(std::function<void()> callback);

        // Receives a paired session that sent camera_start. The handler owns fd and ssl;
        // leftover holds bytes already read past the start line.
        using CameraHandler = std::function<void(
            int fd, SSL* ssl, const nlohmann::json& start, std::string leftover, const std::string& device_name)>;
        // Also advertises the camera feature in hello.
        void set_camera_handler(CameraHandler handler);

    private:
        // A TLS connection. Who is on the other end is in the daemon's table of connected clients.
        struct Session {
            SSL* ssl = nullptr;
            bool initiated = false; // we dialled
            bool handshake_complete = false;
            std::string buffer;
            ClipboardImageReceiver clipboard_image;
        };

        // A running tether-dialog.
        struct PendingPairDialog {
            pid_t pid;
            int client_fd;
            std::string fingerprint;
            std::string device_name;
            // The device was accepted elsewhere and the dialog killed, so its
            // non-zero exit is not a refusal.
            bool superseded = false;
        };

        void handle_accept(int fd);
        void add_session(int fd, SSL* ssl, bool initiated);
        void handle_client(int client_fd);
        void adopt_peer(int fd,
                        const std::string& host,
                        const std::string& peer_name,
                        const std::string& expected_fingerprint);

        // Both return false when the session is not ready to read from: still
        // handshaking, or dropped.
        bool drive_handshake(int client_fd, Session& session);
        bool greet_peer(int client_fd, const Session& session);

        // One message. `consumed` is how much of the session's buffer it and everything before it took.
        Reply handle_message(int client_fd, Session& session, nlohmann::json& message, size_t consumed);
        // The peer's answer to a pair_request of ours.
        Reply handle_pairing_verdict(int client_fd, const Session& session, const nlohmann::json& message);
        // From a peer we do not trust yet, which may only ask to pair.
        Reply handle_unpaired(int client_fd, const Session& session, nlohmann::json& message);
        Reply handle_hello(int client_fd, const Session& session, const nlohmann::json& message);
        Reply start_camera(int client_fd, const Session& session, const nlohmann::json& message, size_t consumed);

        void spawn_pair_dialog(int client_fd, const std::string& fingerprint, const std::string& device_name);
        void on_pair_dialog_exit(int read_fd);
        void reject_pairing(const PendingPairDialog& dialog);
        // Marks a session trusted and wires it into the broadcast registry.
        void promote_session(int client_fd, const std::string& fingerprint, const std::string& device_name);
        void announce_disconnect(int client_fd);
        // Frees the SSL session, forgets every per-client table, and closes the fd.
        void drop_client(int fd);
        // Forgets every per-client table and stops polling fd, leaving fd and SSL open.
        void detach_client(int fd);

        EpollEventLoop& loop_;
        int server_fd_ = -1;
        int bind_port_;
        std::map<int, Session> sessions_;

        std::set<std::string> dialing_;

        std::function<void()> peers_changed_;
        CameraHandler camera_handler_;

        // keyed by the pipe read-fd we monitor in epoll
        std::map<int, PendingPairDialog> pending_dialogs_;
    };

} // namespace tether
