#include "net_internal.hpp"
#include "tether/bluetooth/pairing.hpp"
#include "tether/core.hpp"
#include "tether/crypto.hpp"
#include "tether/file_transfer.hpp"
#include "tether/log.hpp"
#include "tether/net.hpp"
#include "tether/net_trust.hpp"
#include "tether/wayland.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <gio/gio.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <tether/i18n.hpp>
#include <thread>
#include <unistd.h>
#include <vector>

namespace tether {

    static void send_json(SSL* ssl, const nlohmann::json& message) {
        write_ssl_packet(ssl, dump_lossy(message) + "\n");
    }

    // An event about a peer for local subscribers, e.g. client_connected.
    static nlohmann::json client_event(const char* command, const ConnectedClientSnapshot& client) {
        return {{"command", command},
                {"fingerprint", client.fingerprint},
                {"device_name", client.device_name},
                {"address", client.address},
                {"paired", client.paired}};
    }

    static void announce_connected(const ConnectedClientSnapshot& client) {
        nlohmann::json event = client_event("client_connected", client);
        event["device"] = client.device;
        broadcast_local_event(event);
    }

    static std::vector<int> fds_of_peer(const std::string& fingerprint) {
        std::vector<int> fds;
        for (auto const& [fd, client] : connected_remote_clients)
            if (client.fingerprint == fingerprint)
                fds.push_back(fd);
        return fds;
    }

    TcpServer::TcpServer(EpollEventLoop& loop, int bind_port) : loop_(loop), bind_port_(bind_port) {}

    TcpServer::~TcpServer() { stop(); }

