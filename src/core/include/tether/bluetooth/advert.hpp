#pragma once

#include <gio/gio.h>
#include <memory>
#include <string>

namespace tether::bluetooth {

    // How long BlueZ keeps the solicitation on air before retiring it and calling
    // Release. iOS needs it running long enough to notice.
    inline constexpr int ANCS_ADVERT_TIMEOUT_SECONDS = 180;

    // Apple QA1931: 20 ms for at least the first 30 s, then one of its listed
    // intervals. 760 ms is the fastest of whole milliseconds.
    inline constexpr guint32 ANCS_ADVERT_FAST_INTERVAL_MS = 20;
    inline constexpr guint32 ANCS_ADVERT_SLOW_INTERVAL_MS = 760;
    inline constexpr int ANCS_ADVERT_FAST_SECONDS = 30;

    struct AdvertState;

    // Broadcasts an LE advertisement soliciting the ANCS service.
    class AncsAdvertisement {
    public:
        AncsAdvertisement(GDBusConnection* connection,
                          std::string adapter_path,
                          guint32 interval_ms = ANCS_ADVERT_FAST_INTERVAL_MS,
                          guint16 timeout_seconds = ANCS_ADVERT_TIMEOUT_SECONDS);
        ~AncsAdvertisement();

        AncsAdvertisement(const AncsAdvertisement&) = delete;
        AncsAdvertisement& operator=(const AncsAdvertisement&) = delete;

        // Registration is two-phase, and the phases must run on different threads.
        bool export_object();
        bool register_with_bluez(std::string* error = nullptr);
        void unregister_with_bluez();
        void unexport_object();

        bool active() const;
        guint32 interval_ms() const;

    private:
        std::unique_ptr<AdvertState> state_;
    };

} // namespace tether::bluetooth
