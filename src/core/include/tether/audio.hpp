#pragma once

#include <functional>
#include <string>
#include <thread>

// The audio server, through pactl, which both PulseAudio and PipeWire answer.
// Every call is a no-op returning empty when pactl is not installed.
namespace tether::audio {

    // The sink the audio server is currently sending new streams to.
    std::string default_sink();

    // The sink for a Bluetooth device ("bluez_output.02_00_00_00_00_02.1")
    // or empty when the device has no sink right now.
    std::string bluez_sink(const std::string& address);

    bool set_default_sink(const std::string& name);

    // Waits for a Bluetooth device's sink to come back and makes it the default
    // again. False when it did not appear before the deadline.
    bool restore_default_sink(const std::string& address, int timeout_ms);

    // Switches a Bluetooth device's card off when it is on an A2DP profile, so the audio server
    // lets go of the transport before another host takes the buds. Returns the profile to restore,
    // empty when nothing was switched.
    std::string release_bluez_card(const std::string& address);

    // Switches a Bluetooth card off `off` and back onto A2DP. The audio server saves the profile
    // a handoff switched off and restores it on the next connect, so buds can arrive with no sink
    // at all and nothing to play through. True when one was switched back on.
    bool revive_bluez_card(const std::string& address);

    // Switches the card back to `profile`, which builds a new sink under a new index. False when
    // the card is still not on it after one retry.
    bool restore_bluez_card(const std::string& address, const std::string& profile);

    // A sink's raw per-channel volume ("45877 45877"), empty when unknown.
    std::string sink_volume(const std::string& sink);

    // Sets a raw volume from sink_volume() and reads it back. False when it did not take.
    bool set_sink_volume(const std::string& sink, const std::string& volume);

    // Waits for a sink to stop carrying a stream. Switching a card off under a live stream
    // makes the audio server move it to the speakers, heard as a burst of whatever was
    // playing. False when it is still running at the deadline.
    bool sink_quiet(const std::string& sink, int timeout_ms);

    // The program that has a call in this Bluetooth device ("firefox"), empty when none does: one with a
    // microphone open that also plays to the device.
    std::string call_app(const std::string& address);

    // Runs `on_change` on its own thread shortly after any program starts, moves or stops a stream.
    class StreamWatch {
    public:
        explicit StreamWatch(std::function<void()> on_change);
        ~StreamWatch();

        StreamWatch(const StreamWatch&) = delete;
        StreamWatch& operator=(const StreamWatch&) = delete;

    private:
        void run();

        std::function<void()> on_change_;
        int stop_fd_;
        std::thread thread_;
    };

    // Finds call_app() in `pactl --format=json list source-outputs` and `sink-inputs`, and in
    // `pactl list short sources` and `sinks`. Exposed for tests.
    std::string call_app_in(const std::string& source_outputs,
                            const std::string& sources,
                            const std::string& sink_inputs,
                            const std::string& sinks,
                            const std::string& address);

    // Parsers for `pactl list cards` and `pactl get-sink-volume`, exposed for tests.
    std::string active_profile_in(const std::string& cards, const std::string& card);
    std::string volume_in(const std::string& text);

    // The first name in a `pactl list short` listing that starts with `prefix`, as the audio server
    // spells it. Some versions write the address with colons, so those match underscores.
    std::string name_in(const std::string& listing, const std::string& prefix);

    // Sink name for a Bluetooth address, exposed for tests.
    std::string sink_prefix(const std::string& address);

} // namespace tether::audio
