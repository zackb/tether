#include "airpods_handoff.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <tether/audio.hpp>
#include <tether/bluetooth/config.hpp>
#include <tether/bluetooth/monitor.hpp>
#include <tether/bluetooth/pairing.hpp>
#include <tether/log.hpp>
#include <tether/mpris.hpp>
#include <tether/net.hpp>
#include <thread>

namespace tether {

    namespace {
        // How long to let the phone finish with the buds before reclaiming them.
        constexpr int HANDOFF_SETTLE_SECONDS = 2;
        constexpr int HANDOFF_RECLAIM_ATTEMPTS = 3;
        // How long to wait for the buds' sink to come back before resuming anything.
        constexpr int SINK_RETURN_TIMEOUT_MS = 8000;
        // MPRIS pause, how long to let the player actually stop feeding sink before switching the card off under it.
        constexpr int SINK_QUIET_TIMEOUT_MS = 300;
        // After a rebuilt Bluetooth sink reappears, time for the audio server to move streams back onto it.
        constexpr int SINK_SETTLE_SECONDS = 1;
        // How long to leave a card that stayed off before switching it on again.
        constexpr int CARD_RETRY_SECONDS = 4;
    } // namespace

    // Shared with the detached handoff threads, which keep it alive.
    struct AirPodsHandoff::State : std::enable_shared_from_this<State> {
        State(bluetooth::BluezMonitor& bluez, MediaControl& media) : bluez(bluez), media(media) {}

        bluetooth::BluezMonitor& bluez;
        MediaControl& media;

        // Handing the buds to the other host and taking them back after.
        mutable std::mutex mutex;
        std::string released;
        bool busy = false;
        bool own_output = false;
        std::string profile;
        std::string volume;

        // Set when the controller presents itself as Apple hardware, which is what makes
        // the buds offer ownership to this machine instead of only to the phone.
        std::atomic<bool> native_handoff{false};

        // A program here has a call in the buds.
        std::atomic<bool> in_call{false};

        // Last state seen by on_state; watcher thread only.
        struct {
            bluetooth::EarState ear;
            std::optional<bool> owns;
        } prev;

        // The buds follow() last saw connected, so the profile check runs on the connect edge.
        std::string airpods_at;

        bool holding_buds() const {
            std::lock_guard<std::mutex> lock(mutex);
            return !released.empty();
        }

        void reclaim(bool for_play);
        void run_ownership(const bluetooth::AirPodsState& state);
    };

