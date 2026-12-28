#include "scoped_env.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <gtest/gtest.h>
#include <tether/audio.hpp>
#include <unistd.h>

using namespace tether::audio;

// The audio server names a Bluetooth sink by the address in upper case with
// underscores, whatever case BlueZ reported it in.
TEST(Audio, NamesTheSinkAfterTheAddress) {
    EXPECT_EQ(sink_prefix("02:00:00:00:00:02"), "bluez_output.02_00_00_00_00_02");
    EXPECT_EQ(sink_prefix("02:00:00:00:00:02"), "bluez_output.02_00_00_00_00_02");
    EXPECT_EQ(sink_prefix(""), "bluez_output.");
}

// No address means no sink to look for, and no pactl call.
TEST(Audio, HasNoSinkWithoutAnAddress) { EXPECT_TRUE(bluez_sink("").empty()); }

// Raw values, not percentages: a percentage round trip loses a step on every handoff.
TEST(Audio, ReadsARawSinkVolume) {
    // Captured 2026-09-11 from `pactl get-sink-volume` on PipeWire 1.6.8.
    EXPECT_EQ(volume_in("Volume: front-left: 45877 /  70% / -9.29 dB,   front-right: 45877 /  70% / -9.29 dB\n"
                        "        balance 0.00\n"),
              "45877 45877");
    EXPECT_EQ(volume_in("Volume: mono: 11453 /  17% / -45.43 dB\n"), "11453");
    EXPECT_TRUE(volume_in("").empty());
    EXPECT_TRUE(volume_in("Failure: No such entity\n").empty());
}

TEST(Audio, ReadsACardsActiveProfile) {
    const std::string cards = "Card #82\n\tName: bluez_card.02_00_00_00_00_01\n\tActive Profile: audio-gateway\n"
                              "Card #245\n\tName: bluez_card.02_00_00_00_00_03\n\tProperties:\n"
                              "\t\tdevice.name = \"bluez_card.02_00_00_00_00_03\"\n\tActive Profile: a2dp-sink\n";
    EXPECT_EQ(active_profile_in(cards, "bluez_card.02_00_00_00_00_03"), "a2dp-sink");
    EXPECT_EQ(active_profile_in(cards, "bluez_card.02_00_00_00_00_01"), "audio-gateway");
    EXPECT_TRUE(active_profile_in(cards, "bluez_card.00_00_00_00_00_00").empty());
}

// Audio server versions spell the address differently, and pactl only accepts the listed name.
TEST(Audio, FindsABluetoothNameInEitherSpelling) {
    const std::string underscores = "57\talsa_output.pci-0000_c1_00.6.analog-stereo\tPipeWire\tSUSPENDED\n"
                                    "91\tbluez_output.02_00_00_00_00_02.1\tPipeWire\tRUNNING\n";
    const std::string colons = "57\talsa_output.pci-0000_c1_00.6.analog-stereo\tPipeWire\tSUSPENDED\n"
                               "91\tbluez_output.02:00:00:00:00:02\tPipeWire\tRUNNING\n";
    const std::string prefix = sink_prefix("02:00:00:00:00:02");
    EXPECT_EQ(name_in(underscores, prefix), "bluez_output.02_00_00_00_00_02.1");
    EXPECT_EQ(name_in(colons, prefix), "bluez_output.02:00:00:00:00:02");
    EXPECT_EQ(name_in("45\tbluez_card.02:00:00:00:00:02\tmodule-bluez5-device.c\n", "bluez_card.02_00_00_00_00_02"),
              "bluez_card.02:00:00:00:00:02");
    EXPECT_TRUE(name_in(colons, sink_prefix("02:00:00:00:00:03")).empty());
    EXPECT_TRUE(name_in("", prefix).empty());
}

TEST(Audio, FindsTheProgramWithACallInTheBuds) {
    const std::string sources = "57\talsa_output.pci-0000_c1_00.6.analog-stereo.monitor\tPipeWire\n"
                                "58\talsa_input.pci-0000_c1_00.6.analog-stereo\tPipeWire\n"
                                "121\tbluez_input.02:00:00:00:00:02\tPipeWire\n";
    const std::string sinks = "57\talsa_output.pci-0000_c1_00.6.analog-stereo\tPipeWire\n"
                              "175\tbluez_output.02_00_00_00_00_02.1\tPipeWire\n";
    const auto stream = [](const char* key, int device, const std::string& program) {
        return "[{\"index\":1,\"" + std::string(key) + "\":" + std::to_string(device) +
               ",\"properties\":{\"application.process.binary\":\"" + program + "\"}}]";
    };
    const auto app = [&](const std::string& recording, const std::string& playing) {
        return call_app_in(recording, sources, playing, sinks, "02:00:00:00:00:02");
    };
    const auto to_buds = stream("sink", 175, "firefox");

    EXPECT_EQ(app(stream("source", 58, "firefox"), to_buds), "firefox");
    EXPECT_EQ(app(stream("source", 121, "firefox"), to_buds), "firefox");
    EXPECT_EQ(app(stream("source", 57, "firefox"), to_buds), "") << "a monitor is not a microphone";
    EXPECT_EQ(app(stream("source", 58, "obs"), to_buds), "") << "music while another program records";
    EXPECT_EQ(app(stream("source", 58, "firefox"), stream("sink", 57, "firefox")), "") << "a call on the speakers";
    EXPECT_EQ(app(stream("source", 58, "pipewire"), stream("sink", 175, "pipewire")), "");
    EXPECT_EQ(app("[]", to_buds), "");
    EXPECT_EQ(app("not json", "[{\"sink\":175,\"properties\":5}]"), "");
}

// Stands in for pactl: one stream event, then silence until it is stopped.
TEST(Audio, ReportsStreamChanges) {
    const auto dir = std::filesystem::temp_directory_path() / ("tether-pactl-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "pactl") << "#!/bin/sh\necho \"Event 'new' on client #1\"\n"
                                    "echo \"Event 'new' on source-output #2\"\nexec sleep 30\n";
    std::filesystem::permissions(dir / "pactl", std::filesystem::perms::owner_all);
    {
        tether::testing::ScopedEnv path("PATH", dir.string() + ":" + std::getenv("PATH"));
        std::promise<void> changed;
        StreamWatch watch([&] { changed.set_value(); });
        EXPECT_EQ(changed.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    }
    std::filesystem::remove_all(dir);
}

// Stands in for a pactl that translates its labels, as it does in most languages.
TEST(Audio, ReadsTheCardProfileInAnyLanguage) {
    const auto dir = std::filesystem::temp_directory_path() / ("tether-pactl-lang-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "pactl") << R"(#!/bin/sh
[ "$LC_ALL" = C ] && label="Active Profile" || label="Aktives Profil"
[ "$*" = "list cards" ] && printf 'Card #1\n\tName: bluez_card.02_00_00_00_00_02\n\t%s: a2dp-sink\n' "$label"
exit 0
)";
    std::filesystem::permissions(dir / "pactl", std::filesystem::perms::owner_all);
    {
        tether::testing::ScopedEnv path("PATH", dir.string() + ":" + std::getenv("PATH"));
        tether::testing::ScopedEnv locale("LC_ALL", std::string("de_DE.UTF-8"));
        EXPECT_EQ(release_bluez_card("02:00:00:00:00:02"), "a2dp-sink");
    }
    std::filesystem::remove_all(dir);
}
