#include <chrono>
#include <gtest/gtest.h>
#include <mutex>
#include <string>
#include <tether/discovery.hpp>
#include <tether/net.hpp>
#include <thread>
#include <vector>

TEST(DiscoveryTest, GroupDiscoveredHosts_EmptyInput) {
    std::vector<tether::DiscoveredHost> hosts;
    auto result = tether::group_discovered_hosts(hosts);
    EXPECT_TRUE(result.empty());
}

TEST(DiscoveryTest, GroupDiscoveredHosts_SingleHost) {
    std::vector<tether::DiscoveredHost> hosts = {{"device.local", "192.168.1.10", 5134, "abc123"}};
    auto result = tether::group_discovered_hosts(hosts);
    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result[0].name, "device.local");
    EXPECT_EQ(result[0].fingerprint, "abc123");
    ASSERT_EQ(result[0].addresses.size(), 1);
    EXPECT_EQ(result[0].addresses[0].address, "192.168.1.10");
    EXPECT_EQ(result[0].addresses[0].port, 5134);
}

TEST(DiscoveryTest, GroupDiscoveredHosts_MultipleAddressesSameFingerprint) {
    std::vector<tether::DiscoveredHost> hosts = {{"device.local", "192.168.1.10", 5134, "abc123"},
                                                 {"device.local", "192.168.1.11", 5134, "abc123"},
                                                 {"device.local", "::1", 5134, "abc123"}};
    auto result = tether::group_discovered_hosts(hosts);
    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result[0].fingerprint, "abc123");
    ASSERT_EQ(result[0].addresses.size(), 3);
    EXPECT_EQ(result[0].addresses[0].address, "192.168.1.10");
    EXPECT_EQ(result[0].addresses[1].address, "192.168.1.11");
    EXPECT_EQ(result[0].addresses[2].address, "::1");
}

TEST(DiscoveryTest, GroupDiscoveredHosts_MultipleDevices) {
    std::vector<tether::DiscoveredHost> hosts = {{"device1.local", "192.168.1.10", 5134, "fp1"},
                                                 {"device2.local", "192.168.1.20", 5134, "fp2"}};
    auto result = tether::group_discovered_hosts(hosts);
    ASSERT_EQ(result.size(), 2);
    EXPECT_EQ(result[0].fingerprint, "fp1");
    EXPECT_EQ(result[1].fingerprint, "fp2");
}

TEST(DiscoveryTest, GroupDiscoveredHosts_EmptyFingerprintGroupsByName) {
    std::vector<tether::DiscoveredHost> hosts = {{"device.local", "192.168.1.10", 5134, ""},
                                                 {"device.local", "192.168.1.11", 5134, ""}};
    auto result = tether::group_discovered_hosts(hosts);
    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result[0].name, "device.local");
    EXPECT_EQ(result[0].fingerprint, "");
    ASSERT_EQ(result[0].addresses.size(), 2);
}

TEST(DiscoveryTest, GroupDiscoveredHosts_IPv4Sorting) {
    std::vector<tether::DiscoveredHost> hosts = {{"device.local", "::1", 5134, "fp1"},
                                                 {"device.local", "192.168.1.10", 5134, "fp1"},
                                                 {"device.local", "192.168.1.5", 5134, "fp1"}};
    auto result = tether::group_discovered_hosts(hosts);
    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result[0].addresses[0].address, "192.168.1.10");
    EXPECT_EQ(result[0].addresses[1].address, "192.168.1.5");
    EXPECT_EQ(result[0].addresses[2].address, "::1");
}

TEST(DiscoveryTest, GroupDiscoveredHosts_MixedFingerprintsAndNames) {
    std::vector<tether::DiscoveredHost> hosts = {{"device1", "192.168.1.10", 5134, "fp1"},
                                                 {"device2", "192.168.1.20", 5134, ""},
                                                 {"device1", "192.168.1.11", 5134, "fp1"},
                                                 {"device2", "192.168.1.21", 5134, ""}};
    auto result = tether::group_discovered_hosts(hosts);
    ASSERT_EQ(result.size(), 2);
}