    // Takes the buds back on its own thread; the caller has set `busy`. `for_play` is a player that
    // just started here, which the caller has paused: it takes the buds over from whoever holds them
    // and resumes once the sink is back.
    void AirPodsHandoff::State::reclaim(bool for_play) {
        std::thread([self = shared_from_this(), for_play] {
            std::string address;
            std::string profile;
            std::string volume;
            bool ours = false;
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                address = self->released;
                profile = self->profile;
                volume = self->volume;
                ours = self->own_output;
            }

            auto* airpods = bluetooth::g_airpods;
            bool reclaimed = airpods && (for_play || !airpods->state().peer_busy());
            if (reclaimed && for_play)
                airpods->take_over();
            else if (reclaimed)
                airpods->set_ownership(true);

            // Buds given up without taking the card down only need the claim.
            bool sink_back = true;
            if (reclaimed && !address.empty()) {
                if (profile.empty())
                    profile = audio::release_bluez_card(address);
                if (!profile.empty()) {
                    sink_back = audio::restore_bluez_card(address, profile);
                    if (!sink_back && !airpods->state().peer_busy()) {
                        std::this_thread::sleep_for(std::chrono::seconds(CARD_RETRY_SECONDS));
                        if (!airpods->state().peer_busy())
                            sink_back = audio::restore_bluez_card(address, profile);
                    }
                    if (!sink_back)
                        debug::log(WARN, "airpods: the Bluetooth card for {} did not return to {}", address, profile);
                }
                if (sink_back && ours)
                    sink_back = audio::restore_default_sink(address, SINK_RETURN_TIMEOUT_MS);
                if (sink_back && !profile.empty())
                    std::this_thread::sleep_for(std::chrono::seconds(SINK_SETTLE_SECONDS));
                // other host can take the buds again while the sink is being rebuilt
                if (!profile.empty() && airpods->state().peer_busy()) {
                    reclaimed = false;
                    if (const std::string again = audio::release_bluez_card(address); !again.empty())
                        profile = again;
                    airpods->set_ownership(false);
                } else {
                    if (!volume.empty() && !audio::set_sink_volume(audio::bluez_sink(address), volume))
                        debug::log(WARN, "airpods: could not restore the volume on the new sink for {}", address);
                    debug::log(sink_back ? INFO : WARN,
                               sink_back ? "airpods: took the buds back"
                                         : "airpods: took the buds back, but their sink did not return");
                }
            }
            if (!reclaimed)
                debug::log(INFO, "airpods: the other host is playing through the buds again; leaving them to it");
            else if (g_media && sink_back)
                g_media->resume();
            else if (g_media)
                // Resuming without the sink would play through the speakers.
                g_media->forget();

            {
                std::lock_guard<std::mutex> lock(self->mutex);
                if (reclaimed) {
                    self->released.clear();
                    self->profile.clear();
                    self->volume.clear();
                } else {
                    self->profile = profile;
                }
                self->busy = false;
            }
            if (bluetooth::g_airpods)
                self->run_ownership(bluetooth::g_airpods->state());
        }).detach();
    }

    // Apple's own handoff: ownership moves over AAP with the link left up, driven by what the other
    // hosts report through the buds. Runs on the AirPods worker, the MPRIS watcher and the end of each
    // handoff thread, so deciding and marking busy is one step.
    void AirPodsHandoff::State::run_ownership(const bluetooth::AirPodsState& state) {
        const auto config = bluetooth::load_config();

        std::string target;
        auto action = bluetooth::HandoffAction::None;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (busy || !bluetooth::g_airpods)
                return;
            const bool released_now = !released.empty();
            target = released_now ? released : state.address;
            if (target.empty())
                return;
            action = bluetooth::ownership_action(
                state.peer_busy(), released_now, config.airpods_handoff && config.airpods_enabled);
            if (action == bluetooth::HandoffAction::None)
                return;
            busy = true;
            if (action == bluetooth::HandoffAction::Release)
                released = target;
        }

        if (action == bluetooth::HandoffAction::Reclaim) {
            reclaim(false);
            return;
        }

        // Pause first: a card switched off under a playing stream sends it to the speakers.
        const bool streaming = state.local_audio;
        std::thread([self = shared_from_this(), target, streaming] {
            const size_t paused = g_media ? g_media->pause() : 0;
            const std::string sink = audio::bluez_sink(target);
            const bool ours = !sink.empty() && audio::default_sink() == sink;
            const std::string volume = audio::sink_volume(sink);
            const bool held = streaming || paused > 0 || (g_media && g_media->holding());
            if (held)
                audio::sink_quiet(sink, SINK_QUIET_TIMEOUT_MS);
            const std::string profile = held ? audio::release_bluez_card(target) : std::string{};
            if (bluetooth::g_airpods)
                bluetooth::g_airpods->set_ownership(false);
            debug::log(INFO,
                       "airpods: gave the buds to the other host (paused {}, card {}, volume {})",
                       paused,
                       profile.empty() ? "left alone" : profile + " -> off",
                       volume.empty() ? "unknown" : volume);
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                self->own_output = ours;
                self->volume = volume;
                self->profile = profile;
                self->busy = false;
            }
            if (bluetooth::g_airpods)
                self->run_ownership(bluetooth::g_airpods->state());
        }).detach();
    }

    AirPodsHandoff::AirPodsHandoff(bluetooth::BluezMonitor& bluez, MediaControl& media)
        : state_(std::make_shared<State>(bluez, media)) {}

    void AirPodsHandoff::on_state(const bluetooth::AirPodsState& state) {
        auto& s = *state_;
        const auto config = bluetooth::load_config();
        const auto mode = config.airpods_enabled ? config.airpods_pause : bluetooth::PauseMode::Never;
        // while the other host has the buds the card is down, and the reclaim is what resumes
        const bool resumable = s.media.holding() && !s.holding_buds();
        switch (bluetooth::ear_media_action(s.prev.ear, state.ear, mode, resumable)) {
        case bluetooth::MediaAction::Pause:
            if (const size_t paused = s.media.pause())
                debug::log(INFO, "airpods: paused {} player(s), a bud came out", paused);
            break;
        case bluetooth::MediaAction::Resume:
            if (const size_t resumed = s.media.resume())
                debug::log(INFO, "airpods: resumed {} player(s), the buds went back in", resumed);
            break;
        case bluetooth::MediaAction::None:
            break;
        }

        if (state.address.empty() && !s.holding_buds())
            s.media.forget();

        // Losing the owner bit is the first sign another host has taken the buds.
        if (s.native_handoff.load() && s.prev.owns.value_or(false) && state.owns == false && state.local_audio &&
            !s.holding_buds()) {
            if (const size_t paused = s.media.pause())
                debug::log(INFO, "airpods: paused {} player(s), the phone took the buds", paused);
        }
        s.prev.owns = state.owns;

        if (s.native_handoff.load())
            s.run_ownership(state);

        s.prev.ear = state.ear;

        broadcast_local_event(bluetooth::to_json(state));
    }

    void AirPodsHandoff::on_stem(bluetooth::StemPress press) {
        if (press != bluetooth::StemPress::Single)
            return;
        debug::log(INFO, "airpods: stem press, toggled {} player(s)", state_->media.toggle());
    }

    // With the card down the player is paused at once, so nothing reaches the speakers, and the
    // reclaim resumes it.
    void AirPodsHandoff::on_local_play(const std::string& player, bool playing) {
        auto& s = *state_;
        auto* airpods = bluetooth::g_airpods;
        if (!airpods || !g_media)
            return;
        airpods->set_streaming(s.in_call.load() || !g_media->playing().empty());
        const auto config = bluetooth::load_config();
        if (!playing || !s.native_handoff.load() || !config.airpods_enabled || !config.airpods_handoff)
            return;
        const auto state = airpods->state();
        if (state.status != bluetooth::AirPodsStatus::Live)
            return;

        bool released = false;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            if (!bluetooth::takes_over_for_play(state.owns, state.peer_call, s.busy))
                return;
            s.busy = true;
            released = !s.released.empty();
        }
        debug::log(INFO, "airpods: {} started playing here, taking the buds", player);
        // The players the release paused stay paused: the user already chose what plays.
        if (released) {
            g_media->forget();
            g_media->pause();
        }
        s.reclaim(true);
    }

    void AirPodsHandoff::on_streams() {
        auto& s = *state_;
        auto* airpods = bluetooth::g_airpods;
        if (!airpods || !g_media)
            return;
        const auto config = bluetooth::load_config();
        const bool enabled = s.native_handoff.load() && config.airpods_enabled && config.airpods_handoff;
        const std::string app = enabled ? audio::call_app(airpods->state().address) : std::string{};
        if (s.in_call.exchange(!app.empty()) == !app.empty())
            return;
        // Calls are mostly not MPRIS players, so the other hosts are told here.
        airpods->set_streaming(!app.empty() || !g_media->playing().empty());
        if (app.empty()) {
            debug::log(INFO, "airpods: the call here ended");
            return;
        }

        const auto state = airpods->state();
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            if (!bluetooth::claims_for_call(state, !s.released.empty(), s.busy)) {
                debug::log(INFO, "airpods: {} started a call here, ownership left as it is", app);
                return;
            }
        }
        debug::log(INFO, "airpods: {} started a call here, taking the buds", app);
        airpods->take_over();
    }

    void AirPodsHandoff::on_calls(const nlohmann::json& calls) {
        auto& s = *state_;
        // Ownership handoff follows the phone's own smart-routing reports instead.
        if (s.native_handoff.load())
            return;

        const auto config = bluetooth::load_config();
        const bool active = bluetooth::call_wants_audio(calls);

        std::string target;
        bool released_now = false;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            if (s.busy)
                return;
            released_now = !s.released.empty();
            target = s.released;
        }

        // The snapshot has to outlive the pointer into it.
        const auto snapshot = s.bluez.snapshot();
        const auto* device = bluetooth::find_airpods(snapshot);
        if (!released_now && device)
            target = device->address;

        const auto action = bluetooth::handoff_action(
            active, device != nullptr, released_now, config.airpods_handoff && config.airpods_enabled);
        if (action == bluetooth::HandoffAction::None || target.empty())
            return;

        {
            std::lock_guard<std::mutex> lock(s.mutex);
            s.busy = true;
        }

        if (action == bluetooth::HandoffAction::Release) {
            s.media.pause();
            const bool ours = audio::default_sink() == audio::bluez_sink(target);
            {
                std::lock_guard<std::mutex> lock(s.mutex);
                s.released = target;
                s.own_output = ours;
            }
            std::string err;
            const bool ok = bluetooth::disconnect_device(s.bluez, target, err);
            std::lock_guard<std::mutex> lock(s.mutex);
            s.busy = false;
            if (ok) {
                debug::log(INFO, "airpods: handed the buds to the iPhone for a call");
            } else {
                s.released.clear();
                debug::log(WARN, "airpods: could not release the buds: {}", err);
            }
            return;
        }

        std::thread([self = state_, target] {
            // The phone does not drop them the instant the call ends.
            std::this_thread::sleep_for(std::chrono::seconds(HANDOFF_SETTLE_SECONDS));
            bool ok = false;
            for (int attempt = 0; attempt < HANDOFF_RECLAIM_ATTEMPTS && !ok; ++attempt) {
                std::string err;
                ok = bluetooth::g_bluez && bluetooth::connect_device(*bluetooth::g_bluez, target, err);
                if (!ok) {
                    debug::log(DEBUG, "airpods: reclaim attempt {} failed: {}", attempt + 1, err);
                    std::this_thread::sleep_for(std::chrono::seconds(HANDOFF_SETTLE_SECONDS));
                }
            }
            bool ours = false;
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                ours = self->own_output;
            }
            // The buds are back on the link, but their sink takes a moment longer.
            if (ok && ours)
                audio::restore_default_sink(target, SINK_RETURN_TIMEOUT_MS);
            if (g_media) {
                if (ok)
                    g_media->resume();
                else
                    g_media->forget();
            }
            debug::log(ok ? INFO : WARN,
                       ok ? "airpods: took the buds back after the call"
                          : "airpods: the buds did not come back; leaving them to the phone");
            std::lock_guard<std::mutex> lock(self->mutex);
            self->released.clear();
            self->busy = false;
        }).detach();
    }

    bool AirPodsHandoff::handed_over() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->busy || !state_->released.empty();
    }

    void AirPodsHandoff::follow(bluetooth::AirPodsWatcher& airpods) {
        auto& s = *state_;
        const auto snapshot = s.bluez.snapshot();
        const auto* device = bluetooth::find_airpods(snapshot);
        // The buds report this machine back in their own peer list.
        const auto* adapter = bluetooth::preferred_adapter(snapshot, s.bluez.preferred_adapter_id());
        s.native_handoff.store(adapter != nullptr && adapter->presents_as_apple());
        const std::string now_at = device != nullptr ? device->address : std::string{};
        if (!now_at.empty() && now_at != s.airpods_at && !s.holding_buds())
            audio::revive_bluez_card(now_at);
        s.airpods_at = now_at;
        airpods.set_device(device ? device->address : std::string{},
                           device ? device->name : std::string{},
                           adapter ? adapter->address : std::string{});
    }

} // namespace tether
