#include "scoped_env.hpp"
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <tether/base64.hpp>
#include <tether/crypto.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using json = nlohmann::json;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

    // Real Unix/TLS framing: retain broadcasts that arrive in the same read as a reply.
    class Peer {
    public:
        Peer() = default;
        Peer(const Peer&) = delete;
        Peer& operator=(const Peer&) = delete;
        int fd = -1;
        SSL* ssl = nullptr;
        ~Peer() {
            if (ssl)
                SSL_free(ssl);
            if (fd >= 0)
                close(fd);
        }
        void send(const json& value) {
            const auto bytes = value.dump() + "\n";
            size_t at = 0;
            while (at < bytes.size()) {
                const int n = ssl ? SSL_write(ssl, bytes.data() + at, bytes.size() - at)
                                  : ::send(fd, bytes.data() + at, bytes.size() - at, MSG_NOSIGNAL);
                if (n <= 0)
                    throw std::runtime_error("peer write failed");
                at += n;
            }
        }
        // The next message, skipping plain acknowledgements. Null on timeout.
        json next(std::chrono::milliseconds timeout = 3s) {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            for (;;) {
                const auto reply = line(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()));
                if (!reply)
                    return {};
                if (*reply != "OK" && !reply->empty())
                    return json::parse(*reply);
            }
        }
        // The next line as it arrived, acknowledgements included.
        std::optional<std::string> line(std::chrono::milliseconds timeout = 3s) {
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            for (;;) {
                const auto newline = buffer.find('\n');
                if (newline != std::string::npos) {
                    auto line = buffer.substr(0, newline);
                    buffer.erase(0, newline + 1);
                    return line;
                }
                const auto left =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
                if (left <= 0ms)
                    return std::nullopt;
                pollfd pfd{fd, POLLIN, 0};
                if (!(ssl && SSL_pending(ssl)) && poll(&pfd, 1, left.count()) <= 0)
                    return std::nullopt;
                char bytes[8192];
                const int n = ssl ? SSL_read(ssl, bytes, sizeof(bytes)) : read(fd, bytes, sizeof(bytes));
                if (n <= 0)
                    return std::nullopt;
                buffer.append(bytes, n);
            }
        }
        // Everything answered to `request`, one label per line: "OK", or the reply's command or status.
        // `marker` is a command with a known reply, sent after it to show where the answers end.
        std::string answers(const json& request, const json& marker, const std::string& marker_reply) {
            send(request);
            send(marker);
            std::string out;
            for (;;) {
                const auto reply = line();
                if (!reply)
                    return out + "<timeout>";
                std::string label = *reply;
                if (label != "OK") {
                    const auto parsed = json::parse(*reply);
                    label = parsed.contains("command") ? parsed.at("command").get<std::string>()
                                                       : "status:" + parsed.at("status").get<std::string>();
                }
                if (label == marker_reply)
                    return out;
                out += (out.empty() ? "" : " ") + label;
            }
        }
        json until(const std::string& command) {
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            while (std::chrono::steady_clock::now() < deadline) {
                auto value = next(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()));
                if (value.is_null() || value.value("command", "") == command)
                    return value;
            }
            return {};
        }

    private:
        std::string buffer;
    };

    std::string contents(const fs::path& path) {
        std::ifstream in(path);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    class HeadlessRuntime : public ::testing::Test {
    protected:
        fs::path root;
        std::map<std::string, std::string> env;
        std::vector<pid_t> children;
        uint16_t port = 0;

        void SetUp() override {
            char dir[] = "/tmp/tether-h-XXXXXX";
            ASSERT_NE(mkdtemp(dir), nullptr);
            root = dir;
            for (const auto* name : {"bin", "home", "runtime", "downloads"})
                fs::create_directory(root / name);
            fs::copy_file(TETHERD_TEST_PATH, root / "bin/tetherd");
            fs::copy_file(TETHER_CLI_TEST_PATH, root / "bin/tether");
            env = {{"HOME", (root / "home").string()},
                   {"XDG_CONFIG_HOME", (root / "home/.config").string()},
                   {"XDG_DATA_HOME", (root / "home/.local/share").string()},
                   {"XDG_STATE_HOME", (root / "home/.local/state").string()},
                   {"XDG_RUNTIME_DIR", (root / "runtime").string()},
                   {"XDG_DOWNLOAD_DIR", (root / "downloads").string()},
                   {"DBUS_SESSION_BUS_ADDRESS", "unix:path=" + (root / "bus").string()},
                   {"DBUS_SYSTEM_BUS_ADDRESS", "unix:path=" + (root / "no-system-bus").string()},
                   {"WAYLAND_DISPLAY", ""},
                   {"DISPLAY", ""},
                   {"PATH", "/usr/bin:/bin"},
                   {"TETHER_LOG_STDERR", "1"},
                   {"TETHER_NO_AUTOSTART", "1"}};
        }
        void TearDown() override {
            for (auto it = children.rbegin(); it != children.rend(); ++it) {
                // Each test child owns its process group, including any dialog helpers.
                kill(-*it, SIGKILL);
                int status;
                waitpid(*it, &status, 0);
            }
            fs::remove_all(root);
        }
        pid_t spawn(const std::vector<std::string>& args, const std::string& log = "daemon.log") {
            std::vector<char*> argv;
            for (const auto& arg : args)
                argv.push_back(const_cast<char*>(arg.c_str()));
            argv.push_back(nullptr);
            const auto output = (root / log).string();
            const pid_t pid = fork();
            if (pid == 0) {
                if (setpgid(0, 0) != 0)
                    _exit(126);
                umask(0077);
                for (const auto& [key, value] : env) {
                    if (value.empty())
                        unsetenv(key.c_str());
                    else
                        setenv(key.c_str(), value.c_str(), 1);
                }
                const int fd = open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
                if (fd < 0)
                    _exit(126);
                dup2(fd, STDOUT_FILENO);
                dup2(fd, STDERR_FILENO);
                close(fd);
                execv(argv[0], argv.data());
                _exit(127);
            }
            if (pid < 0)
                throw std::runtime_error("fork failed");
            children.push_back(pid);
            return pid;
        }
        int finish(pid_t pid) {
            int status = 0;
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (std::chrono::steady_clock::now() < deadline) {
                if (waitpid(pid, &status, WNOHANG) == pid) {
                    children.erase(std::find(children.begin(), children.end(), pid));
                    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
                }
                std::this_thread::sleep_for(10ms);
            }
            throw std::runtime_error("child timed out");
        }
        // A free loopback port, so the suite never collides with a running tetherd.
        static uint16_t free_port() {
            int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            socklen_t length = sizeof(address);
            const bool ok = fd >= 0 && bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
                            getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0;
            if (fd >= 0)
                close(fd);
            if (!ok)
                throw std::runtime_error("no free port");
            return ntohs(address.sin_port);
        }

        void start(Peer& local) {
            port = free_port();
            env["TETHER_PORT"] = std::to_string(port);
            spawn({"/usr/bin/dbus-daemon",
                   "--session",
                   "--nofork",
                   "--nopidfile",
                   "--address=" + env["DBUS_SESSION_BUS_ADDRESS"]},
                  "bus.log");
            for (int i = 0; i < 100 && !fs::exists(root / "bus"); ++i)
                std::this_thread::sleep_for(10ms);
            spawn({(root / "bin/tetherd").string()});
            const auto path = (root / "runtime/tether/tetherd.sock").string();
            for (int i = 0; i < 300; ++i) {
                local.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
                sockaddr_un address{};
                address.sun_family = AF_UNIX;
                strcpy(address.sun_path, path.c_str());
                if (connect(local.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
                    // Unix bind precedes TCP startup. Wait for our daemon's event
                    // loop so a port conflict cannot send a test to another daemon.
                    local.send({{"command", "state_snapshot"}});
                    if (local.until("state_snapshot").value("command", "") != "state_snapshot")
                        throw std::runtime_error("daemon did not become ready: " + contents(root / "daemon.log"));
                    return;
                }
                close(local.fd);
                local.fd = -1;
                std::this_thread::sleep_for(10ms);
            }
            throw std::runtime_error("daemon did not start: " + contents(root / "daemon.log"));
        }
        bool port_open() const {
            const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(port);
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            const bool open = connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
            close(fd);
            return open;
        }
        void connect_phone(Peer& phone) {
            // The peer has its own identity; never reuse the daemon's certificate.
            const auto peer_home = (root / "peer").string();
            tether::testing::ScopedEnv home("HOME", peer_home);
            tether::testing::ScopedEnv config("XDG_CONFIG_HOME", peer_home + "/.config");
            tether::Crypto::instance().reset_for_tests();
            ASSERT_TRUE(tether::Crypto::instance().init());
            phone.fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(port);
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            ASSERT_EQ(connect(phone.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
            timeval timeout{3, 0};
            setsockopt(phone.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            setsockopt(phone.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            phone.ssl = SSL_new(tether::Crypto::instance().get_client_context());
            SSL_set_fd(phone.ssl, phone.fd);
            ASSERT_EQ(SSL_connect(phone.ssl), 1);
        }
        void check_pending_pair() {
            Peer local, phone;
            start(local);
            connect_phone(phone);
            phone.send({{"command", "pair_request"}, {"device_name", "test phone"}});
            ASSERT_EQ(phone.until("pair_pending").value("command", ""), "pair_pending");
            EXPECT_TRUE(phone.next(400ms).is_null()) << "a missing GUI must not reject or accept the request";
            phone.send({{"command", "clipboard_set"}, {"content", "not authorized"}});
            EXPECT_EQ(phone.until("error").value("message", ""), "unauthorized");
            local.send({{"command", "state_snapshot"}});
            EXPECT_EQ(local.until("state_snapshot")["pending_pairs"].size(), 1u);
            const auto fp = tether::Crypto::instance().get_my_fingerprint();
            local.send({{"command", "accept_device"}, {"fingerprint", fp}});
            EXPECT_TRUE(local.until("accept_device_result").value("connected", false));
            EXPECT_EQ(phone.until("pair_accepted").value("command", ""), "pair_accepted");
            EXPECT_EQ(json::parse(contents(root / "home/.config/tether/known_hosts.json"))[fp], "test phone");
        }
    };

    TEST_F(HeadlessRuntime, NoWaylandLeavesPairingPendingForExplicitApproval) {
        std::ofstream(root / "bin/tether-dialog")
            << "#!/bin/sh\nprintf invoked > '" << (root / "dialog-invoked").string() << "'\nexit 0\n";
        fs::permissions(root / "bin/tether-dialog", fs::perms::owner_all);
        check_pending_pair();
        EXPECT_FALSE(fs::exists(root / "dialog-invoked"));
    }

    // Computers that are all connected to each other would pass a relayed copy around forever.
    TEST_F(HeadlessRuntime, ClipboardFromAnotherComputerIsNotRelayed) {
        Peer local, sender, other;
        start(local);
        connect_phone(sender);
        sender.send({{"command", "pair_request"}, {"device_name", "sender"}});
        ASSERT_EQ(sender.until("pair_pending").value("command", ""), "pair_pending");
        local.send({{"command", "accept_device"}, {"fingerprint", tether::Crypto::instance().get_my_fingerprint()}});
        ASSERT_EQ(sender.until("pair_accepted").value("command", ""), "pair_accepted");
        connect_phone(other);
        other.send({{"command", "hello"}, {"features", {"clipboard_image"}}});
        ASSERT_EQ(other.until("hello").value("command", ""), "hello");

        const std::string png("\x89PNG\r\n\x1a\n", 8);
        const auto png_data = tether::base64_encode(reinterpret_cast<const unsigned char*>(png.data()), png.size());
        const auto send_image = [&](const char* kind) {
            sender.send({{"command", "file_start"}, {"transfer_id", kind}, {"size", png.size()}, {"clipboard", kind}});
            sender.send({{"command", "file_chunk"}, {"transfer_id", kind}, {"chunk_index", 0}, {"data", png_data}});
            sender.send({{"command", "file_end"}, {"transfer_id", kind}});
            EXPECT_EQ(sender.until("file_status").value("status", ""), "success");
        };
        const auto relayed = [&] {
            return other.answers({{"command", "no_such_command"}}, {{"command", "hello"}}, "hello");
        };

        send_image("updated");
        EXPECT_EQ(relayed(), "OK");
        sender.send({{"command", "clipboard_updated"}, {"content", "text"}});
        EXPECT_EQ(sender.line(), "OK");
        EXPECT_EQ(relayed(), "OK");
        // A phone sends to one computer, which passes it on.
        send_image("set");
        EXPECT_EQ(relayed(), "file_start file_chunk file_end OK");
    }

    // Two daemons acknowledging each other's acknowledgements would never stop.
    TEST_F(HeadlessRuntime, AcknowledgementFromAPeerIsNotAnswered) {
        Peer local, phone;
        start(local);
        connect_phone(phone);
        phone.send({{"command", "pair_request"}, {"device_name", "test phone"}});
        ASSERT_EQ(phone.until("pair_pending").value("command", ""), "pair_pending");
        local.send({{"command", "accept_device"}, {"fingerprint", tether::Crypto::instance().get_my_fingerprint()}});
        ASSERT_EQ(phone.until("pair_accepted").value("command", ""), "pair_accepted");

        ASSERT_EQ(SSL_write(phone.ssl, "OK\n", 3), 3);
        EXPECT_EQ(phone.line(400ms), std::nullopt);
        phone.send({{"command", "clipboard_set"}, {"content", "text"}});
        EXPECT_EQ(phone.line(), "OK");
    }

    TEST_F(HeadlessRuntime, MissingDialogLeavesPairingPendingForExplicitApproval) {
        env["WAYLAND_DISPLAY"] = "missing-wayland";
        check_pending_pair();
    }

    class DialogRejection : public HeadlessRuntime, public ::testing::WithParamInterface<int> {};
    TEST_P(DialogRejection, ExplicitRejectionAndTimeoutAreNotTreatedAsMissingGui) {
        env["WAYLAND_DISPLAY"] = "test-display";
        std::ofstream(root / "bin/tether-dialog") << "#!/bin/sh\nexit " << GetParam() << "\n";
        fs::permissions(root / "bin/tether-dialog", fs::perms::owner_all);
        Peer local, phone;
        start(local);
        connect_phone(phone);
        phone.send({{"command", "pair_request"}, {"device_name", "test phone"}});
        EXPECT_EQ(phone.until("pair_rejected").value("command", ""), "pair_rejected");
        local.send({{"command", "state_snapshot"}});
        EXPECT_TRUE(local.until("state_snapshot")["paired_devices"].empty());
    }
    INSTANTIATE_TEST_SUITE_P(DialogExit, DialogRejection, ::testing::Values(1, 2));

    TEST_F(HeadlessRuntime, CliApprovalSupersedesAnOutstandingDialog) {
        env["WAYLAND_DISPLAY"] = "test-display";
        std::ofstream(root / "bin/tether-dialog") << "#!/bin/sh\nexec sleep 5\n";
        fs::permissions(root / "bin/tether-dialog", fs::perms::owner_all);
        Peer local, phone;
        start(local);
        connect_phone(phone);
        phone.send({{"command", "pair_request"}, {"device_name", "test phone"}});
        ASSERT_EQ(phone.until("pair_pending").value("command", ""), "pair_pending");
        local.send({{"command", "accept_device"}, {"fingerprint", tether::Crypto::instance().get_my_fingerprint()}});
        ASSERT_TRUE(local.until("accept_device_result").value("connected", false));
        EXPECT_EQ(phone.until("pair_accepted").value("command", ""), "pair_accepted");
        EXPECT_TRUE(phone.next(400ms).is_null()) << "the superseded dialog must not reject the accepted peer";
    }

    TEST_F(HeadlessRuntime, ExplicitStderrLoggingDoesNotCreateALogFile) {
        env["XDG_RUNTIME_DIR"] = "/dev/null"; // deterministic startup error, before networking
        EXPECT_NE(finish(spawn({(root / "bin/tetherd").string()})), 0);
        EXPECT_NE(contents(root / "daemon.log").find("Initialization error"), std::string::npos);
        EXPECT_FALSE(fs::exists(root / "home/.local/state/tether/tetherd.log"));
    }

    TEST_F(HeadlessRuntime, DefaultLoggingStillUsesTheStateDirectory) {
        env["XDG_RUNTIME_DIR"] = "/dev/null";
        for (const auto* value : {"", "0", "true"}) {
            env["TETHER_LOG_STDERR"] = value;
            EXPECT_NE(finish(spawn({(root / "bin/tetherd").string()})), 0);
            EXPECT_TRUE(contents(root / "daemon.log").empty());
            EXPECT_NE(contents(root / "home/.local/state/tether/tetherd.log").find("Initialization error"),
                      std::string::npos);
            fs::remove(root / "home/.local/state/tether/tetherd.log");
        }
    }

    TEST_F(HeadlessRuntime, LogIsPrivateAndDropsOneOthersCouldRead) {
        const auto log = root / "home/.local/state/tether/tetherd.log";
        fs::create_directories(log.parent_path());
        fs::permissions(log.parent_path(), fs::perms(0755));
        std::ofstream(log) << "old entry\n";
        fs::permissions(log, fs::perms(0644));
        env["TETHER_LOG_STDERR"] = "";
        Peer local;
        start(local);
        EXPECT_EQ(contents(log).find("old entry"), std::string::npos);
        EXPECT_NE(contents(log).find("tetherd version"), std::string::npos);
        EXPECT_EQ(fs::status(log).permissions(), fs::perms(0600));
        EXPECT_EQ(fs::status(log.parent_path()).permissions(), fs::perms(0700));
    }

    TEST_F(HeadlessRuntime, SmallPrivateLogIsAppendedTo) {
        const auto log = root / "home/.local/state/tether/tetherd.log";
        fs::create_directories(log.parent_path());
        std::ofstream(log) << "old entry\n";
        fs::permissions(log, fs::perms(0600));
        env["TETHER_LOG_STDERR"] = "";
        Peer local;
        start(local);
        EXPECT_EQ(contents(log).find("old entry"), 0u);
        EXPECT_NE(contents(log).find("tetherd version"), std::string::npos);
        EXPECT_FALSE(fs::exists(log.string() + ".1"));
    }

    TEST_F(HeadlessRuntime, OversizedLogRotatesOnlyForTheRunningInstance) {
        const auto log = root / "home/.local/state/tether/tetherd.log";
        const fs::path previous = log.string() + ".1";
        constexpr uintmax_t oversized = 6 * 1024 * 1024;
        fs::create_directories(log.parent_path());
        std::ofstream(log) << "old entry\n";
        fs::permissions(log, fs::perms(0600));
        fs::resize_file(log, oversized);
        env["TETHER_LOG_STDERR"] = "";
        Peer local;
        start(local);
        EXPECT_EQ(fs::file_size(previous), oversized);
        EXPECT_EQ(fs::status(previous).permissions(), fs::perms(0600));
        EXPECT_LT(fs::file_size(log), oversized);

        // A second launch must leave the running daemon's log where it is.
        fs::resize_file(log, oversized + 1);
        EXPECT_NE(finish(spawn({(root / "bin/tetherd").string()}, "second.log")), 0);
        EXPECT_EQ(fs::file_size(previous), oversized);
        EXPECT_GT(fs::file_size(log), oversized);
    }

    TEST_F(HeadlessRuntime, CliAutostartCanBeDisabledWithoutChangingTheDefault) {
        fs::remove(root / "bin/tetherd");
        std::ofstream(root / "bin/tetherd") << "#!/bin/sh\nprintf invoked > '" << (root / "spawned").string() << "'\n";
        fs::permissions(root / "bin/tetherd", fs::perms::owner_all);
        for (const auto* value : {"1", "", "0", "true"}) {
            env["TETHER_NO_AUTOSTART"] = value;
            EXPECT_NE(finish(spawn({(root / "bin/tether").string(), "status"}, "cli.log")), 0);
            EXPECT_EQ(fs::exists(root / "spawned"), std::string(value) != "1") << value;
            fs::remove(root / "spawned");
        }
    }

    TEST_F(HeadlessRuntime, CliSaysWhenNoDaemonIsRunning) {
        const auto cli = (root / "bin/tether").string();
        for (const auto* flag : {"--status", "--bt-devices"}) {
            EXPECT_EQ(finish(spawn({cli, flag}, "cli.log")), 1) << flag;
            EXPECT_NE(contents(root / "cli.log").find("The daemon is not running"), std::string::npos) << flag;
        }
    }

    TEST_F(HeadlessRuntime, CliReportsADaemonThatHangsUp) {
        fs::create_directories(root / "runtime/tether");
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        strcpy(address.sun_path, (root / "runtime/tether/tetherd.sock").c_str());
        Peer daemon;
        daemon.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        ASSERT_EQ(bind(daemon.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
        ASSERT_EQ(listen(daemon.fd, 4), 0);

        // More than the socket buffer holds, so the hang-up lands in the middle of the write.
        std::ofstream(root / "big.txt") << std::string(4 << 20, 'a');
        const auto cli = (root / "bin/tether").string();
        const std::string set = "exec '" + cli + "' --set-clipboard < '" + (root / "big.txt").string() + "'";
        for (const auto& args : {std::vector<std::string>{"/bin/sh", "-c", set},
                                 std::vector<std::string>{cli, "--get-clipboard"},
                                 std::vector<std::string>{cli, "--share-clipboard"}}) {
            const pid_t pid = spawn(args, "cli.log");
            pollfd pfd{daemon.fd, POLLIN, 0};
            ASSERT_EQ(poll(&pfd, 1, 5000), 1) << args.back();
            char byte;
            const int client = accept(daemon.fd, nullptr, nullptr);
            EXPECT_EQ(read(client, &byte, 1), 1);
            close(client);
            EXPECT_EQ(finish(pid), 1) << args.back();
            EXPECT_NE(contents(root / "cli.log").find("Could not reach the"), std::string::npos) << args.back();
        }
    }

    TEST_F(HeadlessRuntime, CliLeavesAnEnabledUnitToSystemd) {
        fs::remove(root / "bin/tetherd");
        std::ofstream(root / "bin/tetherd") << "#!/bin/sh\nprintf invoked > '" << (root / "spawned").string() << "'\n";
        fs::permissions(root / "bin/tetherd", fs::perms::owner_all);
        env["TETHER_NO_AUTOSTART"] = "";
        env["PATH"] = (root / "bin").string() + ":/usr/bin:/bin";
        struct Case {
            int is_enabled, start;
            bool spawns;
        };
        // enabled and started; disabled or masked; enabled but failing to start
        for (const auto& [is_enabled, start, spawns] : {Case{0, 0, false}, Case{1, 0, true}, Case{0, 1, true}}) {
            std::ofstream(root / "bin/systemctl") << "#!/bin/sh\necho \"$*\" >> '" << (root / "systemctl.log").string()
                                                  << "'\ncase \"$3\" in is-enabled) exit " << is_enabled
                                                  << ";; start) exit " << start << ";; esac\nexit 1\n";
            fs::permissions(root / "bin/systemctl", fs::perms::owner_all);
            EXPECT_NE(finish(spawn({(root / "bin/tether").string(), "status"}, "cli.log")), 0);
            EXPECT_EQ(fs::exists(root / "spawned"), spawns) << is_enabled << start;
            EXPECT_EQ(contents(root / "systemctl.log").find("--user --quiet start tetherd.service") !=
                          std::string::npos,
                      is_enabled == 0)
                << is_enabled << start;
            fs::remove(root / "spawned");
            fs::remove(root / "systemctl.log");
        }
    }

    TEST_F(HeadlessRuntime, StatusRejectsWrongRepliesAndAcceptsFirstLineSnapshots) {
        fs::create_directory(root / "runtime/tether");
        const auto path = (root / "runtime/tether/tetherd.sock").string();
        for (const auto& [reply, expected] : std::vector<std::pair<std::string, int>>{
                 {"{\"command\":\"unrelated\"}\n", 1},
                 {"not json\n", 1},
                 {"{\"command\":\"state_snapshot\"}\n{\"command\":\"unrelated\"}\n", 0}}) {
            unlink(path.c_str());
            Peer listener;
            listener.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            strcpy(address.sun_path, path.c_str());
            ASSERT_EQ(bind(listener.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
            ASSERT_EQ(listen(listener.fd, 1), 0);
            auto pid = spawn({(root / "bin/tether").string(), "status"}, "cli.log");
            pollfd ready{listener.fd, POLLIN, 0};
            ASSERT_GT(poll(&ready, 1, 3000), 0);
            Peer client;
            client.fd = accept4(listener.fd, nullptr, nullptr, SOCK_CLOEXEC);
            ASSERT_GE(client.fd, 0);
            EXPECT_EQ(client.next().value("command", ""), "state_snapshot");
            ASSERT_EQ(::send(client.fd, reply.data(), reply.size(), MSG_NOSIGNAL), static_cast<ssize_t>(reply.size()));
            EXPECT_EQ(finish(pid), expected) << reply;
        }
    }

    TEST_F(HeadlessRuntime, StatusReassemblesAFragmentedSnapshot) {
        fs::create_directory(root / "runtime/tether");
        Peer listener;
        listener.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        strcpy(address.sun_path, (root / "runtime/tether/tetherd.sock").c_str());
        ASSERT_EQ(bind(listener.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
        ASSERT_EQ(listen(listener.fd, 1), 0);
        const auto pid = spawn({(root / "bin/tether").string(), "status"}, "cli.log");
        pollfd ready{listener.fd, POLLIN, 0};
        ASSERT_GT(poll(&ready, 1, 3000), 0);
        Peer client;
        client.fd = accept4(listener.fd, nullptr, nullptr, SOCK_CLOEXEC);
        ASSERT_GE(client.fd, 0);
        EXPECT_EQ(client.next().value("command", ""), "state_snapshot");
        const std::string first = "{\"command\":\"state_";
        const std::string last = "snapshot\"}\n";
        ASSERT_EQ(::send(client.fd, first.data(), first.size(), MSG_NOSIGNAL), static_cast<ssize_t>(first.size()));
        std::this_thread::sleep_for(100ms);
        // A broken client may already have closed; finish(pid) is the behavior assertion.
        ::send(client.fd, last.data(), last.size(), MSG_NOSIGNAL);
        EXPECT_EQ(finish(pid), 0);
    }

    TEST_F(HeadlessRuntime, ReceiveEventsDoNotDependOnNotifierInitialization) {
        env["LD_PRELOAD"] = TETHER_NOTIFY_FIXTURE;
        Peer local, phone;
        start(local);
        connect_phone(phone);
        phone.send({{"command", "pair_request"}, {"device_name", "test phone"}});
        ASSERT_EQ(phone.until("pair_pending").value("command", ""), "pair_pending");
        local.send({{"command", "accept_device"}, {"fingerprint", tether::Crypto::instance().get_my_fingerprint()}});
        ASSERT_TRUE(local.until("accept_device_result").value("connected", false));
        ASSERT_EQ(phone.until("pair_accepted").value("command", ""), "pair_accepted");
        local.send({{"command", "subscribe"}});
        ASSERT_EQ(local.until("bt_connection_changed").value("command", ""), "bt_connection_changed");
        phone.send({{"command", "file_start"}, {"filename", "hello.txt"}, {"size", 5}, {"transfer_id", "complete"}});
        phone.send({{"command", "file_chunk"}, {"transfer_id", "complete"}, {"chunk_index", 0}, {"data", "aGVsbG8="}});
        phone.send({{"command", "file_end"}, {"transfer_id", "complete"}});
        const auto received = local.until("file_received");
        ASSERT_FALSE(received.is_null());
        EXPECT_EQ(received["filename"], "hello.txt");
        EXPECT_EQ(received["bytes_written"], 5);
        EXPECT_EQ(contents(root / "downloads/hello.txt"), "hello");
        local.send({{"command", "state_snapshot"}});
        EXPECT_EQ(local.until("state_snapshot")["recent_received_files"].size(), 1u);
        phone.send({{"command", "file_start"}, {"filename", "partial.txt"}, {"size", 5}, {"transfer_id", "partial"}});
        phone.send({{"command", "file_end"}, {"transfer_id", "partial"}});
        EXPECT_TRUE(local.next(200ms).is_null());
        EXPECT_FALSE(fs::exists(root / "downloads/partial.txt"));
    }

    // What each local command answers its sender, with and without its arguments.
    TEST_F(HeadlessRuntime, LocalCommandsAnswerTheirSender) {
        Peer local;
        start(local);
        const json marker{{"command", "protocol_info"}};
        const auto cmd = [](const std::string& name, json args = json::object()) {
            args["command"] = name;
            return args;
        };
        const std::vector<std::pair<json, std::string>> cases = {
            {cmd("unsubscribe"), "unsubscribed"},
            {cmd("state_snapshot"), "state_snapshot"},
            {cmd("bt_status"), "bt_status"},
            {cmd("bt_scan"), "OK"},
            {cmd("bt_airpods"), "bt_airpods"},
            {cmd("bt_airpods_enable", {{"enabled", false}}), ""},
            {cmd("bt_airpods_enable"), "OK"},
            {cmd("bt_airpods_auto_connect", {{"enabled", false}}), ""},
            {cmd("bt_airpods_auto_connect"), "OK"},
            {cmd("bt_airpods_handoff", {{"enabled", false}}), ""},
            {cmd("bt_airpods_handoff"), "OK"},
            {cmd("bt_airpods_pause", {{"mode", "never"}}), ""},
            {cmd("bt_airpods_pause", {{"mode", 1}}), "OK"},
            {cmd("bt_airpods_pause"), "OK"},
            {cmd("bt_airpods_mode", {{"mode", "anc"}}), "bt_airpods_mode_result"},
            {cmd("bt_airpods_mode", {{"mode", "loud"}}), "bt_airpods_mode_result"},
            {cmd("bt_airpods_mode"), "OK"},
            {cmd("bt_list_devices"), "bt_devices"},
            {cmd("bt_pair", {{"address", "00:00:00:00:00:00"}}), "OK"},
            {cmd("bt_pair"), "OK"},
            {cmd("bt_pair_confirm", {{"accept", true}}), "OK"},
            {cmd("bt_unpair", {{"address", "00:00:00:00:00:00"}}), "OK"},
            {cmd("bt_unpair"), "OK"},
            {cmd("bt_airpods_connect", {{"address", "00:00:00:00:00:00"}}), "OK"},
            {cmd("bt_airpods_connect"), "OK"},
            {cmd("bt_set_device", {{"address", ""}}), "OK"},
            {cmd("bt_set_device"), "OK"},
            {cmd("bt_list_threads"), "bt_threads"},
            {cmd("bt_list_contacts"), "bt_contacts"},
            {cmd("bt_list_contacts", {{"query", "a"}, {"limit", 5}}), "bt_contacts"},
            {cmd("bt_list_messages", {{"thread", "tel:1"}}), "bt_messages"},
            {cmd("bt_list_messages"), "OK"},
            {cmd("bt_mark_read", {{"handle", "x"}}), "OK"},
            {cmd("bt_mark_read", {{"handles", {"x", 1}}}), "OK"},
            {cmd("bt_mark_read"), "OK"},
            {cmd("bt_remove_thread", {{"thread", "tel:1"}, {"before", 1}}), "OK"},
            {cmd("bt_remove_thread"), "OK"},
            {cmd("bt_send_message", {{"thread", "tel:1"}, {"body", "hi"}}), "OK"},
            {cmd("bt_send_message", {{"thread", "tel:1"}}), "OK"},
            {cmd("bt_solicit"), "OK"},
            {cmd("bt_set_ancs"), "OK"},
            {cmd("bt_set_adapter"), "OK"},
            {cmd("bt_set_enabled"), "OK"},
            {cmd("bt_set_ancs_content"), "OK"},
            {cmd("bt_set_app_icons"), "OK"},
            {cmd("bt_set_calls"), "OK"},
            {cmd("bt_set_lock_on_away"), "OK"},
            {cmd("bt_set_yield_when_inactive"), "OK"},
            {cmd("bt_set_contacts_by_last_name"), "OK"},
            {cmd("bt_set_phone_audio", {{"route", "auto"}}), "OK"},
            {cmd("bt_hold", {{"profile", "map"}}), "OK"},
            {cmd("bt_hold"), "OK"},
            {cmd("set_desktop_popups"), "OK"},
            {cmd("set_popup_previews"), "OK"},
            {cmd("set_dismiss_clears_phone"), "OK"},
            {cmd("set_mark_read_on_phone"), "OK"},
            {cmd("set_clipboard_auto_share"), "OK"},
            {cmd("set_lan_scope", {{"scope", "trusted"}}), "OK"},
            {cmd("trust_network", {{"key", "if:none"}}), "OK"},
            {cmd("untrust_network", {{"key", "if:none"}}), "OK"},
            {cmd("decline_network", {{"key", "if:none"}}), "OK"},
            {cmd("trust_network"), "OK"},
            {cmd("set_hide_unknown_senders"), "OK"},
            {cmd("bt_mute_app", {{"app_id", "a.b"}}), "OK"},
            {cmd("bt_mute_app"), "OK"},
            {cmd("bt_list_calls"), "bt_calls"},
            {cmd("bt_list_call_history"), "bt_call_history"},
            {cmd("bt_call_dial", {{"number", "1"}}), "bt_call_result"},
            {cmd("bt_call_dial"), "OK"},
            {cmd("bt_call_action", {{"action", "answer"}}), "bt_call_result"},
            {cmd("bt_call_action"), "OK"},
            {cmd("bt_call_tones", {{"tones", "1"}}), "bt_call_result"},
            {cmd("bt_call_tones"), "OK"},
            {cmd("bt_set_retention", {{"retention", "plaintext"}}), "OK"},
            {cmd("bt_set_retention"), "OK"},
            {cmd("bt_list_notifications"), "bt_notifications"},
            {cmd("bt_notification_action", {{"uid", 1}}), "OK"},
            {cmd("bt_notification_action"), "OK"},
            {cmd("bt_clear_notifications"), "OK"},
            {cmd("bt_connection"), "bt_connection_changed"},
            {cmd("bt_diagnostics"), "bt_diagnostics"},
            {cmd("clipboard_set", {{"content", "x"}}), "OK"},
            {cmd("clipboard_set"), "OK"},
            {cmd("clipboard_get"), "clipboard_content"},
            // The shared text is broadcast to every session, the sender included.
            {cmd("clipboard_send"), "clipboard_updated clipboard_content"},
            {cmd("new_otp", {{"otp", "123456"}}), "status:ok"},
            {cmd("new_otp", {{"otp", 123456}}), "status:ok"},
            {cmd("new_otp"), "OK"},
            {cmd("request_otp"), "otp_available"},
            {cmd("consume_otp"), "status:ok"},
            {cmd("file_start", {{"transfer_id", "t"}}), "error"},
            {cmd("file_chunk", {{"transfer_id", "t"}, {"target", "f"}}), "error"},
            {cmd("file_end", {{"transfer_id", "t"}}), "error"},
            {cmd("accept_device", {{"fingerprint", ""}}), "accept_device_result"},
            {cmd("accept_device"), "OK"},
            {cmd("forget_device", {{"fingerprint", "f"}}), "forget_device_result"},
            {cmd("forget_device"), "OK"},
            {cmd("pair_request", {{"host", ""}}), "OK"},
            {cmd("pair_request"), "OK"},
            {cmd("send_file", {{"path", "/nonexistent"}}), ""},
            {cmd("send_file"), "OK"},
            {cmd("discover"), "OK"},
            {cmd("no_such_command"), "OK"},
            {cmd(""), "OK"},
            {json{{"command", 1}}, "OK"},
            {json{{"content", "x"}}, "OK"},
            {json(5), "OK"},
            {json::array({"command"}), "OK"},
        };
        for (const auto& [request, expected] : cases)
            EXPECT_EQ(local.answers(request, marker, "protocol_info"), expected) << request.dump();
        EXPECT_EQ(local.answers(marker, cmd("bt_status"), "bt_status"), "protocol_info");
    }

    // Each setting lands in its own bt_status field, and a request without a value takes that setting's default.
    TEST_F(HeadlessRuntime, SettingsCommandsStoreTheirOwnField) {
        Peer local;
        start(local);
        struct Setting {
            const char* command;
            const char* field;
            std::optional<bool> when_missing;
        };
        const auto status = [&] {
            local.send({{"command", "bt_status"}});
            return local.until("bt_status");
        };
        for (const auto& [command, field, when_missing] : {
                 Setting{"bt_airpods_enable", "airpods_enabled", {}},
                 Setting{"bt_airpods_auto_connect", "airpods_auto_connect", {}},
                 Setting{"bt_airpods_handoff", "airpods_handoff", {}},
                 Setting{"bt_set_ancs", "ancs_enabled", true},
                 Setting{"bt_set_ancs_content", "ancs_content_enabled", true},
                 Setting{"bt_set_app_icons", "app_icons_enabled", false},
                 Setting{"bt_set_calls", "calls_enabled", false},
                 Setting{"bt_set_contacts_by_last_name", "contacts_by_last_name", false},
                 Setting{"bt_set_enabled", "enabled", true},
                 Setting{"bt_set_lock_on_away", "lock_on_away", false},
                 Setting{"bt_set_yield_when_inactive", "yield_when_inactive", false},
                 Setting{"set_clipboard_auto_share", "clipboard_auto_share", true},
                 Setting{"set_desktop_popups", "desktop_popups_enabled", true},
                 Setting{"set_dismiss_clears_phone", "dismiss_clears_phone", true},
                 Setting{"set_mark_read_on_phone", "mark_read_on_phone", true},
                 Setting{"set_hide_unknown_senders", "hide_unknown_senders", false},
                 Setting{"set_popup_previews", "popup_previews_enabled", true},
             }) {
            for (const bool value : {true, false, true}) {
                auto expected = status();
                expected[field] = value;
                local.send({{"command", command}, {"enabled", value}});
                EXPECT_EQ(status(), expected) << command << " " << value;
            }
            if (!when_missing)
                continue;
            local.send({{"command", command}, {"enabled", !*when_missing}});
            local.send({{"command", command}});
            EXPECT_EQ(status()[field], *when_missing) << command;
        }

        local.send({{"command", "bt_airpods_pause"}, {"mode", "one-removed"}});
        EXPECT_EQ(status()["airpods_pause"], "one-removed");
        local.send({{"command", "bt_set_adapter"}, {"adapter", "hci7"}});
        EXPECT_EQ(status()["adapter"], "hci7");
        local.send({{"command", "bt_set_retention"}, {"retention", "plaintext"}});
        EXPECT_EQ(status()["retention"], "plaintext");
        local.send({{"command", "bt_mute_app"}, {"app_id", "a.b"}, {"app_name", "App"}});
        EXPECT_EQ(status()["muted_apps"], json::array({{{"app_id", "a.b"}, {"app_name", "App"}}}));
        local.send({{"command", "trust_network"}, {"key", "if:none"}});
        EXPECT_EQ(status()["trusted_networks"], json::array({{{"key", "if:none"}, {"name", "if:none"}}}));
        local.send({{"command", "bt_set_lock_on_away"}, {"enabled", true}, {"grace_seconds", 0}});
        EXPECT_EQ(status()["lock_away_seconds"], 1);
    }

    TEST_F(HeadlessRuntime, PairedPeerCommandsAnswerTheirSender) {
        Peer local, phone;
        start(local);
        connect_phone(phone);
        EXPECT_EQ(phone.answers({{"command", "hello"}}, {{"command", "pair_request"}}, "pair_pending"), "error");
        local.send({{"command", "accept_device"}, {"fingerprint", tether::Crypto::instance().get_my_fingerprint()}});
        ASSERT_TRUE(local.until("accept_device_result").value("connected", false));
        ASSERT_EQ(phone.until("pair_accepted").value("command", ""), "pair_accepted");

        const json marker{{"command", "clipboard_get"}};
        const std::string png("\x89PNG\r\n\x1a\n", 8);
        const auto png_data = tether::base64_encode(reinterpret_cast<const unsigned char*>(png.data()), png.size());
        const std::vector<std::pair<json, std::string>> cases = {
            {{{"command", "hello"}, {"features", {"clipboard_image"}}, {"device", "tablet"}}, "hello"},
            {{{"command", "hello"}, {"features", "x"}}, "hello"},
            {{{"command", "clipboard_set"}, {"content", "x"}}, "OK"},
            {{{"command", "clipboard_set"}}, "OK"},
            {{{"command", "clipboard_updated"}}, "OK"},
            {{{"command", "clipboard_updated"}, {"content", 5}}, "OK"},
            {{{"command", "open_url"}, {"content", "file:///etc/passwd"}}, "OK"},
            {{{"command", "open_url"}}, "OK"},
            {{{"command", "new_otp"}, {"otp", "123456"}}, "status:ok"},
            {{{"command", "new_otp"}}, "OK"},
            {{{"command", "file_start"}, {"transfer_id", "a"}, {"filename", "a.txt"}, {"size", 5}}, "OK"},
            {{{"command", "file_chunk"}, {"transfer_id", "a"}, {"chunk_index", 0}, {"data", "aGVsbG8="}}, "OK"},
            {{{"command", "file_end"}, {"transfer_id", "a"}}, "file_status"},
            {{{"command", "file_end"}, {"transfer_id", "never started"}}, "file_status"},
            {{{"command", "file_start"}}, "OK"},
            {{{"command", "file_end"}}, "OK"},
            {{{"command", "bt_status"}}, "OK"},
            {{{"command", "no_such_command"}}, "OK"},
            {{{"command", 1}}, "OK"},
            {json(5), "OK"},
        };
        for (const auto& [request, expected] : cases)
            EXPECT_EQ(phone.answers(request, marker, "clipboard_content"), expected) << request.dump();

        // Text copied on another computer lands here; an empty clipboard there does not clear this one.
        for (const char* copied : {"from another computer", ""}) {
            phone.send({{"command", "clipboard_updated"}, {"content", copied}});
            phone.send(marker);
            EXPECT_EQ(phone.until("clipboard_content").value("content", ""), "from another computer");
        }

        // An image tagged for the clipboard goes there, not to Downloads, and comes back as an image.
        phone.send({{"command", "file_start"}, {"transfer_id", "i"}, {"size", png.size()}, {"clipboard", "updated"}});
        phone.send({{"command", "file_chunk"}, {"transfer_id", "i"}, {"chunk_index", 0}, {"data", png_data}});
        phone.send({{"command", "file_end"}, {"transfer_id", "i"}});
        EXPECT_EQ(phone.until("file_status").value("status", ""), "success");
        EXPECT_EQ(phone.answers(marker, {{"command", "new_otp"}, {"otp", "1"}}, "status:ok"),
                  "file_start file_chunk file_end");

        EXPECT_EQ(contents(root / "downloads/a.txt"), "hello");
        local.send({{"command", "state_snapshot"}});
        const auto clients = local.until("state_snapshot")["connected_clients"];
        ASSERT_EQ(clients.size(), 1u);
        EXPECT_EQ(clients[0]["device"], "phone") << "a hello without a device is a phone";
        EXPECT_EQ(clients[0]["paired"], true);

        // Forgetting a peer ends its session.
        local.send({{"command", "forget_device"}, {"fingerprint", clients[0]["fingerprint"]}});
        EXPECT_TRUE(local.until("forget_device_result").value("forgotten", false));
        EXPECT_FALSE(phone.line().has_value());
    }

    TEST_F(HeadlessRuntime, LanScopeOffNeverOpensThePort) {
        env["TETHER_LAN_SCOPE"] = "off";
        Peer local;
        start(local);
        EXPECT_FALSE(port_open());
        local.send({{"command", "bt_status"}});
        EXPECT_EQ(local.until("bt_status")["lan_scope"], "off");
        EXPECT_EQ(contents(root / "daemon.log").find("TcpServer listening"), std::string::npos);

        local.send({{"command", "subscribe"}});
        local.send({{"command", "pair_request"}, {"host", "127.0.0.1"}, {"port", 1}});
        EXPECT_EQ(local.until("pair_rejected").value("reason", ""), "lan_off");
    }

    TEST_F(HeadlessRuntime, LanScopeSwitchesTheListenerLive) {
        Peer local, phone;
        start(local);
        connect_phone(phone);
        local.send({{"command", "accept_device"}, {"fingerprint", tether::Crypto::instance().get_my_fingerprint()}});
        ASSERT_TRUE(local.until("accept_device_result").value("connected", false));
        local.send({{"command", "subscribe"}});

        local.send({{"command", "set_lan_scope"}, {"scope", "off"}});
        EXPECT_EQ(local.until("client_disconnected").value("command", ""), "client_disconnected");
        EXPECT_EQ(local.until("bt_status")["lan_scope"], "off");
        EXPECT_FALSE(port_open());

        local.send({{"command", "set_lan_scope"}, {"scope", "trusted"}});
        // A change can broadcast bt_status more than once, so skip any left over from "off".
        json status;
        do
            status = local.until("bt_status");
        while (status.value("lan_scope", "") == "off");
        EXPECT_EQ(status.value("lan_scope", ""), "trusted");
        EXPECT_TRUE(port_open());
    }

} // namespace
