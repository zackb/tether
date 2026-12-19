#include "network_suggester.hpp"
#include "notification.hpp"

#include <algorithm>
#include <net/if.h>
#include <tether/bluetooth/config.hpp>
#include <tether/log.hpp>
#include <tether/net_trust.hpp>

namespace tether {

    // missed popup is offered again on a later sighting. "Not now" stops it for good.
    static constexpr auto SUGGEST_AGAIN_AFTER = std::chrono::minutes(5);

    void NetworkSuggester::suggest(int ifindex, const char* trigger) {
        if (lan_scope() != bluetooth::LanScope::Trusted)
            return;
        const auto config = bluetooth::load_config();
        const auto now = std::chrono::steady_clock::now();
        for (const auto& net : lan_networks()) {
            if ((ifindex != 0 && net.ifindex != ifindex) || net.trusted || config.declined_networks.contains(net.key))
                continue;
            const auto last = suggested_.find(net.key);
            if (last != suggested_.end() && now - last->second < SUGGEST_AGAIN_AFTER)
                continue;
            suggested_[net.key] = now;
            // The log is the only prompt a headless or container install gets.
            debug::log(WARN,
                       "Tether is hidden on {}, where a paired device is ({}). To show it there: "
                       "tether --trust-network {} (or tether --lan-scope all)",
                       net.name,
                       trigger,
                       net.key);
            if (notifier_)
                notifier_->notify_network_trust(net.key, net.name);
        }
    }

    void NetworkSuggester::suggest_uplink(const char* trigger) {
        const auto networks = lan_networks();
        const bool any_trusted = std::any_of(networks.begin(), networks.end(), [](const auto& n) { return n.trusted; });
        const std::string uplink = default_route_ifname();
        if (!any_trusted && !uplink.empty())
            suggest(static_cast<int>(if_nametoindex(uplink.c_str())), trigger);
    }

} // namespace tether