// A node advertises itself on the same LAN it browses, so without this filter it
// lists itself as a pairable peer.
TEST(DiscoveryTest, GroupDiscoveredHosts_ExcludesOwnFingerprint) {
    std::vector<tether::DiscoveredHost> hosts = {{"self", "192.168.1.10", 5134, "mine"},
                                                 {"peer", "192.168.1.20", 5134, "theirs"},
                                                 {"self", "10.0.0.5", 5134, "mine"}};

    auto result = tether::group_discovered_hosts(hosts, "mine");
    ASSERT_EQ(result.size(), 1);
    EXPECT_EQ(result[0].fingerprint, "theirs");

    // An empty exclusion keeps every device, so non-daemon callers are unaffected.
    EXPECT_EQ(tether::group_discovered_hosts(hosts, "").size(), 2);
}

// Publishing and continuous browse both watch the same daemon and each walks
// the same client states, so the availability report must collapse repeats:
// consecutive identical values would flap the UI indicator.
TEST(DiscoveryTest, FingerprintIsSha256Hex) {
    EXPECT_TRUE(tether::is_fingerprint(std::string(32, 'a') + std::string(32, '0')));
    EXPECT_FALSE(tether::is_fingerprint(""));
    EXPECT_FALSE(tether::is_fingerprint(std::string(63, 'a')));
    EXPECT_FALSE(tether::is_fingerprint(std::string(63, 'a') + "g"));
    EXPECT_FALSE(tether::is_fingerprint(std::string(63, 'a') + "\xff"));
}

// Anyone on the network can advertise, so neither field is guaranteed to be valid UTF-8.
TEST(DiscoveryTest, PublishSurvivesInvalidUtf8) {
    EXPECT_NO_THROW(tether::publish_discovered_devices({{"desk\xff", "\xff\xfe", {{"192.168.1.5", 5134}}}}));
    tether::publish_discovered_devices({});
}

TEST(DiscoveryTest, StateCallbackReportsOnlyChanges) {
    tether::Discovery discovery;

    std::mutex mutex;
    std::vector<bool> reports;
    discovery.set_state_callback([&](bool available) {
        std::lock_guard<std::mutex> lock(mutex);
        reports.push_back(available);
    });

    discovery.publish("tether-test", 5134, "testfingerprint");
    discovery.start_continuous_browse([](const std::vector<tether::DiscoveredDevice>&) {});
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    std::lock_guard<std::mutex> lock(mutex);
    ASSERT_FALSE(reports.empty()) << "availability was never reported";
    for (size_t i = 1; i < reports.size(); ++i) {
        EXPECT_NE(reports[i], reports[i - 1]) << "duplicate report at index " << i;
    }
}

// refresh() is called from the daemon whenever a pairing is accepted, which can happen
// before any browse is running.
TEST(DiscoveryTest, RefreshWithoutBrowseIsNoop) {
    tether::Discovery discovery;
    discovery.refresh();
}

// The dial sweep lives in the browse callback, and Avahi only announces a service once.
// refresh() is what gives a newly trusted peer a second look.
TEST(DiscoveryTest, RefreshReinvokesBrowseCallback) {
    tether::Discovery discovery;

    std::mutex mutex;
    int calls = 0;
    bool available = false;
    discovery.set_state_callback([&](bool state) {
        std::lock_guard<std::mutex> lock(mutex);
        available = state;
    });
    discovery.start_continuous_browse([&](const std::vector<tether::DiscoveredDevice>&) {
        std::lock_guard<std::mutex> lock(mutex);
        ++calls;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    {
        std::lock_guard<std::mutex> lock(mutex);
        // Without a reachable avahi-daemon start_continuous_browse tears itself down and
        // releases the callback, so there is nothing for refresh() to re-invoke.
        if (!available)
            GTEST_SKIP() << "avahi-daemon not reachable; browse never started";
        calls = 0; // ignore anything Avahi announced on its own
    }

    discovery.refresh();

    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(calls, 1);
}

// stop_continuous_browse drops the callback, so a late refresh must not reach it.
TEST(DiscoveryTest, RefreshAfterStopIsNoop) {
    tether::Discovery discovery;

    std::mutex mutex;
    int calls = 0;
    discovery.start_continuous_browse([&](const std::vector<tether::DiscoveredDevice>&) {
        std::lock_guard<std::mutex> lock(mutex);
        ++calls;
    });
    discovery.stop_continuous_browse();

    {
        std::lock_guard<std::mutex> lock(mutex);
        calls = 0;
    }

    discovery.refresh();

    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(calls, 0);
}
