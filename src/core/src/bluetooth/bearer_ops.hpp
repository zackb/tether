#pragma once

#include "dbus_util.hpp"
#include "tether/bluetooth/bearer_supervisor.hpp"
#include "tether/bluetooth/monitor.hpp"

#include <functional>
#include <gio/gio.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace tether::bluetooth {

    // Bearer operations backed by BlueZ on the system bus.
    class BluezBearerOps : public BearerOps {
    public:
        BluezBearerOps(BluezMonitor& monitor, std::string address)
            : monitor_(monitor), address_(normalize_address(std::move(address))) {}

        void set_address(const std::string& address) { address_ = normalize_address(address); }

        bool device_present() const override;
        bool device_paired() const override;
        bool classic_connected() const override;
        bool le_bearer_available() const override;
        bool le_connected() const override;
        uint64_t le_link_drops() const override;
        std::string preferred_bearer() const override;
        void set_preferred_bearer(const std::string& bearer) override;
        ConnectResult connect_classic(std::string& err) override;
        bool le_connect_outstanding() const override;
        void set_telephony_probe(std::function<bool()> probe) { telephony_probe_ = std::move(probe); }

        bool telephony_present() const override;
        bool disconnect_classic(std::string& err) override;
        bool solicitation_on_air() const override;

        // Issued asynchronously and never abandoned: a synchronous call that
        // times out leaves BlueZ still connecting, and the next attempt then
        // collides with it forever.
        ConnectResult connect_le(std::string& err) override;

    private:
        // Outlives the ops object: a reply can land after the supervised
        // device is torn down and replaced.
        struct LeConnect {
            mutable std::mutex mutex;
            bool pending = false;
            std::string error;
            bool bearer_connect_missing = false;
        };
        std::shared_ptr<LeConnect> le_ = std::make_shared<LeConnect>();

        static void on_le_connected(GObject* source, GAsyncResult* result, gpointer user_data);

        std::optional<Device> lookup() const;

        // A BR/EDR reconnect sets ServicesResolved again while the stale ANCS
        // Notifying flag survives, so the inferred LE link is confirmed with a read.
        bool link_up(const Device& device) const;

        bool call(const std::string& path, const char* iface, const char* method, std::string& err);

        BluezMonitor& monitor_;
        std::string address_;
        std::function<bool()> telephony_probe_;
    };

} // namespace tether::bluetooth
