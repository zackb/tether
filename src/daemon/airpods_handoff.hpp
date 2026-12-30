#pragma once

#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <tether/bluetooth/airpods.hpp>

namespace tether {

    class MediaControl;

    namespace bluetooth {
        class BluezMonitor;
    }

    // Pauses on ear removal and moves the buds between this machine and other hosts: over AAP
    // ownership when the adapter presents as Apple, otherwise by disconnecting for phone calls.
    class AirPodsHandoff {
    public:
        AirPodsHandoff(bluetooth::BluezMonitor& bluez, MediaControl& media);

        // AirPodsWatcher callbacks, on its worker thread.
        void on_state(const bluetooth::AirPodsState& state);
        void on_stem(bluetooth::StemPress press);

        // MediaControl::watch callback: a player starting here takes the buds.
        void on_local_play(const std::string& player, bool playing);

        void on_streams();

        // The phone's call list changed.
        void on_calls(const nlohmann::json& calls);

        // The BlueZ device set changed: points `airpods` at the connected buds.
        void follow(bluetooth::AirPodsWatcher& airpods);

        // The buds are with the phone until this takes them back, or are on the move.
        bool handed_over() const;

    private:
        struct State;
        std::shared_ptr<State> state_;
    };

} // namespace tether
