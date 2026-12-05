#include "tether/outbox.hpp"

namespace tether {

    void Outbox::push(const std::string& fingerprint, Entry entry) {
        std::lock_guard<std::mutex> lock(mutex_);
        queues_[fingerprint].push_back(std::move(entry));
    }

    std::vector<Outbox::Entry> Outbox::take(const std::string& fingerprint) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = queues_.find(fingerprint);
        if (it == queues_.end())
            return {};
        std::vector<Entry> out(std::make_move_iterator(it->second.begin()), std::make_move_iterator(it->second.end()));
        queues_.erase(it);
        return out;
    }

    void Outbox::requeue_front(const std::string& fingerprint, std::vector<Entry> entries) {
        if (entries.empty())
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        auto& queue = queues_[fingerprint];
        queue.insert(queue.begin(), std::make_move_iterator(entries.begin()), std::make_move_iterator(entries.end()));
    }

    std::vector<std::pair<std::string, Outbox::Entry>> Outbox::expire(Clock::time_point now) {
        std::vector<std::pair<std::string, Entry>> expired;
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = queues_.begin(); it != queues_.end();) {
            auto& queue = it->second;
            while (!queue.empty() && now - queue.front().queued_at >= ttl_) {
                expired.emplace_back(it->first, std::move(queue.front()));
                queue.pop_front();
            }
            it = queue.empty() ? queues_.erase(it) : std::next(it);
        }
        return expired;
    }

    size_t Outbox::size(const std::string& fingerprint) const {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = queues_.find(fingerprint);
        return it == queues_.end() ? 0 : it->second.size();
    }

} // namespace tether
