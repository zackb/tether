#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace tether::bluetooth {

    class BluezMonitor;

    // Weaker than this, the buds are likely in another room.
    inline constexpr int16_t WEAR_MIN_RSSI = -72;
    inline constexpr std::chrono::seconds WEAR_MIN_INTERVAL{30};
    // How long the buds must keep reporting "not worn" to count as taken out.
    inline constexpr std::chrono::seconds WEAR_OUT_AFTER{2};

    enum class WearAction {
        None,
        // The first signal only says where the buds already are.
        First,
        // The buds have just been put in.
        Connect,
        // As Connect, but out of reach, or at an unknown distance.
        Weak,
        // As Connect, but too soon after the last one.
        TooSoon,
        TakenOut,
    };

    // Follows one pair from "no bud worn" to "any bud worn". Both buds report the state of the pair, so one wear
    // arrives several times, and an old report can follow a new one.
    class WearTracker {
    public:
        WearAction on_advert(bool worn, std::optional<int16_t> rssi, std::chrono::steady_clock::time_point now);

    private:
        std::optional<bool> worn_;
        // The first "not worn" since the last "worn".
        std::optional<std::chrono::steady_clock::time_point> out_since_;
        std::optional<std::chrono::steady_clock::time_point> connect_at_;
    };

    // What else is going on when the buds are put in.
    struct WearContext {
        bool connected = false;
        // This computer hung up on them, and they have not been in the case since.
        bool disconnected_here = false;
        // They were given to the phone, and that handoff takes them back itself.
        bool handed_over = false;
        bool phone_call = false;
        // Pairing or scanning.
        bool adapter_busy = false;
    };

    // Why buds that were just put in are not connected, for the log; null to connect them.
    const char* connect_refusal(const WearContext& context);

    // org.bluez.Device1.Disconnected when this computer ended the link.
    inline constexpr const char* REASON_LOCAL = "org.bluez.Reason.Local";

    struct AirPodsNearbyState;

    // Listens passively for AirPods that are not connected here and reports when they are put in. Only pairs whose
    // identity key is stored are recognised. Lives on the monitor's thread.
    class AirPodsNearby {
    public:
        // `on_put_in` gets the pair's address, on the monitor's thread.
        AirPodsNearby(BluezMonitor& monitor, std::function<void(const std::string& address)> on_put_in);
        ~AirPodsNearby();

        AirPodsNearby(const AirPodsNearby&) = delete;
        AirPodsNearby& operator=(const AirPodsNearby&) = delete;

        // Listens on this adapter for the pairs with these addresses; none stops. Cheap when unchanged.
        void watch(const std::string& adapter_path, const std::vector<std::string>& buds);

    private:
        BluezMonitor& monitor_;
        std::string adapter_;
        std::vector<std::string> buds_;
        std::unique_ptr<AirPodsNearbyState> state_;
    };

} // namespace tether::bluetooth
