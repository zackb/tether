#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace tether::bluetooth {

    // The buds' identity key. Their adverts use a changing address that only this key can recognise.
    using AirPodsKey = std::array<uint8_t, 16>;

    // The identity key in the buds' answer to a proximity-key request:
    //   04 00 04 00 31 00 [count] ([type] 00 [length] 00 [key]) * count
    std::optional<AirPodsKey> parse_identity_key(const uint8_t* data, size_t len);

    // Whether a device advertising from `address` ("AA:BB:CC:DD:EE:FF") holds `key`. Tries the key in both byte
    // orders, because buds have been seen to use either.
    bool address_matches_key(const std::string& address, const AirPodsKey& key);

    // Kept per pair in a file only the user can read.
    std::string airpods_keys_path();
    std::optional<AirPodsKey> load_airpods_key(const std::string& buds);
    bool save_airpods_key(const std::string& buds, const AirPodsKey& key);

} // namespace tether::bluetooth
