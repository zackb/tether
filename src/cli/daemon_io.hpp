#pragma once

#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <tether/client.hpp>

namespace tether::cli {

    // Asks the daemon something and returns its parsed reply. Logs `failure` and
    // returns nothing when no usable reply comes back.
    std::optional<nlohmann::json> request(Client& client, const nlohmann::json& request, const char* failure);

    // Sends a command whose reply does not matter. Logs and returns false when the
    // daemon cannot be reached.
    bool send_command(Client& client, const nlohmann::json& command);

    // An exit code once the operation has finished, nothing while it goes on.
    using EventFn = std::function<std::optional<int>(const nlohmann::json& event)>;

    // Sends a command whose outcome arrives on the event stream, and passes every
    // event to on_event until it returns an exit code. Logs `closed` if the daemon
    // hangs up first.
    int run_operation(Client& client, const nlohmann::json& command, const char* closed, const EventFn& on_event);

    // The daemon's state, or nothing, logged, when it cannot be read.
    std::optional<nlohmann::json> state_snapshot(Client& client);

} // namespace tether::cli
