#include "tether/audio.hpp"
#include "strings.hpp"

#include <tether/log.hpp>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <glib.h>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <poll.h>
#include <set>
#include <sstream>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace tether::audio {

    namespace {

        constexpr int POLL_INTERVAL_MS = 200;
        // A paused player stops feeding its sink in tens of milliseconds.
        constexpr int SINK_QUIET_POLL_MS = 25;
        // How long a card takes to report a profile it was switched to.
        constexpr int PROFILE_WAIT_MS = 1500;
        // One program starting to play is several events.
        constexpr int STREAM_SETTLE_MS = 500;
        constexpr int SUBSCRIBE_RETRY_MS = 5000;

        // Bounded, because pactl can wait forever on a server that is itself waiting on
        // BlueZ mid profile change. In the C locale, because pactl translates the labels parsed here.
        // `ok` reports whether pactl ran and succeeded.
        std::string run(const char* command, bool* ok = nullptr) {
            gchar* out = nullptr;
            gint status = 0;
            GError* error = nullptr;
            if (ok)
                *ok = false;
            const std::string bounded = std::string("timeout 5 env LC_ALL=C ") + command;
            if (!g_spawn_command_line_sync(bounded.c_str(), &out, nullptr, &status, &error)) {
                g_clear_error(&error);
                g_free(out);
                return {};
            }
            std::string text = out ? out : "";
            g_free(out);
            if (status != 0)
                return {};
            if (ok)
                *ok = true;
            return text;
        }

        std::string card_name(const std::string& address) {
            const std::string name = "bluez_card." + sink_prefix(address).substr(sizeof("bluez_output.") - 1);
            const std::string listed = name_in(run("pactl list short cards"), name);
            return listed.empty() ? name : listed;
        }

        bool card_reaches(const std::string& card, const std::string& profile) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(PROFILE_WAIT_MS);
            while (std::chrono::steady_clock::now() < deadline) {
                if (active_profile_in(run("pactl list cards"), card) == profile)
                    return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(POLL_INTERVAL_MS));
            }
            return false;
        }

        // Names by index from a `pactl list short` listing.
        std::map<std::string, std::string> names_by_index(const std::string& listing) {
            std::map<std::string, std::string> names;
            std::istringstream lines(listing);
            for (std::string line; std::getline(lines, line);) {
                std::istringstream fields(line);
                std::string index, name;
                if (std::getline(fields, index, '\t') && std::getline(fields, name, '\t'))
                    names[index] = name;
            }
            return names;
        }

        // The programs behind the streams of a JSON listing whose device, under `key`, passes `wanted`.
        std::set<std::string> programs_on(const std::string& streams,
                                          const char* key,
                                          const std::string& devices,
                                          const std::function<bool(const std::string&)>& wanted) {
            std::set<std::string> programs;
            const auto names = names_by_index(devices);
            const auto list = nlohmann::json::parse(streams, nullptr, false);
            if (!list.is_array())
                return programs;
            for (const auto& stream : list) {
                if (!stream.contains(key) || !stream.contains("properties"))
                    continue;
                const auto device = names.find(stream[key].dump());
                const auto& properties = stream["properties"];
                if (device == names.end() || !wanted(device->second) || !properties.is_object())
                    continue;
                const auto program = properties.find("application.process.binary");
                if (program != properties.end() && program->is_string())
                    programs.insert(program->get<std::string>());
            }
            return programs;
        }

    } // namespace

    std::string sink_prefix(const std::string& address) {
        std::string name = "bluez_output.";
        for (char c : address)
            name.push_back(c == ':' ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        return name;
    }

    std::string default_sink() { return trim(run("pactl get-default-sink")); }

    std::string bluez_sink(const std::string& address) {
        if (address.empty())
            return {};
        return name_in(run("pactl list short sinks"), sink_prefix(address));
    }

    std::string name_in(const std::string& listing, const std::string& prefix) {
        std::istringstream lines(listing);
        for (std::string line; std::getline(lines, line);) {
            // index<TAB>name<TAB>driver...
            const size_t first = line.find('\t');
            if (first == std::string::npos)
                continue;
            const size_t second = line.find('\t', first + 1);
            const std::string name = line.substr(first + 1, second - first - 1);
            std::string plain = name;
            std::replace(plain.begin(), plain.end(), ':', '_');
            if (plain.rfind(prefix, 0) == 0)
                return name;
        }
        return {};
    }

    std::string call_app_in(const std::string& source_outputs,
                            const std::string& sources,
                            const std::string& sink_inputs,
                            const std::string& sinks,
                            const std::string& address) {
        // A monitor is what a visualizer or screen recorder captures, not a microphone.
        const auto recording = programs_on(
            source_outputs, "source", sources, [](const std::string& name) { return !name.ends_with(".monitor"); });
        const std::string sink = name_in(sinks, sink_prefix(address));
        if (recording.empty() || sink.empty())
            return {};
        for (const auto& program :
             programs_on(sink_inputs, "sink", sinks, [&](const std::string& name) { return name == sink; })) {
            if (program != "pipewire" && recording.contains(program))
                return program;
        }
        return {};
    }

    std::string call_app(const std::string& address) {
        if (address.empty())
            return {};
        const std::string recording = run("pactl --format=json list source-outputs");
        if (trim(recording).size() <= 2)
            return {};
        return call_app_in(recording,
                           run("pactl list short sources"),
                           run("pactl --format=json list sink-inputs"),
                           run("pactl list short sinks"),
                           address);
    }

    StreamWatch::StreamWatch(std::function<void()> on_change)
        : on_change_(std::move(on_change)), stop_fd_(eventfd(0, EFD_CLOEXEC)), thread_([this] { run(); }) {}

    StreamWatch::~StreamWatch() {
        eventfd_write(stop_fd_, 1);
        thread_.join();
        close(stop_fd_);
    }

    void StreamWatch::run() {
        using clock = std::chrono::steady_clock;
        for (;;) {
            // The event names are translated.
            gchar** env = g_environ_setenv(g_get_environ(), "LC_ALL", "C", TRUE);
            const gchar* argv[] = {"pactl", "subscribe", nullptr};
            GPid pid = 0;
            int out = -1;
            GError* error = nullptr;
            const bool started = g_spawn_async_with_pipes(
                nullptr,
                const_cast<gchar**>(argv),
                env,
                static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDERR_TO_DEV_NULL),
                nullptr,
                nullptr,
                &pid,
                nullptr,
                &out,
                nullptr,
                &error);
            g_strfreev(env);
            if (!started) {
                debug::log(DEBUG, "audio: cannot watch streams: {}", error->message);
                g_clear_error(&error);
                return;
            }

            bool stopping = false;
            std::string text;
            std::optional<clock::time_point> due;
            for (;;) {
                int timeout = -1;
                if (due) {
                    const auto left = std::chrono::ceil<std::chrono::milliseconds>(*due - clock::now());
                    timeout = std::max(0, static_cast<int>(left.count()));
                }
                pollfd fds[] = {{stop_fd_, POLLIN, 0}, {out, POLLIN, 0}};
                const int ready = poll(fds, 2, timeout);
                if (ready < 0 && errno != EINTR)
                    break;
                if (ready > 0 && fds[0].revents) {
                    stopping = true;
                    break;
                }
                if (due && clock::now() >= *due) {
                    due.reset();
                    on_change_();
                    continue;
                }
                if (ready <= 0 || !fds[1].revents)
                    continue;
                char buffer[4096];
                const ssize_t size = read(out, buffer, sizeof(buffer));
                if (size <= 0)
                    break;
                text.append(buffer, static_cast<size_t>(size));
                const size_t end = text.rfind('\n');
                if (end == std::string::npos)
                    continue;
                const std::string_view lines = std::string_view(text).substr(0, end);
                if (!due && (lines.find("source-output") != lines.npos || lines.find("sink-input") != lines.npos))
                    due = clock::now() + std::chrono::milliseconds(STREAM_SETTLE_MS);
                text.erase(0, end + 1);
            }
            close(out);
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
            g_spawn_close_pid(pid);
            pollfd stop{stop_fd_, POLLIN, 0};
            if (stopping || poll(&stop, 1, SUBSCRIBE_RETRY_MS) > 0)
                return;
        }
    }

    bool set_default_sink(const std::string& name) {
        if (name.empty())
            return false;
        bool ok = false;
        run(("pactl set-default-sink " + name).c_str(), &ok);
        return ok;
    }

    bool restore_default_sink(const std::string& address, int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            const std::string sink = bluez_sink(address);
            if (!sink.empty()) {
                if (default_sink() != sink)
                    set_default_sink(sink);
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(POLL_INTERVAL_MS));
        }
        debug::log(DEBUG, "audio: no sink for {} within {}ms", address, timeout_ms);
        return false;
    }

    bool sink_quiet(const std::string& sink, int timeout_ms) {
        if (sink.empty())
            return true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (true) {
            bool running = false;
            std::istringstream lines(run("pactl list short sinks"));
            for (std::string line; std::getline(lines, line);) {
                if (line.find(sink) == std::string::npos)
                    continue;
                // index<TAB>name<TAB>driver<TAB>format<TAB>rate<TAB>state
                running = line.rfind("RUNNING") != std::string::npos;
                break;
            }
            if (!running)
                return true;
            if (std::chrono::steady_clock::now() >= deadline)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(SINK_QUIET_POLL_MS));
        }
        debug::log(DEBUG, "audio: {} still running after {}ms", sink, timeout_ms);
        return false;
    }

    std::string active_profile_in(const std::string& cards, const std::string& card) {
        constexpr std::string_view ACTIVE = "Active Profile: ";
        bool in_card = false;
        std::istringstream lines(cards);
        for (std::string line; std::getline(lines, line);) {
            const std::string text = trim(line);
            if (text.rfind("Card #", 0) == 0)
                in_card = false;
            else if (text == "Name: " + card)
                in_card = true;
            else if (in_card && text.rfind(ACTIVE, 0) == 0)
                return text.substr(ACTIVE.size());
        }
        return {};
    }

    std::string volume_in(const std::string& text) {
        // "Volume: front-left: 45877 /  70% / -9.29 dB,   front-right: 45877 /  70% / -9.29 dB"
        std::string out;
        std::istringstream channels(text.substr(0, text.find('\n')));
        for (std::string channel; std::getline(channels, channel, ',');) {
            const size_t colon = channel.rfind(':');
            if (colon == std::string::npos)
                return {};
            const std::string raw = trim(channel.substr(colon + 1, channel.find('/', colon) - colon - 1));
            if (raw.empty() || raw.find_first_not_of("0123456789") != std::string::npos)
                return {};
            out += (out.empty() ? "" : " ") + raw;
        }
        return out;
    }

    std::string release_bluez_card(const std::string& address) {
        if (address.empty())
            return {};
        const std::string card = card_name(address);
        const std::string profile = active_profile_in(run("pactl list cards"), card);
        // Only the playback profile: a headset profile is carrying a call here.
        if (profile.rfind("a2dp", 0) != 0)
            return {};
        bool ok = false;
        run(("pactl set-card-profile " + card + " off").c_str(), &ok);
        if (!ok)
            return {};
        // Gone before it can be rebuilt: switching straight back on can keep the old sink.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(PROFILE_WAIT_MS);
        while (!bluez_sink(address).empty() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(POLL_INTERVAL_MS));
        return profile;
    }

    bool revive_bluez_card(const std::string& address) {
        const std::string card = card_name(address);
        if (active_profile_in(run("pactl list cards"), card) != "off")
            return false;
        debug::log(INFO, "audio: {} came back with its profile off; switching A2DP on", card);
        return restore_bluez_card(address, "a2dp-sink");
    }

    bool restore_bluez_card(const std::string& address, const std::string& profile) {
        if (address.empty() || profile.empty())
            return false;
        const std::string card = card_name(address);
        // pactl can report success while the card stays off, so the result is read back.
        for (int attempt = 0; attempt < 2; ++attempt) {
            run(("pactl set-card-profile " + card + " " + profile).c_str());
            if (card_reaches(card, profile))
                return true;
        }
        return false;
    }

    std::string sink_volume(const std::string& sink) {
        if (sink.empty())
            return {};
        return volume_in(run(("pactl get-sink-volume " + sink).c_str()));
    }

    bool set_sink_volume(const std::string& sink, const std::string& volume) {
        if (sink.empty() || volume.empty())
            return false;
        // A sink created moments ago can have its volume overwritten as hardware volume settles.
        for (int attempt = 0; attempt < 2; ++attempt) {
            run(("pactl set-sink-volume " + sink + " " + volume).c_str());
            if (sink_volume(sink) == volume)
                return true;
        }
        return false;
    }

} // namespace tether::audio
