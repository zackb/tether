#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace tether {

    std::string get_version();

    std::string local_hostname();

    // Serializes text that may hold invalid UTF-8, replacing the bad bytes. Plain dump() throws on them.
    std::string dump_lossy(const nlohmann::json& j);

} // namespace tether
