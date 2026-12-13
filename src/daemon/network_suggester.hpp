#pragma once

#include <chrono>
#include <map>
#include <string>

namespace tether {

    class DesktopNotifier;

    // Offers to show Tether on a network it is hidden on, once a paired device turns up there.
    // Event loop thread only.
    class NetworkSuggester {
    public:
        // Without one, the offer is only logged.
        void set_notifier(DesktopNotifier* notifier) { notifier_ = notifier; }

        // Offers the untrusted networks on this interface, or on every interface when `ifindex` is 0.
        // `trigger` says in the log what prompted it.
        void suggest(int ifindex, const char* trigger);

        // Offers the network the default route uses, unless a trusted one is already up.
        void suggest_uplink(const char* trigger);

    private:
        DesktopNotifier* notifier_ = nullptr;
        // When each network was last offered, by its key.
        std::map<std::string, std::chrono::steady_clock::time_point> suggested_;
    };

} // namespace tether