    // Binds and listens on the wildcard address of `family`. AF_INET6 socket dual-stack.
    static int bind_listen_socket(int family, int port) {
        // CLOEXEC: the pairing dialog is fork+exec'd from this process and must
        // not inherit the listening socket, or it keeps the port bound and
        // SO_REUSEPORT hands it connections it will never accept.
        int fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return -1;

        int opt = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0 ||
            setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) < 0) {
            debug::log(ERR, "TcpServer setsockopt reuse failed");
        }

        // Set non-blocking
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        sockaddr_storage ss{};
        socklen_t len = 0;
        if (family == AF_INET6) {
            int off = 0;
            if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off)) < 0) {
                int err = errno;
                close(fd);
                errno = err;
                return -1;
            }
            auto* a6 = reinterpret_cast<sockaddr_in6*>(&ss);
            a6->sin6_family = AF_INET6;
            a6->sin6_addr = in6addr_any;
            a6->sin6_port = htons(port);
            len = sizeof(*a6);
        } else {
            auto* a4 = reinterpret_cast<sockaddr_in*>(&ss);
            a4->sin_family = AF_INET;
            a4->sin_addr.s_addr = INADDR_ANY;
            a4->sin_port = htons(port);
            len = sizeof(*a4);
        }

        if (bind(fd, reinterpret_cast<sockaddr*>(&ss), len) < 0 || listen(fd, SOMAXCONN) < 0) {
            int err = errno;
            close(fd);
            errno = err;
            return -1;
        }

        return fd;
    }

    bool TcpServer::start() {
        if (server_fd_ >= 0)
            return true;

        bool dual_stack = true;
        server_fd_ = bind_listen_socket(AF_INET6, bind_port_);
        if (server_fd_ < 0) {
            dual_stack = false;
            server_fd_ = bind_listen_socket(AF_INET, bind_port_);
        }

        if (server_fd_ < 0) {
            debug::log(ERR, "Failed to listen on tcp port {}: {}", bind_port_, std::strerror(errno));
            return false;
        }

        loop_.addFd(server_fd_, [this](int fd) { handle_accept(fd); });
        debug::log(INFO, "TcpServer listening on {}:{}", dual_stack ? "[::]" : "0.0.0.0", bind_port_);
        return true;
    }

    void TcpServer::stop() {
        if (server_fd_ >= 0) {
            loop_.removeFd(server_fd_);
            close(server_fd_);
            server_fd_ = -1;
        }

        // Clean up all active clients and SSL sessions
        std::vector<int> client_fds;
        for (auto const& [fd, _] : sessions_) {
            client_fds.push_back(fd);
        }
        for (int fd : client_fds) {
            announce_disconnect(fd);
            drop_client(fd);
        }
    }

    void TcpServer::drop_client(int fd) {
        if (auto it = sessions_.find(fd); it != sessions_.end() && it->second.ssl)
            SSL_free(it->second.ssl);
        detach_client(fd);
        close(fd);
    }

    void TcpServer::detach_client(int fd) {
        sessions_.erase(fd);
        connected_remote_clients.erase(fd);
        unregister_client_fd(fd);
        loop_.removeFd(fd);
    }

    void TcpServer::add_session(int fd, SSL* ssl, bool initiated) {
        Session& session = sessions_[fd];
        session.ssl = ssl;
        session.initiated = initiated;
        loop_.addFd(fd, [this](int cfd) { handle_client(cfd); });
    }

    // Drops peers that vanish without FIN/RST: keepalive covers idle sessions (~90 s),
    // TCP_USER_TIMEOUT covers sessions with unacked data queued (30 s).
    static void enable_dead_peer_detection(int fd) {
        int on = 1, idle = 60, interval = 10, count = 3;
        unsigned int user_timeout_ms = 30000;
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
        setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout_ms, sizeof(user_timeout_ms));
    }

    // Text form of an accepted peer.
    static std::string peer_ip(const sockaddr_storage& ss, socklen_t len) {
        if (ss.ss_family == AF_INET6) {
            const auto* a6 = reinterpret_cast<const sockaddr_in6*>(&ss);
            if (IN6_IS_ADDR_V4MAPPED(&a6->sin6_addr)) {
                char ip[INET_ADDRSTRLEN] = {};
                if (inet_ntop(AF_INET, &a6->sin6_addr.s6_addr[12], ip, sizeof(ip)))
                    return ip;
                return "unknown";
            }
        }

        char host[NI_MAXHOST] = {};
        if (getnameinfo(reinterpret_cast<const sockaddr*>(&ss), len, host, sizeof(host), nullptr, 0, NI_NUMERICHOST) !=
            0)
            return "unknown";
        return host;
    }

    void TcpServer::handle_accept(int fd) {
        sockaddr_storage client_addr{};
        socklen_t addrlen = sizeof(client_addr);
        int client_fd = accept4(fd, reinterpret_cast<sockaddr*>(&client_addr), &addrlen, SOCK_CLOEXEC);
        if (client_fd < 0)
            return;

        const std::string ip = peer_ip(client_addr, addrlen);

        // local end says which network it came in on, untrusted ones never TLS
        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (getsockname(client_fd, reinterpret_cast<sockaddr*>(&local), &local_len) != 0 ||
            !lan_local_addr_trusted(reinterpret_cast<sockaddr*>(&local))) {
            debug::log(INFO, "TcpServer: Refused {}: not on a trusted network", ip);
            close(client_fd);
            return;
        }

        // Set non-blocking
        int flags = fcntl(client_fd, F_GETFL, 0);
        fcntl(client_fd, F_SETFL, flags | O_NONBLOCK);
        enable_dead_peer_detection(client_fd);

        debug::log(INFO, "TcpServer: New connection from {} (fd: {})", ip, client_fd);

        // SSL Wrapping
        SSL* ssl = SSL_new(tether::Crypto::instance().get_server_context());
        SSL_set_fd(ssl, client_fd);
        SSL_set_accept_state(ssl);

        connected_remote_clients[client_fd].address = ip;

        // We do NOT register for broadcasts until SSL handshake is complete
        add_session(client_fd, ssl, false);
    }

    // How long a dial waits before calling the peer unreachable.
    constexpr int DIAL_TIMEOUT_SECONDS = 5;

    bool should_dial_peer(const std::string& my_fingerprint, const std::string& peer_fingerprint, bool peer_is_known) {
        if (my_fingerprint.empty() || peer_fingerprint.empty())
            return false;
        if (!peer_is_known)
            return false;
        return my_fingerprint < peer_fingerprint;
    }

    // A dial is identified by the peer's fingerprint when mDNS gave us one, and by address otherwise.
    static std::string dial_key_for(const std::string& host, const std::string& fingerprint) {
        return fingerprint.empty() ? host : fingerprint;
    }

    static const char* dial_failure_reason(int error) {
        switch (error) {
        case ECONNREFUSED:
            return "refused";
        case EINPROGRESS:
        case EAGAIN:
        case ETIMEDOUT:
        case EHOSTUNREACH:
        case ENETUNREACH:
            return "unreachable";
        default:
            return "failed";
        }
    }

    // Connects to the first address of host that answers. Returns -1 and sets `failure` when none does.
    static int dial(const std::string& host, int port, const char*& failure) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_NUMERICSERV;

        addrinfo* results = nullptr;
        const std::string service = std::to_string(port);
        if (int err = getaddrinfo(host.c_str(), service.c_str(), &hints, &results); err != 0 || !results) {
            debug::log(ERR, "TcpServer: Cannot resolve {}: {}", host, gai_strerror(err));
            failure = "unresolved";
            return -1;
        }

        int sock = -1;
        int connect_errno = 0;
        for (addrinfo* ai = results; ai; ai = ai->ai_next) {
            sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (sock < 0) {
                connect_errno = errno;
                continue;
            }

            timeval timeout{DIAL_TIMEOUT_SECONDS, 0};
            setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            if (::connect(sock, ai->ai_addr, ai->ai_addrlen) == 0)
                break;
            connect_errno = errno;
            close(sock);
            sock = -1;
        }
        freeaddrinfo(results);

        if (sock < 0) {
            debug::log(ERR, "TcpServer: Failed to dial {}:{}: {}", host, port, std::strerror(connect_errno));
            failure = dial_failure_reason(connect_errno);
            return -1;
        }

        timeval none{0, 0};
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &none, sizeof(none));
        return sock;
    }

    bool TcpServer::connect_peer(const std::string& host,
                                 int port,
                                 const std::string& peer_name,
                                 const std::string& expected_fingerprint) {
        if (host.empty())
            return false;

        const bool by_fingerprint = !expected_fingerprint.empty();
        if (lan_off()) {
            if (!by_fingerprint)
                broadcast_local_event({{"command", "pair_rejected"},
                                       {"fingerprint", ""},
                                       {"device_name", peer_name},
                                       {"address", host},
                                       {"reason", "lan_off"}});
            return false;
        }

        for (auto const& [fd, remote] : connected_remote_clients) {
            (void)fd;
            const bool match = by_fingerprint ? remote.fingerprint == expected_fingerprint : remote.address == host;
            if (match) {
                debug::log(INFO, "TcpServer: Already holding a session with {}", host);
                return true;
            }
        }

        const std::string dial_key = dial_key_for(host, expected_fingerprint);
        if (!dialing_.insert(dial_key).second) {
            debug::log(INFO, "TcpServer: Dial to {} already in flight", host);
            return true;
        }

        // connect() blocks, and the loop watches EPOLLIN only
        std::thread([this, host, port, peer_name, expected_fingerprint, dial_key]() {
            const char* failure = nullptr;
            const int sock = dial(host, port, failure);
            if (sock < 0) {
                loop_.post([this, dial_key]() { dialing_.erase(dial_key); });
                nlohmann::json event{{"command", "pair_rejected"},
                                     {"fingerprint", ""},
                                     {"device_name", peer_name},
                                     {"address", host},
                                     {"reason", failure}};
                broadcast_local_event(event);
                return;
            }

            // adopt_peer clears the dial, once the fd is in the client tables.
            loop_.post([this, sock, host, peer_name, expected_fingerprint]() {
                adopt_peer(sock, host, peer_name, expected_fingerprint);
            });
        }).detach();

        return true;
    }

    void TcpServer::adopt_peer(int fd,
                               const std::string& host,
                               const std::string& peer_name,
                               const std::string& expected_fingerprint) {
        dialing_.erase(dial_key_for(host, expected_fingerprint));
        // off while dial in flight
        if (lan_off()) {
            close(fd);
            return;
        }

        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        enable_dead_peer_detection(fd);

        debug::log(INFO, "TcpServer: Dialled {} (fd: {})", host, fd);

        SSL* ssl = SSL_new(tether::Crypto::instance().get_client_context());
        SSL_set_fd(ssl, fd);
        SSL_set_connect_state(ssl);

        ConnectedClientSnapshot& client = connected_remote_clients[fd];
        client.address = host;
        client.device_name = peer_name;
        client.fingerprint = expected_fingerprint;

        add_session(fd, ssl, true);

        // Drive the ClientHello out; the peer's reply then arrives as EPOLLIN.
        handle_client(fd);
    }

    // Opens a link from a paired device in the default browser. Only http(s) with a
    // host is accepted so a peer can never reach file:, custom-scheme or other handlers.
    static void open_web_url(const std::string& url) {
        if (url.size() > 8192) {
            debug::log(WARN, "open_url: rejected oversized URL");
            return;
        }
        GUri* uri = g_uri_parse(url.c_str(), G_URI_FLAGS_NONE, nullptr);
        if (!uri) {
            debug::log(WARN, "open_url: rejected unparsable URL");
            return;
        }
        const char* host = g_uri_get_host(uri);
        const char* scheme = g_uri_get_scheme(uri);
        if (!host || !*host || (g_ascii_strcasecmp(scheme, "http") != 0 && g_ascii_strcasecmp(scheme, "https") != 0)) {
            debug::log(WARN, "open_url: rejected non-web URL with scheme '{}'", scheme ? scheme : "");
            g_uri_unref(uri);
            return;
        }
        // Launch the re-serialized parse, not the raw input.
        char* normalized = g_uri_to_string(uri);
        g_uri_unref(uri);
        GError* error = nullptr;
        if (!g_app_info_launch_default_for_uri(normalized, nullptr, &error)) {
            debug::log(ERR,
                       "open_url: failed to open the link ({} {})",
                       error ? g_quark_to_string(error->domain) : "unknown",
                       error ? error->code : 0);
            g_clear_error(&error);
        }
        g_free(normalized);
    }

    // Why a handshake ended, from OpenSSL's error queue or else errno as it was when it did.
    static std::string handshake_failure_reason(int ret, int ssl_error, int saved_errno) {
        std::string reason;
        while (unsigned long e = ERR_get_error()) {
            char ebuf[256];
            ERR_error_string_n(e, ebuf, sizeof(ebuf));
            if (!reason.empty())
                reason += "; ";
            reason += ebuf;
        }
        ERR_clear_error();
        if (!reason.empty())
            return reason;

        if (ssl_error == SSL_ERROR_ZERO_RETURN || (ssl_error == SSL_ERROR_SYSCALL && ret == 0))
            return "peer closed connection during handshake";
        if (ssl_error != SSL_ERROR_SYSCALL)
            return "ssl error " + std::to_string(ssl_error);
        return saved_errno != 0 ? std::string("syscall error: ") + std::strerror(saved_errno) : "ssl syscall failed";
    }

    bool TcpServer::drive_handshake(int client_fd, Session& session) {
        // OpenSSL keeps a per-thread error queue. Clear it before each new
        // handshake attempt so the diagnostics below reflect only this socket's
        // failure, not stale errors from earlier operations.
        ERR_clear_error();
        const int ret = session.initiated ? SSL_connect(session.ssl) : SSL_accept(session.ssl);
        if (ret == 1) {
            session.handshake_complete = true;
            return greet_peer(client_fd, session);
        }

        const int saved_errno = errno;
        const int err = SSL_get_error(session.ssl, ret);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
            return false; // Wait for Epoll to re-trigger

        debug::log(ERR,
                   "TcpServer: TLS handshake failed for {} (fd: {}): {}",
                   connected_remote_clients[client_fd].address,
                   client_fd,
                   handshake_failure_reason(ret, err, saved_errno));
        drop_client(client_fd);
        return false;
    }

    bool TcpServer::greet_peer(int client_fd, const Session& session) {
        ConnectedClientSnapshot& client = connected_remote_clients[client_fd];
        const std::string print = Crypto::get_peer_fingerprint(session.ssl);

        // mDNS TXT records are unauthenticated: a dial made for a fingerprint must
        // reach that certificate, or the peer's own pair_accepted would pin an impostor.
        if (session.initiated && !client.fingerprint.empty() && print != client.fingerprint) {
            debug::log(ERR,
                       "TcpServer: {} presented {} but was dialled for {}; dropping",
                       client.address,
                       print,
                       client.fingerprint);
            drop_client(client_fd);
            return false;
        }
        client.fingerprint = print;

        if (Crypto::instance().is_host_known(print)) {
            const std::string known_name = lookup_known_host_name(print);
            promote_session(client_fd, print, known_name.empty() ? client.device_name : known_name);
        } else if (session.initiated) {
            // We dialled, so we are the one asking. The peer prompts its user
            // and answers pair_accepted; we pin nothing until it does.
            send_json(session.ssl, {{"command", "pair_request"}, {"device_name", local_hostname()}});
            debug::log(INFO, "TcpServer: Pair request sent to {} ({})", client.address, print);
        } else {
            debug::log(INFO, "TcpServer: Untrusted client connected. Fingerprint: {}", print);
            nlohmann::json event{{"command", "untrusted_client_connected"},
                                 {"address", client.address},
                                 {"fingerprint", print},
                                 {"device_name", "Unknown Device"}};
            broadcast_local_event(event);
        }
        return true;
    }

    void TcpServer::handle_client(int client_fd) {
        const auto it = sessions_.find(client_fd);
        if (it == sessions_.end())
            return;
        Session& session = it->second;

        if (!session.handshake_complete && !drive_handshake(client_fd, session))
            return;

        char buf[65536];
        ERR_clear_error();
        const int n = SSL_read(session.ssl, buf, sizeof(buf));
        if (n <= 0) {
            const int err = SSL_get_error(session.ssl, n);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
                return;
            debug::log(INFO, "TcpServer: Client disconnected (fd: {})", client_fd);
            announce_disconnect(client_fd);
            drop_client(client_fd);
            return;
        }

        session.buffer.append(buf, n);
        if (session.buffer.size() > MAX_CLIENT_BUFFER_BYTES) {
            debug::log(ERR, "TcpServer: client {} sent an unframed stream; dropping it", client_fd);
            drop_client(client_fd);
            return;
        }

        size_t start = 0;
        size_t pos;
        while ((pos = session.buffer.find('\n', start)) != std::string::npos) {
            const std::string line = session.buffer.substr(start, pos - start);
            start = pos + 1;

            // dont answer a line that is not json
            nlohmann::json message = nlohmann::json::parse(line, nullptr, false);
            if (message.is_discarded())
                continue;

            Reply reply = Reply::Ok;
            try {
                reply = handle_message(client_fd, session, message, start);
            } catch (...) {
            }
            if (reply == Reply::Closed)
                return;
            if (reply == Reply::Ok)
                write_ssl_packet(session.ssl, "OK\n");
        }
        session.buffer.erase(0, start);
    }

    void TcpServer::announce_disconnect(int client_fd) {
        const auto it = connected_remote_clients.find(client_fd);
        if (it == connected_remote_clients.end())
            return;
        // Two machines dialling each other at once hold two sessions; losing one is not a disconnect.
        const std::string& print = it->second.fingerprint;
        if (!print.empty() && fds_of_peer(print).size() > 1)
            return;
        broadcast_local_event(client_event("client_disconnected", it->second));
    }

    // --- Messages from an untrusted peer ---

    Reply TcpServer::handle_pairing_verdict(int client_fd, const Session& session, const nlohmann::json& message) {
        // Our own pair_request is outstanding. The peer's user is the
        // approver, so only the peer's verdict pins anything here.
        const std::string command = message.value("command", "");
        const std::string print = Crypto::get_peer_fingerprint(session.ssl);
        ConnectedClientSnapshot& client = connected_remote_clients[client_fd];

        if (command == "pair_accepted") {
            const std::string name = client.device_name.empty() ? client.address : client.device_name;
            Crypto::instance().add_known_host(name, print);
            promote_session(client_fd, print, name);
            debug::log(INFO, "[Pairing Accepted] by {} ({})", name, print);

            nlohmann::json event{{"command", "pair_accepted"},
                                 {"fingerprint", print},
                                 {"device_name", name},
                                 {"address", client.address},
                                 {"connected", true}};
            broadcast_local_event(event);
            return Reply::Sent;
        }

        if (command == "pair_pending") {
            client.device_name = message.value("device_name", client.address);
            nlohmann::json event{{"command", "pair_outbound_pending"},
                                 {"fingerprint", print},
                                 {"device_name", client.device_name},
                                 {"address", client.address}};
            broadcast_local_event(event);
            return Reply::Sent;
        }

        debug::log(INFO,
                   "TcpServer: {} refused the pair request ({})",
                   client.address,
                   command.empty() ? "no command" : command);
        nlohmann::json event{{"command", "pair_rejected"},
                             {"fingerprint", print},
                             {"device_name", client.device_name},
                             {"address", client.address}};
        broadcast_local_event(event);
        drop_client(client_fd);
        return Reply::Closed;
    }

    Reply TcpServer::handle_unpaired(int client_fd, const Session& session, nlohmann::json& message) {
        if (!message.contains("command") || message["command"] != "pair_request") {
            send_json(session.ssl, {{"command", "error"}, {"message", "unauthorized"}});
            return Reply::Sent;
        }

        const std::string print = Crypto::get_peer_fingerprint(session.ssl);
        const std::string name = message.value("device_name", "Unknown Device");
        ConnectedClientSnapshot& client = connected_remote_clients[client_fd];
        client.device_name = name;
        debug::log(INFO, "[Pairing Request Pending] from {}. Accept by running: tether --accept {}", name, print);

        // Persist the pending request so accept_device can retrieve the name
        auto pending = load_pending_pairs();
        pending[print] = {{"name", name}, {"ts", static_cast<int64_t>(std::time(nullptr))}};
        save_pending_pairs(pending);

        send_json(session.ssl, {{"command", "pair_pending"}, {"device_name", local_hostname()}});

        nlohmann::json event{{"command", "pair_request_received"},
                             {"fingerprint", print},
                             {"device_name", name},
                             {"address", client.address}};
        broadcast_local_event(event);

        // Launch the layer-shell dialog for interactive approval
        spawn_pair_dialog(client_fd, print, name);
        return Reply::Sent;
    }

    // --- Messages from a paired peer ---

    Reply TcpServer::handle_hello(int client_fd, const Session& session, const nlohmann::json& message) {
        ConnectedClientSnapshot& client = connected_remote_clients[client_fd];

        // feature negotiation. old daemons answer "OK"
        const auto features = message.value("features", nlohmann::json::array());
        if (features.is_array() && std::find(features.begin(), features.end(), "clipboard_image") != features.end())
            set_session_clipboard_images(client_fd);
        // TODO: HACK: once release sends "device", drop the "phone" fallback
        // and stop inferring Apple-vs-Linux from whether a hello is present
        client.device = message.value("device", "phone");
        announce_connected(client);

        nlohmann::json reply{{"command", "hello"}};
        reply["features"] = nlohmann::json::array({"clipboard_image"});
        if (camera_handler_) {
            reply["features"].push_back("camera");
            // the phone dials this for the camera stream
            reply["port"] = bind_port_;
        }
        // Files that waited for this phone. The count tells a phone woken by the doorbell how
        // many to receive before it can let the app suspend again.
        auto waiting = take_waiting_files(client.fingerprint);
        if (!waiting.empty())
            reply["outbox"] = waiting.size();
        send_json(session.ssl, reply);
        if (!waiting.empty())
            flush_outbox(client.fingerprint, std::move(waiting));
        return Reply::Sent;
    }

    Reply
        TcpServer::start_camera(int client_fd, const Session& session, const nlohmann::json& message, size_t consumed) {
        if (!camera_handler_) {
            send_json(session.ssl, {{"command", "error"}, {"message", "camera unsupported"}});
            drop_client(client_fd);
            return Reply::Closed;
        }
        // This connection now carries only binary video frames.
        SSL* ssl = session.ssl;
        std::string leftover = session.buffer.substr(consumed);
        const std::string device_name = connected_remote_clients[client_fd].device_name;
        detach_client(client_fd);
        camera_handler_(client_fd, ssl, message, std::move(leftover), device_name);
        return Reply::Closed;
    }

    static Reply set_clipboard(int client_fd, const nlohmann::json& message) {
        const std::string content = message["content"];
        if (g_wayland)
            g_wayland->copy_to_clipboard(content);
        broadcast_message(nlohmann::json{{"command", "clipboard_updated"}, {"content", content}}.dump(), client_fd);
        return Reply::Ok;
    }

    // Text copied on another computer running Tether. Not relayed: that computer tells its own peers, and
    // computers that are all connected to each other would pass it around forever.
    static Reply accept_peer_clipboard(const nlohmann::json& message) {
        const std::string content = message["content"];
        if (g_wayland && !content.empty())
            g_wayland->copy_to_clipboard(content);
        return Reply::Ok;
    }

    static Reply send_clipboard(int client_fd, SSL* ssl) {
        if (!g_wayland)
            return Reply::Ok;
        if (session_accepts_clipboard_images(client_fd)) {
            const auto image = clipboard_image_messages(g_wayland->get_clipboard_image(), "content");
            for (const auto& part : image)
                write_ssl_packet(ssl, part + "\n");
            if (!image.empty())
                return Reply::Sent;
        }
        send_json(ssl, {{"command", "clipboard_content"}, {"content", g_wayland->get_clipboard()}});
        return Reply::Sent;
    }

    // One step of a file the peer is sending. A clipboard image goes to the clipboard, not Downloads.
    static Reply receive_file(
        int client_fd, SSL* ssl, ClipboardImageReceiver& image, const std::string& command, nlohmann::json& message) {
        if (command == "file_start") {
            if (message.contains("clipboard"))
                // "updated" was copied on another computer, which tells its own peers.
                image.start(message["transfer_id"], message["size"], message["clipboard"] != "updated");
            else if (g_file_manager)
                g_file_manager->handle_start(message["transfer_id"], message["filename"], message["size"]);
            return Reply::Ok;
        }
        if (command == "file_chunk") {
            if (!image.chunk(message["transfer_id"], message["data"]) && g_file_manager)
                g_file_manager->handle_chunk(message["transfer_id"], message["chunk_index"], message["data"]);
            return Reply::Ok;
        }

        bool saved = false;
        if (const std::string png = image.finish(message["transfer_id"]); !png.empty()) {
            if (g_wayland)
                g_wayland->copy_image_to_clipboard(png);
            if (image.relay())
                broadcast_clipboard_image(png, client_fd);
            saved = true;
        } else if (g_file_manager) {
            // Report failures too, or the sender waits on the transfer forever.
            saved = g_file_manager->handle_end(message["transfer_id"]);
        } else {
            return Reply::Ok;
        }
        nlohmann::json reply{{"command", "file_status"}, {"status", saved ? "success" : "error"}};
        reply["transfer_id"] = message["transfer_id"];
        send_json(ssl, reply);
        return Reply::Sent;
    }

    Reply TcpServer::handle_message(int client_fd, Session& session, nlohmann::json& message, size_t consumed) {
        if (!connected_remote_clients[client_fd].paired)
            return session.initiated ? handle_pairing_verdict(client_fd, session, message)
                                     : handle_unpaired(client_fd, session, message);

        const std::string command = message.value("command", "");
        if (command == "hello")
            return handle_hello(client_fd, session, message);
        if (command == "camera_start")
            return start_camera(client_fd, session, message, consumed);
        if (command == "clipboard_set" && message.contains("content"))
            return set_clipboard(client_fd, message);
        if (command == "clipboard_updated" && message.contains("content"))
            return accept_peer_clipboard(message);
        if (command == "clipboard_get")
            return send_clipboard(client_fd, session.ssl);
        if (command == "file_start" || command == "file_chunk" || command == "file_end")
            return receive_file(client_fd, session.ssl, session.clipboard_image, command, message);
        if (command == "open_url" && message.contains("content") && message["content"].is_string()) {
            open_web_url(message["content"].get<std::string>());
            return Reply::Ok;
        }
        if (command == "new_otp" && message.contains("otp")) {
            // OTP sent from a mobile client (iPhone Share Extension) over mTLS.
            otp_publish(otp_from_json(message["otp"]), message.value("sender_domain", std::string{}));
            send_json(session.ssl, {{"status", "ok"}});
            return Reply::Sent;
        }
        return Reply::Ok;
    }

    void TcpServer::promote_session(int client_fd, const std::string& fingerprint, const std::string& device_name) {
        const auto session = sessions_.find(client_fd);
        const auto it = connected_remote_clients.find(client_fd);
        if (session == sessions_.end() || it == connected_remote_clients.end())
            return;

        ConnectedClientSnapshot& client = it->second;
        client.paired = true;
        client.device_name = device_name;
        client.fingerprint = fingerprint;
        // A second connection (the camera stream) sends no hello; keep the kind its device announced.
        for (const auto& [fd, other] : connected_remote_clients) {
            if (fd != client_fd && other.fingerprint == fingerprint) {
                client.device = other.device;
                break;
            }
        }

        // Only a trusted session joins the broadcast registry.
        register_client_ssl(client_fd, session->second.ssl, fingerprint);
        announce_connected(client);
    }

    void TcpServer::set_peers_changed_callback(std::function<void()> callback) { peers_changed_ = std::move(callback); }

    void TcpServer::set_camera_handler(CameraHandler handler) { camera_handler_ = std::move(handler); }

    bool TcpServer::forget_device(const std::string& fingerprint) {
        if (fingerprint.empty())
            return false;

        const bool removed = Crypto::instance().remove_known_host(fingerprint);

        for (int client_fd : fds_of_peer(fingerprint)) {
            broadcast_local_event(client_event("client_disconnected", connected_remote_clients.at(client_fd)));
            drop_client(client_fd);
        }

        return removed;
    }

    bool TcpServer::accept_device(const std::string& fingerprint, const std::string& fallback_name) {
        if (fingerprint.empty())
            return false;

        auto pending = load_pending_pairs();
        std::string device_name = lookup_known_host_name(fingerprint);
        if (device_name.empty())
            device_name = fallback_name.empty() ? "Paired Device" : fallback_name;
        if (const std::string pending_name = pending_pair_name(pending, fingerprint); !pending_name.empty()) {
            device_name = pending_name;
            pending.erase(fingerprint);
            save_pending_pairs(pending);
        }

        Crypto::instance().add_known_host(device_name, fingerprint);

        bool promoted = false;
        std::string address;
        for (int client_fd : fds_of_peer(fingerprint)) {
            auto session = sessions_.find(client_fd);
            if (session == sessions_.end())
                continue;

            promote_session(client_fd, fingerprint, device_name);
            address = connected_remote_clients[client_fd].address;
            promoted = true;

            // We are the approver here, so the peer is told its request went through.
            send_json(session->second.ssl, {{"command", "pair_accepted"}});
        }

        nlohmann::json event{{"command", "pair_accepted"},
                             {"fingerprint", fingerprint},
                             {"device_name", device_name},
                             {"address", address},
                             {"connected", promoted}};
        broadcast_local_event(event);

        if (!promoted && peers_changed_)
            peers_changed_();

        // An external acceptance supersedes any dialog for the same request.
        // Its exit callback observes the promoted session and ignores the stale
        // non-zero result rather than sending pair_rejected to the phone.
        for (auto& [read_fd, dialog] : pending_dialogs_) {
            (void)read_fd;
            if (dialog.fingerprint != fingerprint)
                continue;
            dialog.superseded = true;
            kill(dialog.pid, SIGTERM);
        }

        debug::log(INFO,
                   promoted ? "[Pairing Accepted] {} ({}) and live session promoted"
                            : "[Pairing Accepted] {} ({}) for the next connection",
                   device_name,
                   fingerprint);
        return promoted;
    }

    void TcpServer::spawn_pair_dialog(int client_fd, const std::string& fingerprint, const std::string& device_name) {
        // A headless client approves through the command socket. No GUI is not a rejection.
        // WAYLAND_DISPLAY alone would also skip a working X11 session: tether-dialog
        // falls back to an ordinary window when gtk-layer-shell isn't available.
        // A daemon started before the compositor finds it later, without WAYLAND_DISPLAY.
        const std::string live_display = g_wayland ? g_wayland->display_name() : std::string{};
        const char* wayland_display = std::getenv("WAYLAND_DISPLAY");
        const char* x11_display = std::getenv("DISPLAY");
        if (live_display.empty() && (!wayland_display || !*wayland_display) && (!x11_display || !*x11_display))
            return;

        // Translated before the fork: gettext takes a lock, and calling it in the
        // child of a threaded process can deadlock if another thread held it.
        std::string short_fp = fingerprint;
        if (short_fp.size() > 16) {
            short_fp = short_fp.substr(0, 16) + "...";
        }
        // TRANSLATORS: {0} is the device name, {1} is a shortened key fingerprint.
        const std::string body = tr_format(_("{0} ({1}) wants to pair with this device."), device_name, short_fp);
        const std::string title = _("Pairing Request");
        const std::string accept = _("Accept");
        const std::string reject = _("Reject");

        // build before the fork, child of a thread must not allocate
        const std::string live_env = "WAYLAND_DISPLAY=" + live_display;
        std::vector<char*> envp;
        for (char** e = environ; *e; ++e) {
            if (live_display.empty() || std::strncmp(*e, "WAYLAND_DISPLAY=", 16) != 0)
                envp.push_back(*e);
        }
        if (!live_display.empty())
            envp.push_back(const_cast<char*>(live_env.c_str()));
        envp.push_back(nullptr);
        const char* const argv[] = {"tether-dialog",
                                    "--title",
                                    title.c_str(),
                                    "--body",
                                    body.c_str(),
                                    "--accept",
                                    accept.c_str(),
                                    "--reject",
                                    reject.c_str(),
                                    "--timeout",
                                    "60",
                                    nullptr};

        // Create a pipe so the parent can detect when the child exits via epoll
        int pipefd[2];
        if (pipe(pipefd) < 0) {
            debug::log(ERR, "spawn_pair_dialog: pipe() failed: {}", std::strerror(errno));
            return;
        }

        pid_t pid = fork();
        if (pid < 0) {
            debug::log(ERR, "spawn_pair_dialog: fork() failed: {}", std::strerror(errno));
            close(pipefd[0]);
            close(pipefd[1]);
            return;
        }

        if (pid == 0) {
            // --- Child process ---
            close(pipefd[0]); // close read end
            // The write end stays open; it will close when this process exits,
            // signaling EOF to the parent's read end.

            // Try alongside the daemon binary first, then fall back to PATH
            std::filesystem::path self_path;
            try {
                self_path = std::filesystem::read_symlink("/proc/self/exe");
            } catch (...) {
            }
            std::string sibling = (self_path.parent_path() / "tether-dialog").string();

            execve(sibling.c_str(), const_cast<char* const*>(argv), envp.data());
            // If sibling path failed, try PATH
            execvpe("tether-dialog", const_cast<char* const*>(argv), envp.data());
            // exec failed entirely
            debug::log(ERR, "spawn_pair_dialog: exec failed: {}", std::strerror(errno));
            _exit(3);
        }

        // --- Parent process ---
        close(pipefd[1]); // close write end

        // Set read end non-blocking for epoll
        int flags = fcntl(pipefd[0], F_GETFL, 0);
        fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);

        pending_dialogs_[pipefd[0]] = {pid, client_fd, fingerprint, device_name};

        loop_.addFd(pipefd[0], [this](int read_fd) { on_pair_dialog_exit(read_fd); });

        debug::log(INFO, "spawn_pair_dialog: Launched dialog (pid {}) for {}", pid, device_name);
    }

    void TcpServer::on_pair_dialog_exit(int read_fd) {
        // Pipe became readable: the child exited and closed the write end
        char dummy;
        if (read(read_fd, &dummy, 1) < 0) {
            debug::log(ERR, "net read error\n");
        } // consume EOF

        if (auto it = pending_dialogs_.find(read_fd); it != pending_dialogs_.end()) {
            const PendingPairDialog dialog = it->second;
            pending_dialogs_.erase(it);

            int status = 0;
            waitpid(dialog.pid, &status, 0);
            const int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 3;

            if (exit_code == 0) {
                accept_device(dialog.fingerprint, dialog.device_name);
            } else if (dialog.superseded) {
                debug::log(INFO, "Pairing dialog dismissed after {} was accepted elsewhere", dialog.device_name);
            } else if (!bluetooth::dialog_answered(status)) {
                debug::log(WARN,
                           "[Pairing Pending] {}: dialog unavailable (exit code {}); explicit approval still required",
                           dialog.device_name,
                           exit_code);
            } else {
                debug::log(INFO, "[Pairing Rejected] {} (exit code {})", dialog.device_name, exit_code);
                reject_pairing(dialog);
            }
        }

        // Clean up the pipe and remove from epoll at the very end
        loop_.removeFd(read_fd);
        close(read_fd);
    }

    void TcpServer::reject_pairing(const PendingPairDialog& dialog) {
        erase_pending_pair(dialog.fingerprint);

        nlohmann::json event{
            {"command", "pair_rejected"}, {"fingerprint", dialog.fingerprint}, {"device_name", dialog.device_name}};
        if (auto client = connected_remote_clients.find(dialog.client_fd); client != connected_remote_clients.end())
            event["address"] = client->second.address;
        broadcast_local_event(event);

        if (auto session = sessions_.find(dialog.client_fd); session != sessions_.end())
            send_json(session->second.ssl, {{"command", "pair_rejected"}});
    }

} // namespace tether
