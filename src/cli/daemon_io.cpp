#include "daemon_io.hpp"

#include <stdexcept>
#include <string>
#include <tether/core.hpp>
#include <tether/i18n.hpp>
#include <tether/log.hpp>

namespace tether::cli {

    namespace {

        // The daemon answers one request at a time here, but be strict about it: parse
        // the first line only, so a stray broadcast cannot turn into a parse error.
        nlohmann::json parse_first_line(const std::string& response) {
            const auto newline = response.find('\n');
            return nlohmann::json::parse(newline == std::string::npos ? response : response.substr(0, newline));
        }

        nlohmann::json read_state_snapshot(Client& client) {
            if (!client.send("{\"command\":\"state_snapshot\"}\n"))
                throw std::runtime_error("Could not request state_snapshot");
            // Unix sockets are streams: a healthy daemon's reply can span several reads.
            // Keep the existing first-line handling, but bound an unframed/malformed reply
            // in both size and time, so a daemon that stalls mid-reply fails fast instead
            // of hanging the CLI forever.
            constexpr size_t max_reply_bytes = 1024 * 1024;
            constexpr int read_timeout_ms = 5000;
            std::string response;
            char buffer[4096];
            while (response.find('\n') == std::string::npos) {
                if (!client.wait_readable(read_timeout_ms))
                    throw std::runtime_error("Timed out waiting for state_snapshot");
                const ssize_t n = client.read(buffer, sizeof(buffer));
                if (n <= 0 || response.size() + static_cast<size_t>(n) > max_reply_bytes)
                    throw std::runtime_error("Incomplete or oversized state_snapshot");
                response.append(buffer, static_cast<size_t>(n));
            }
            auto snapshot = parse_first_line(response);
            if (!snapshot.is_object() || snapshot.value("command", "") != "state_snapshot")
                throw std::runtime_error("Expected a state_snapshot reply");
            return snapshot;
        }

    } // namespace

    std::optional<nlohmann::json> request(Client& client, const nlohmann::json& request, const char* failure) {
        try {
            return nlohmann::json::parse(client.send_and_wait(dump_lossy(request) + "\n"));
        } catch (const std::exception&) {
            debug::log(ERR, failure);
            return std::nullopt;
        }
    }

    bool send_command(Client& client, const nlohmann::json& command) {
        if (client.send(dump_lossy(command) + "\n"))
            return true;
        debug::log(ERR, _("Could not reach the daemon.\n"));
        return false;
    }

    int run_operation(Client& client, const nlohmann::json& command, const char* closed, const EventFn& on_event) {
        client.send("{\"command\":\"subscribe\"}\n");
        if (!send_command(client, command))
            return 1;

        std::string buffer;
        char buf[8192];
        while (true) {
            const ssize_t n = client.read(buf, sizeof(buf));
            if (n <= 0) {
                debug::log(ERR, closed);
                return 1;
            }
            buffer.append(buf, n);

            size_t pos;
            while ((pos = buffer.find('\n')) != std::string::npos) {
                const std::string line = buffer.substr(0, pos);
                buffer.erase(0, pos + 1);

                nlohmann::json event;
                try {
                    event = nlohmann::json::parse(line);
                } catch (const std::exception&) {
                    continue;
                }
                if (const auto exit_code = on_event(event))
                    return *exit_code;
            }
        }
    }

    std::optional<nlohmann::json> state_snapshot(Client& client) {
        try {
            return read_state_snapshot(client);
        } catch (const std::exception&) {
            debug::log(ERR, _("Could not read the daemon's state.\n"));
            return std::nullopt;
        }
    }

} // namespace tether::cli
