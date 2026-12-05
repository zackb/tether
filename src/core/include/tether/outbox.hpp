#pragma once

#include <chrono>
#include <cstddef>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace tether {

    // Files waiting for a phone that has no session (iOS suspends the app). The doorbell wakes the phone, it
    // connects, and its hello takes what is queued for it. Memory only: a daemon restart forgets the queue.
    class Outbox {
    public:
        using Clock = std::chrono::steady_clock;

        struct Entry {
            std::string path;
            std::string operation_id;
            Clock::time_point queued_at;
        };

        explicit Outbox(std::chrono::seconds ttl = std::chrono::hours(24)) : ttl_(ttl) {}

        void push(const std::string& fingerprint, Entry entry);

        // Removes and returns everything queued for `fingerprint`, oldest first.
        std::vector<Entry> take(const std::string& fingerprint);

        // Puts entries a flush could not deliver back at the front, in order.
        void requeue_front(const std::string& fingerprint, std::vector<Entry> entries);

        // Removes and returns entries older than the TTL.
        std::vector<std::pair<std::string, Entry>> expire(Clock::time_point now = Clock::now());

        size_t size(const std::string& fingerprint) const;

    private:
        std::chrono::seconds ttl_;
        mutable std::mutex mutex_;
        std::map<std::string, std::deque<Entry>> queues_;
    };

} // namespace tether
