#include <tether/core.hpp>
#include <tether/version.hpp>

#include <unistd.h>

namespace tether {

    std::string get_version() { return TETHER_VERSION; }

    std::string local_hostname() {
        char name[256] = {};
        gethostname(name, sizeof(name) - 1);
        return name;
    }

    std::string dump_lossy(const nlohmann::json& j) {
        return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    }

} // namespace tether
