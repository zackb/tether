#include "net_internal.hpp"
#include "tether/log.hpp"
#include "tether/net.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace tether {

    UnixServer::UnixServer(EpollEventLoop& loop, TcpServer& tcp_server) : loop_(loop), tcp_server_(tcp_server) {
        socket_path_ = get_runtime_dir() + "/tetherd.sock";
    }

    UnixServer::~UnixServer() { stop(); }

    bool UnixServer::start() {
        server_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (server_fd_ < 0) {
            debug::log(ERR, "Failed to create unix socket");
            return false;
        }

        // Set non-blocking
        int flags = fcntl(server_fd_, F_GETFL, 0);
        fcntl(server_fd_, F_SETFL, flags | O_NONBLOCK);

        unlink(socket_path_.c_str());

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        // sun_path is 108 bytes. strncpy would silently truncate a longer path and we
        // would end up listening somewhere nobody is looking.
        if (socket_path_.size() >= sizeof(addr.sun_path)) {
            debug::log(ERR,
                       "Socket path too long ({} bytes, max {}): {}",
                       socket_path_.size(),
                       sizeof(addr.sun_path) - 1,
                       socket_path_);
            return false;
        }
        std::strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);

        if (bind(server_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            debug::log(ERR, "Failed to bind unix socket: {}", std::strerror(errno));
            return false;
        }

        if (listen(server_fd_, SOMAXCONN) < 0) {
            debug::log(ERR, "Failed to listen on unix socket");
            return false;
        }

        loop_.addFd(server_fd_, [this](int fd) { handle_accept(fd); });
        debug::log(INFO, "UnixServer listening on {}", socket_path_);
        return true;
    }

    void UnixServer::stop() {
        if (server_fd_ >= 0) {
            loop_.removeFd(server_fd_);
            close(server_fd_);
            server_fd_ = -1;
            unlink(socket_path_.c_str());
        }

        // Clean up any remaining clients
        std::vector<int> client_fds;
        for (auto const& [fd, _] : client_buffers_) {
            client_fds.push_back(fd);
        }
        for (int fd : client_fds)
            drop_client(fd);
    }

    void UnixServer::handle_accept(int fd) {
        int client_fd = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                debug::log(ERR, "UnixServer accept error: {}", std::strerror(errno));
            }
            return;
        }

        // Set non-blocking
        int flags = fcntl(client_fd, F_GETFL, 0);
        fcntl(client_fd, F_SETFL, flags | O_NONBLOCK);

        // Register client for broadcasts
        register_client_fd(client_fd);
        loop_.addFd(client_fd, [this](int cfd) { handle_client(cfd); });
        debug::log(INFO, "UnixServer: New connection (fd: {})", client_fd);
    }

    void UnixServer::drop_client(int client_fd) {
        client_buffers_.erase(client_fd);
        unregister_client_fd(client_fd);
        loop_.removeFd(client_fd);
        close(client_fd);
    }

    void UnixServer::handle_client(int client_fd) {
        // 64k buffer sizes for chunks
        char buf[65536];
        const ssize_t n = read(client_fd, buf, sizeof(buf));
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (n <= 0) {
            debug::log(INFO, "UnixServer: Client disconnected (fd: {})", client_fd);
            drop_client(client_fd);
            return;
        }

        std::string& buffer = client_buffers_[client_fd];
        buffer.append(buf, n);
        if (buffer.size() > MAX_CLIENT_BUFFER_BYTES) {
            debug::log(ERR, "UnixServer: client {} sent an unframed stream; dropping it", client_fd);
            drop_client(client_fd);
            return;
        }

        size_t start = 0;
        size_t pos;
        while ((pos = buffer.find('\n', start)) != std::string::npos) {
            const std::string line = buffer.substr(start, pos - start);
            start = pos + 1;

            Reply reply = Reply::Ok;
            try {
                reply = run_unix_command(client_fd, line, tcp_server_);
            } catch (...) {
            }
            if (reply == Reply::Ok)
                write_plain_packet(client_fd, "OK\n");
        }
        buffer.erase(0, start); // compact once per read, not once per message
    }

} // namespace tether
