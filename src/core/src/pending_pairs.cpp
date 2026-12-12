#include "net_internal.hpp"
#include "tether/net.hpp"

#include <ctime>
#include <fstream>

namespace tether {

    // How long an unanswered pairing request stays offerable.
    static constexpr int64_t PENDING_PAIR_TTL_SECONDS = 3600;

    void save_pending_pairs(const nlohmann::json& pending) {
        std::ofstream ofs(get_runtime_dir() + "/pending_pairs.json");
        ofs << pending.dump(4);
    }

    nlohmann::json prune_pending_pairs(const nlohmann::json& raw, int64_t now) {
        nlohmann::json live = nlohmann::json::object();
        if (!raw.is_object())
            return live;

        for (const auto& [fingerprint, value] : raw.items()) {
            if (value.is_string()) {
                live[fingerprint] = {{"name", value.get<std::string>()}, {"ts", now}};
                continue;
            }
            if (!value.is_object() || !value.contains("name"))
                continue;
            if (now - value.value("ts", static_cast<int64_t>(0)) > PENDING_PAIR_TTL_SECONDS)
                continue;
            live[fingerprint] = value;
        }
        return live;
    }

    // Expired entries are dropped on read rather than on a timer.
    nlohmann::json load_pending_pairs() {
        std::ifstream ifs(get_runtime_dir() + "/pending_pairs.json");
        if (!ifs.is_open())
            return nlohmann::json::object();

        nlohmann::json raw;
        try {
            raw = nlohmann::json::parse(ifs);
        } catch (...) {
            return nlohmann::json::object();
        }
        ifs.close();

        nlohmann::json live = prune_pending_pairs(raw, static_cast<int64_t>(std::time(nullptr)));
        if (live.size() != raw.size() || live != raw)
            save_pending_pairs(live);
        return live;
    }

    std::string pending_pair_name(const nlohmann::json& pending, const std::string& fingerprint) {
        if (!pending.contains(fingerprint))
            return "";
        return pending[fingerprint].value("name", "");
    }

    // A request that was answered, or whose peer has gone, is not pending.
    void erase_pending_pair(const std::string& fingerprint) {
        auto pending = load_pending_pairs();
        if (!pending.contains(fingerprint))
            return;
        pending.erase(fingerprint);
        save_pending_pairs(pending);
    }

} // namespace tether
