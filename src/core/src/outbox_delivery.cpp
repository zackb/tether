#include "net_internal.hpp"
#include "tether/bluetooth/lan_info.hpp"
#include "tether/client.hpp"
#include "tether/crypto.hpp"
#include "tether/net.hpp"

#include <filesystem>
#include <tether/i18n.hpp>
#include <thread>

namespace tether {

    static Outbox g_outbox;

    static std::string file_name(const std::string& path) { return std::filesystem::path(path).filename().string(); }

    static std::string send_result_text(bool sent, const std::string& path, const std::string& err) {
        return sent ? tr_format(_("Sent {}"), file_name(path))
                    : tr_format(_("Send failed: {}"), err.empty() ? _("unknown error") : err);
    }

    // The absent phone a send_file should wait for, or empty to fail it as before. Waiting needs a phone on the
    // doorbell to wake; with no target named it needs exactly one paired device to be unambiguous.
    static std::string outbox_target(const std::string& target) {
        if (!doorbell_subscribed() || peer_connected(target))
            return {};
        try {
            const auto known = nlohmann::json::parse(Crypto::instance().get_known_hosts_dump());
            if (!target.empty())
                return known.contains(target) ? target : std::string{};
            if (known.size() == 1)
                return known.begin().key();
        } catch (...) {
        }
        return {};
    }

    static void report_queued_send(bool success, const std::string& message, const std::string& operation_id) {
        nlohmann::json event{{"command", "queued_file_sent"}, {"success", success}, {"message", message}};
        set_operation_id(event, operation_id);
        broadcast_local_event(event.dump());
    }

    static void expire_outbox() {
        for (const auto& [fingerprint, entry] : g_outbox.expire()) {
            // TRANSLATORS: {} is a file name.
            report_queued_send(false,
                               tr_format(_("{} was not delivered: the phone did not wake."), file_name(entry.path)),
                               entry.operation_id);
        }
    }

    static void queue_file(const std::string& path, const std::string& operation_id, const std::string& fingerprint) {
        g_outbox.push(fingerprint, {path, operation_id, Outbox::Clock::now()});
        ring_doorbell(bluetooth::RING_FILE, fingerprint);
        std::string device = lookup_known_host_name(fingerprint);
        if (device.empty())
            device = _("the phone");
        nlohmann::json event{{"command", "file_send_complete"}, {"success", true}, {"queued", true}};
        set_operation_id(event, operation_id);
        // TRANSLATORS: {0} is a file name, {1} a device name.
        event["message"] = tr_format(_("Queued {0}: it will arrive when {1} wakes."), file_name(path), device);
        broadcast_local_event(event.dump());
    }

    void send_file_to_phone(const std::string& path, const std::string& operation_id, const std::string& target) {
        expire_outbox();
        if (const std::string waiting_for = outbox_target(target); !waiting_for.empty()) {
            queue_file(path, operation_id, waiting_for);
            return;
        }
        std::thread([path, operation_id, target]() {
            std::string err;
            Client local;
            bool sent = false;
            if (local.connect("", 0)) // connects correctly via unix socket
                sent = local.send_file(path, err, target);
            else
                err = _("Could not reach the Tether daemon.");
            nlohmann::json event{{"command", "file_send_complete"}, {"success", sent}};
            set_operation_id(event, operation_id);
            event["message"] = send_result_text(sent, path, err);
            broadcast_local_event(event.dump());
        }).detach();
    }

    std::vector<Outbox::Entry> take_waiting_files(const std::string& fingerprint) {
        expire_outbox();
        return g_outbox.take(fingerprint);
    }

    void flush_outbox(const std::string& fingerprint, std::vector<Outbox::Entry> entries) {
        std::thread([fingerprint, entries = std::move(entries)]() mutable {
            for (size_t i = 0; i < entries.size(); ++i) {
                const auto& entry = entries[i];
                std::string err;
                Client local;
                const bool ok = local.connect("", 0) && local.send_file(entry.path, err, fingerprint);
                if (!ok && !peer_connected(fingerprint)) {
                    g_outbox.requeue_front(fingerprint, {entries.begin() + i, entries.end()});
                    return;
                }
                report_queued_send(ok, send_result_text(ok, entry.path, err), entry.operation_id);
            }
        }).detach();
    }

} // namespace tether
