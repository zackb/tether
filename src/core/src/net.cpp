#include "tether/net.hpp"
#include "net_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

#include "tether/base64.hpp"
#include "tether/bluetooth/diagnostics.hpp"
#include "tether/core.hpp"
#include "tether/crypto.hpp"
#include "tether/log.hpp"
#include "tether/otp.hpp"
#include "tether/paths.hpp"
#include "tether/service.hpp"

namespace tether {

    struct ClientSession {
        int fd;
        SSL* ssl;                      // nullptr for plain unix clients
        bool clipboard_images = false; // announced in hello
        std::string fingerprint;       // trusted peer's certificate, empty for unix clients
    };

    // Global list of active connected sessions
    static std::map<int, ClientSession> active_sessions;
    static std::mutex g_sessions_mutex;
    static std::set<int> local_subscribers;
    static std::mutex g_subscribers_mutex;

    std::map<int, ConnectedClientSnapshot> connected_remote_clients;

    void register_client_fd(int fd) {
        std::lock_guard<std::mutex> lock(g_sessions_mutex);
        active_sessions[fd] = {fd, nullptr};
    }

    void register_client_ssl(int fd, SSL* ssl, const std::string& fingerprint) {
        std::lock_guard<std::mutex> lock(g_sessions_mutex);
        active_sessions[fd] = {fd, ssl, false, fingerprint};
    }

    void unregister_client_fd(int fd) {
        {
            std::lock_guard<std::mutex> lock(g_sessions_mutex);
            active_sessions.erase(fd);
        }
        std::lock_guard<std::mutex> lock(g_subscribers_mutex);
        local_subscribers.erase(fd);
    }

    // The extension may send the code as a JSON string or a JSON number. Reading a
    // number straight into std::string throws type_error.302, which the bare catch in
    // the message loop swallowed, silently dropping the OTP.
    std::string otp_from_json(const nlohmann::json& value) {
        if (value.is_string())
            return value.get<std::string>();
        if (value.is_number_integer())
            return std::to_string(value.get<long long>());
        if (value.is_number_unsigned())
            return std::to_string(value.get<unsigned long long>());
        return "";
    }

    nlohmann::json make_otp_event(const Otp& otp) {
        nlohmann::json event;
        event["command"] = "otp_available";
        event["otp"] = otp.code;
        event["otp_id"] = otp.id;
        if (!otp.sender_domain.empty())
            event["sender_domain"] = otp.sender_domain;
        return event;
    }

    void otp_publish(const std::string& code, const std::string& sender_domain, int exclude_fd) {
        if (code.empty())
            return;
        if (Otp current = otp_peek(); current && current.code == code)
            return;
        uint64_t id = otp_store(code, sender_domain);
        broadcast_local_event(make_otp_event({code, sender_domain, id}), exclude_fd);
    }

    void register_local_subscriber(int fd) {
        std::lock_guard<std::mutex> lock(g_subscribers_mutex);
        local_subscribers.insert(fd);
    }

    void unregister_local_subscriber(int fd) {
        std::lock_guard<std::mutex> lock(g_subscribers_mutex);
        local_subscribers.erase(fd);
    }

