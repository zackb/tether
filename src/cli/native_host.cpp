#include "commands.hpp"

#include <atomic>
#include <csignal>
#include <iostream>
#include <string>
#include <tether/log.hpp>
#include <thread>
#include <vector>

namespace tether::cli {

    int run_native_host(Client& client, const Args&) {
        debug::log(INFO, "Starting Native Messaging Host loop...\n");

        // When the browser tears down the port, stdout becomes a closed pipe. Ignore
        // SIGPIPE so a write to it fails gracefully.
        signal(SIGPIPE, SIG_IGN);

        // Subscribe to daemon broadcast events
        client.send("{\"command\":\"subscribe\"}\n");

        std::atomic<bool> running{true};

        // read asynchronous events/responses from tetherd and send to browser
        std::thread reader_thread([&]() {
            std::string buffer;
            char buf[8192];
            while (running) {
                ssize_t n = client.read(buf, sizeof(buf));
                if (n <= 0) {
                    running = false;
                    break;
                }
                buffer.append(buf, n);

                size_t pos;
                while ((pos = buffer.find('\n')) != std::string::npos) {
                    std::string msg = buffer.substr(0, pos);
                    buffer.erase(0, pos + 1);

                    if (msg.empty())
                        continue;

                    uint32_t out_length = msg.length();
                    std::cout.write(reinterpret_cast<const char*>(&out_length), sizeof(out_length));
                    std::cout.write(msg.data(), out_length);
                    std::cout.flush();
                    // Browser pipe closed: stop cleanly instead of spinning on a dead fd.
                    if (!std::cout) {
                        running = false;
                        break;
                    }
                }
            }
        });

        // main thread reads commands from browser and forwards to tetherd
        while (running) {
            uint32_t length = 0;
            if (!std::cin.read(reinterpret_cast<char*>(&length), sizeof(length))) {
                running = false;
                break;
            }

            if (length == 0 || length > 10 * 1024 * 1024) {
                running = false;
                break;
            }

            std::vector<char> buffer(length);
            if (!std::cin.read(buffer.data(), length)) {
                running = false;
                break;
            }

            std::string payload(buffer.begin(), buffer.end());
            if (payload.empty() || payload.back() != '\n') {
                payload += "\n";
            }

            if (!client.send(payload)) {
                running = false;
                break;
            }
        }

        client.disconnect(); // unblock reader thread
        if (reader_thread.joinable()) {
            reader_thread.join();
        }
        return 0;
    }

} // namespace tether::cli
