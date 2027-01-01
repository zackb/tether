#include "scoped_env.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <tether/bluetooth/airpods_keys.hpp>
#include <unistd.h>
#include <vector>

using namespace tether::bluetooth;

namespace {
    // The Bluetooth specification's sample data for `ah`.
    constexpr AirPodsKey KEY = {
        0xec, 0x02, 0x34, 0xa3, 0x57, 0xc8, 0xad, 0x05, 0x34, 0x10, 0x10, 0xa6, 0x0a, 0x39, 0x7d, 0x9b};
    constexpr const char* ADDRESS = "70:81:94:0D:FB:AA";

    std::vector<uint8_t> answer() {
        std::vector<uint8_t> packet = {0x04, 0x00, 0x04, 0x00, 0x31, 0x00, 0x02};
        packet.reserve(47);
        packet.insert(packet.end(), {0x04, 0x00, 0x10, 0x00});
        packet.insert(packet.end(), 16, 0xaa);
        packet.insert(packet.end(), {0x01, 0x00, 0x10, 0x00});
        packet.insert(packet.end(), KEY.begin(), KEY.end());
        return packet;
    }
} // namespace

TEST(AirPodsKeys, FindsTheIdentityKeyInTheAnswer) {
    auto packet = answer();
    EXPECT_EQ(parse_identity_key(packet.data(), packet.size()), KEY);
    for (size_t size = 0; size < packet.size(); ++size)
        EXPECT_EQ(parse_identity_key(packet.data(), size), std::nullopt) << size;
    packet[4] = 0x30;
    EXPECT_EQ(parse_identity_key(packet.data(), packet.size()), std::nullopt);
}

TEST(AirPodsKeys, RecognisesOnlyAddressesMadeFromTheKey) {
    EXPECT_TRUE(address_matches_key(ADDRESS, KEY));
    AirPodsKey reversed;
    std::reverse_copy(KEY.begin(), KEY.end(), reversed.begin());
    EXPECT_TRUE(address_matches_key(ADDRESS, reversed));

    AirPodsKey other = KEY;
    other[0] ^= 1;
    EXPECT_FALSE(address_matches_key(ADDRESS, other));
    EXPECT_FALSE(address_matches_key("70:81:94:0D:FB:AB", KEY));
    EXPECT_FALSE(address_matches_key("F0:81:94:0D:FB:AA", KEY));
    EXPECT_FALSE(address_matches_key("", KEY));
}

TEST(AirPodsKeys, KeepsAKeyPerPairInAPrivateFile) {
    const auto dir = std::filesystem::temp_directory_path() / ("tether-keys-" + std::to_string(getpid()));
    {
        tether::testing::ScopedEnv state("XDG_STATE_HOME", dir.string());
        EXPECT_EQ(load_airpods_key("02:00:00:00:00:02"), std::nullopt);
        AirPodsKey second{};
        ASSERT_TRUE(save_airpods_key("02:00:00:00:00:02", KEY));
        ASSERT_TRUE(save_airpods_key("02:00:00:00:00:03", second));
        EXPECT_EQ(load_airpods_key("02:00:00:00:00:02"), KEY);
        EXPECT_EQ(load_airpods_key("02:00:00:00:00:03"), second);
        EXPECT_TRUE(airpods_keys_path().starts_with(dir.string()));
        EXPECT_EQ(std::filesystem::status(airpods_keys_path()).permissions(),
                  std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);

        std::ofstream(airpods_keys_path()) << R"({"02:00:00:00:00:02": [1, 2, 300], "02:00:00:00:00:03": "x"})";
        EXPECT_EQ(load_airpods_key("02:00:00:00:00:02"), std::nullopt);
        EXPECT_EQ(load_airpods_key("02:00:00:00:00:03"), std::nullopt);
    }
    std::filesystem::remove_all(dir);
}