    // Writes all of buf on a non-blocking SSL socket, retrying WANT_WRITE. Runs on the
    // event loop, so a peer that stops reading must not hold it: after ~5 s without
    // progress the socket is shut down, and the loop's read path drops the session.
    static int robust_ssl_write(SSL* ssl, const void* buf, int num) {
        if (!ssl)
            return -1;
        constexpr int STALL_LIMIT = 5000;
        // One TLS record per call: SSL_write reports nothing until all it was given is
        // written, which would make a slow peer look stalled.
        constexpr int RECORD_BYTES = 16 * 1024;
        int total_written = 0;
        int stalls = 0;
        const char* p = static_cast<const char*>(buf);
        while (total_written < num) {
            int n = SSL_write(ssl, p + total_written, std::min(num - total_written, RECORD_BYTES));
            if (n <= 0) {
                int err = SSL_get_error(ssl, n);
                if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
                    if (++stalls > STALL_LIMIT) {
                        const int fd = SSL_get_fd(ssl);
                        debug::log(
                            ERR, "net: ssl fd {} is not draining; {} of {} bytes written", fd, total_written, num);
                        // A partial TLS record leaves the stream unusable.
                        shutdown(fd, SHUT_RDWR);
                        return -1;
                    }
                    usleep(1000);
                    continue;
                }
                return n; // Fatal error
            }
            total_written += n;
            stalls = 0;
        }
        return total_written;
    }

    // Plain-socket counterpart to robust_ssl_write. These packets are
    // newline-delimited JSON and the local client fds are non-blocking, so a
    // short write splits one event across the framing boundary: every later
    // event on that socket is then misparsed and the client goes silently deaf
    // rather than erroring. Either the whole packet goes out or none of it does.
    static std::mutex g_write_locks_mutex;
    static std::map<int, std::mutex> g_write_locks;

    static std::mutex& write_lock_for(int fd) {
        std::lock_guard<std::mutex> lock(g_write_locks_mutex);
        return g_write_locks[fd];
    }

    static bool robust_plain_write(int fd, const void* buf, size_t num) {
        std::lock_guard<std::mutex> lock(write_lock_for(fd));
        const char* p = static_cast<const char*>(buf);
        size_t written = 0;
        int stalls = 0;
        // Before the first byte, a socket that will not drain just costs us the
        // packet. After it there is no way back, so a committed write waits far
        // longer before abandoning a stream it has already framed.
        constexpr int STALL_LIMIT_UNCOMMITTED = 200;
        constexpr int STALL_LIMIT_COMMITTED = 5000;

        while (written < num) {
            const ssize_t n = write(fd, p + written, num - written);
            if (n > 0) {
                written += static_cast<size_t>(n);
                stalls = 0;
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (++stalls > (written == 0 ? STALL_LIMIT_UNCOMMITTED : STALL_LIMIT_COMMITTED)) {
                    debug::log(ERR, "net: fd {} is not draining; {} of {} bytes written", fd, written, num);
                    return false;
                }
                usleep(1000);
                continue;
            }
            debug::log(ERR, "net write error on fd {}: {}", fd, std::strerror(errno));
            return false;
        }
        return true;
    }

    void broadcast_message(const std::string& msg, int exclude_fd) {
        std::string packet = msg;
        if (!packet.empty() && packet.back() != '\n')
            packet += '\n';

        std::lock_guard<std::mutex> lock(g_sessions_mutex);
        for (auto const& [fd, session] : active_sessions) {
            if (fd == exclude_fd)
                continue;
            if (session.ssl) {
                write_ssl_packet(session.ssl, packet);
            } else {
                robust_plain_write(fd, packet.c_str(), packet.size());
            }
        }
    }

    void write_ssl_packet(SSL* ssl, const std::string& packet) { robust_ssl_write(ssl, packet.c_str(), packet.size()); }

    void write_plain_packet(int fd, const std::string& packet) {
        robust_plain_write(fd, packet.c_str(), packet.size());
    }

    void broadcast_local_event(const nlohmann::json& event, int exclude_fd) {
        const std::string packet = dump_lossy(event) + '\n';

        // Bluetooth state events feed the diagnostic timeline.
        if (packet.find("\"bt_") != std::string::npos) {
            try {
                bluetooth::record_diagnostic_event(nlohmann::json::parse(packet));
            } catch (...) {
            }
        }

        std::lock_guard<std::mutex> lock(g_subscribers_mutex);
        for (int fd : local_subscribers) {
            if (fd == exclude_fd)
                continue;
            write_plain_packet(fd, packet);
        }
    }

    std::string lookup_known_host_name(const std::string& fingerprint) {
        try {
            auto known = nlohmann::json::parse(Crypto::instance().get_known_hosts_dump());
            if (known.contains(fingerprint) && known[fingerprint].is_string()) {
                return known[fingerprint].get<std::string>();
            }
        } catch (...) {
        }

        return "";
    }

    static std::mutex g_doorbell_mutex;
    static std::function<void(const std::string&, const std::string&)> g_doorbell_ring;
    static std::function<bool()> g_doorbell_subscribed;

    void set_doorbell(std::function<void(const std::string& kind, const std::string& to)> ring,
                      std::function<bool()> subscribed) {
        std::lock_guard<std::mutex> lock(g_doorbell_mutex);
        g_doorbell_ring = std::move(ring);
        g_doorbell_subscribed = std::move(subscribed);
    }

    void ring_doorbell(const std::string& kind, const std::string& to) {
        std::lock_guard<std::mutex> lock(g_doorbell_mutex);
        if (g_doorbell_ring)
            g_doorbell_ring(kind, to);
    }

    bool doorbell_subscribed() {
        std::lock_guard<std::mutex> lock(g_doorbell_mutex);
        return g_doorbell_subscribed && g_doorbell_subscribed();
    }

    bool peer_connected(const std::string& fingerprint) {
        std::lock_guard<std::mutex> lock(g_sessions_mutex);
        return std::any_of(active_sessions.begin(), active_sessions.end(), [&](const auto& entry) {
            return entry.second.ssl && (fingerprint.empty() || entry.second.fingerprint == fingerprint);
        });
    }

    size_t broadcast_tcp_message(const std::string& msg, int exclude_fd) {
        std::string packet = msg;
        if (!packet.empty() && packet.back() != '\n')
            packet += '\n';

        size_t recipients = 0;
        std::lock_guard<std::mutex> lock(g_sessions_mutex);
        for (auto const& [fd, session] : active_sessions) {
            if (fd == exclude_fd || !session.ssl)
                continue;

            write_ssl_packet(session.ssl, packet);
            recipients++;
        }

        return recipients;
    }

    size_t send_tcp_message_to(const std::string& fingerprint, const std::string& msg) {
        std::string packet = msg;
        if (!packet.empty() && packet.back() != '\n')
            packet += '\n';

        std::lock_guard<std::mutex> lock(g_sessions_mutex);
        for (auto const& [fd, session] : active_sessions) {
            if (session.ssl && session.fingerprint == fingerprint) {
                write_ssl_packet(session.ssl, packet);
                return 1;
            }
        }
        return 0;
    }

    std::vector<std::string> clipboard_image_messages(const std::string& png, const std::string& kind) {
        constexpr size_t CHUNK_BYTES = 512 * 1024;
        if (png.size() > CLIPBOARD_IMAGE_MAX_BYTES) {
            debug::log(WARN, "clipboard image of {} bytes exceeds the transfer cap; not sent", png.size());
            return {};
        }
        if (png.empty())
            return {};

        static std::atomic<unsigned> seq{0};
        const std::string id = "clip_" + std::to_string(time(nullptr)) + "_" + std::to_string(seq++);

        nlohmann::json start{{"command", "file_start"}, {"filename", "clipboard.png"}, {"transfer_id", id}};
        start["size"] = png.size();
        start["clipboard"] = kind;
        std::vector<std::string> out{start.dump()};
        for (size_t off = 0, idx = 0; off < png.size(); off += CHUNK_BYTES, ++idx) {
            const size_t len = std::min(CHUNK_BYTES, png.size() - off);
            nlohmann::json chunk{{"command", "file_chunk"}, {"transfer_id", id}, {"chunk_index", idx}};
            chunk["data"] = base64_encode(reinterpret_cast<const unsigned char*>(png.data() + off), len);
            out.push_back(chunk.dump());
        }
        out.push_back(nlohmann::json{{"command", "file_end"}, {"transfer_id", id}}.dump());
        return out;
    }

    void broadcast_clipboard_image(const std::string& png, int exclude_fd) {
        const auto msgs = clipboard_image_messages(png, "updated");
        std::lock_guard<std::mutex> lock(g_sessions_mutex);
        for (auto const& [fd, session] : active_sessions) {
            if (fd == exclude_fd || !session.ssl || !session.clipboard_images)
                continue;
            for (const auto& m : msgs) {
                const std::string packet = m + "\n";
                write_ssl_packet(session.ssl, packet);
            }
        }
    }

    bool session_accepts_clipboard_images(int fd) {
        std::lock_guard<std::mutex> lock(g_sessions_mutex);
        auto it = active_sessions.find(fd);
        return it != active_sessions.end() && it->second.clipboard_images;
    }

    void set_session_clipboard_images(int fd) {
        std::lock_guard<std::mutex> lock(g_sessions_mutex);
        if (auto it = active_sessions.find(fd); it != active_sessions.end())
            it->second.clipboard_images = true;
    }

    bool ClipboardImageReceiver::start(const std::string& transfer_id, size_t size, bool relay) {
        id_.clear();
        data_.clear();
        if (transfer_id.empty() || size == 0 || size > CLIPBOARD_IMAGE_MAX_BYTES) {
            debug::log(WARN, "clipboard image of {} bytes rejected", size);
            return false;
        }
        id_ = transfer_id;
        relay_ = relay;
        expected_ = size;
        data_.reserve(size);
        return true;
    }

    bool ClipboardImageReceiver::chunk(const std::string& transfer_id, const std::string& b64_data) {
        if (id_.empty() || transfer_id != id_)
            return false;
        auto bytes = base64_decode(b64_data);
        if (data_.size() + bytes.size() > expected_) {
            debug::log(WARN, "clipboard image overran its declared size; dropped");
            id_.clear();
            data_.clear();
            return true;
        }
        data_.append(bytes.begin(), bytes.end());
        return true;
    }

    std::string ClipboardImageReceiver::finish(const std::string& transfer_id) {
        if (id_.empty() || transfer_id != id_)
            return {};
        id_.clear();
        std::string png = std::move(data_);
        data_.clear();
        static constexpr std::string_view PNG_SIGNATURE{"\x89PNG\r\n\x1a\n", 8};
        if (png.size() != expected_ || !png.starts_with(PNG_SIGNATURE)) {
            debug::log(WARN, "clipboard image incomplete or not a PNG; dropped");
            return {};
        }
        return png;
    }

    std::string get_runtime_dir() {
        std::filesystem::path base;
        if (const char* xdg_runtime = std::getenv("XDG_RUNTIME_DIR")) {
            base = xdg_runtime;
        } else {
            // login managers create this, but only a login session exports the variable.
            const std::string fallback = "/run/user/" + std::to_string(getuid());
            struct stat st{};
            if (lstat(fallback.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid())
                throw std::runtime_error("XDG_RUNTIME_DIR is not set");
            base = fallback;
        }
        // each flatpak instance gets a private runtime dir, app/<id> is one shared by all of them
        // the host obexd sees it at the same path.
        if (const std::string app_id = flatpak_app_id(); !app_id.empty())
            base /= std::filesystem::path("app") / app_id;
        std::filesystem::path tether_dir = base / "tether";
        if (!std::filesystem::exists(tether_dir)) {
            std::filesystem::create_directories(tether_dir);
            std::filesystem::permissions(
                tether_dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
        }
        return tether_dir.string();
    }

    std::string get_state_dir() {
        std::filesystem::path tether_dir = paths::state_dir();
        if (tether_dir.empty())
            tether_dir = "/tmp/tether";
        std::filesystem::create_directories(tether_dir);
        std::error_code ec;
        std::filesystem::permissions(
            tether_dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec);
        return tether_dir.string();
    }

    void ensure_single_instance() {
        std::string lock_file = get_runtime_dir() + "/tetherd.lock";
        int fd = open(lock_file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0) {
            throw std::system_error(errno, std::system_category(), "Failed to open lock file");
        }

        if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
            if (errno == EWOULDBLOCK) {
                debug::log(ERR, "tetherd is already running.");
                exit(1);
            } else {
                throw std::system_error(errno, std::system_category(), "Failed to lock file");
            }
        }
        // we intentionally leak the fd so the lock is held for the lifetime of the process.
        // lock is automatically released by OS on exit.
    }

} // namespace tether
