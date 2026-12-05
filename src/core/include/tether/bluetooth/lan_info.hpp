#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace tether::bluetooth {

    class BluezMonitor;

    inline constexpr const char* UUID_TETHER_LAN_SERVICE = "ba7a69f7-bf0f-4c09-8c73-cf4ee9afb5b5";
    inline constexpr const char* UUID_TETHER_LAN_INFO = "ba7a69f7-bf0f-4c09-8c73-cf4ee9afb5b6";

    // Doorbell for a phone that is bonded but has no open TCP session (iOS suspends the app when it leaves the
    // foreground). Notifying it wakes the app, which then connects over the network as usual. No data rides on it.
    // Value `{"v":1,"seq":N,"k":"clip"}` when the clipboard may be shared, or `{"v":1,"seq":N,"k":"file","to":"<fp>"}`
    // when files wait for the phone whose fingerprint starts with `to`.
    inline constexpr const char* UUID_TETHER_RING = "ba7a69f7-bf0f-4c09-8c73-cf4ee9afb5b7";
    inline constexpr const char* RING_CLIPBOARD = "clip";
    inline constexpr const char* RING_FILE = "file";
    // Hex characters of the target fingerprint a file ring carries: enough to tell phones apart, and short enough
    // that a ring fits one notification at the ATT MTU iOS negotiates (185).
    inline constexpr size_t RING_TO_CHARS = 16;

    // ATT caps an attribute value at 512 bytes.
    inline constexpr size_t LAN_INFO_MAX_BYTES = 512;

    // The doorbell's value for ring number `seq`; `to` is cut to RING_TO_CHARS.
    std::string encode_ring(uint64_t seq, const std::string& kind, const std::string& to = "");

    // This host's addresses as "ip/prefix": trusted interfaces that are up, without loopback
    // or IPv6 link-local, IPv4 first.
    std::vector<std::string> lan_addresses();

    // The characteristic value: compact JSON, addresses dropped from the tail until it fits.
    std::string encode_lan_info(const std::string& name,
                                uint16_t port,
                                const std::string& fingerprint,
                                std::vector<std::string> addresses);

    struct LanInfoState;

    // GATT service that tells a bonded phone where tetherd listens, for networks that block
    // mDNS. Lives on the monitor's thread; re-registers whenever bluetoothd comes back.
    class LanInfoService {
    public:
        LanInfoService(BluezMonitor& monitor, std::string name, uint16_t port, std::string fingerprint);
        ~LanInfoService();

        LanInfoService(const LanInfoService&) = delete;
        LanInfoService& operator=(const LanInfoService&) = delete;

        // Moves the registration to this adapter; empty withdraws it. Cheap when unchanged.
        void set_adapter(const std::string& adapter_path);

        // called on the monitor's thread each time the bonded phone reads the value
        void set_read_handler(std::function<void()> handler);

        // called on the monitor's thread when a phone subscribes to the doorbell or the last one leaves
        void set_ring_subscription_handler(std::function<void(bool)> handler);

        // Notifies subscribed phones. Any thread.
        void ring(const std::string& kind, const std::string& to = "");

        // Whether a phone is subscribed to the doorbell. Any thread.
        bool ring_subscribed() const;

    private:
        BluezMonitor& monitor_;
        std::string adapter_;
        std::unique_ptr<LanInfoState> state_;
    };

} // namespace tether::bluetooth
