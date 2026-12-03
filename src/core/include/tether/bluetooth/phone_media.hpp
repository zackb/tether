#pragma once

#include <memory>

namespace tether::bluetooth {

    class BluezMonitor;

    // Exposes the configured phone's AVRCP player on the desktop session bus.
    class PhoneMedia {
    public:
        explicit PhoneMedia(BluezMonitor& bluez);
        ~PhoneMedia();

        // Called at startup and when BlueZ or the configured phone changes.
        void update();
        void stop();

    private:
        struct State;
        std::unique_ptr<State> state_;
    };

} // namespace tether::bluetooth
