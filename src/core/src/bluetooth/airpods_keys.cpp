#include "tether/bluetooth/airpods_keys.hpp"
#include "tether/log.hpp"
#include "tether/paths.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tether::bluetooth {

    namespace {

        constexpr uint8_t KEYS_PREFIX[] = {0x04, 0x00, 0x04, 0x00, 0x31, 0x00};
        constexpr uint8_t IDENTITY_KEY = 0x01;

        // The Bluetooth `ah` function: whether the address's hash half comes from its random half and this key.
        bool resolves(const std::array<uint8_t, 6>& address, const AirPodsKey& key) {
            std::array<uint8_t, 16> plain{};
            std::copy_n(address.begin(), 3, plain.begin() + 13);
            std::array<uint8_t, 16> hash{};
            int len = 0;
            const std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(),
                                                                                      EVP_CIPHER_CTX_free);
            return ctx && EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_ecb(), nullptr, key.data(), nullptr) == 1 &&
                   EVP_CIPHER_CTX_set_padding(ctx.get(), 0) == 1 &&
                   EVP_EncryptUpdate(ctx.get(), hash.data(), &len, plain.data(), plain.size()) == 1 &&
                   std::equal(hash.begin() + 13, hash.end(), address.begin() + 3);
        }

        nlohmann::json read_keys() {
            std::ifstream in(airpods_keys_path());
            auto keys = nlohmann::json::parse(in, nullptr, false);
            return keys.is_object() ? keys : nlohmann::json::object();
        }

    } // namespace

    std::optional<AirPodsKey> parse_identity_key(const uint8_t* data, size_t len) {
        constexpr size_t HEADER = sizeof(KEYS_PREFIX) + 1;
        if (len < HEADER || !std::equal(std::begin(KEYS_PREFIX), std::end(KEYS_PREFIX), data))
            return std::nullopt;
        size_t at = HEADER;
        for (int i = 0; i < data[HEADER - 1] && at + 4 <= len; ++i) {
            const uint8_t type = data[at];
            const size_t size = data[at + 2];
            at += 4;
            if (at + size > len)
                break;
            AirPodsKey key;
            if (type == IDENTITY_KEY && size == key.size()) {
                std::copy_n(data + at, size, key.begin());
                return key;
            }
            at += size;
        }
        return std::nullopt;
    }

    bool address_matches_key(const std::string& address, const AirPodsKey& key) {
        std::array<uint8_t, 6> bytes{};
        if (std::sscanf(address.c_str(),
                        "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
                        &bytes[0],
                        &bytes[1],
                        &bytes[2],
                        &bytes[3],
                        &bytes[4],
                        &bytes[5]) != 6)
            return false;
        // Only a resolvable private address, marked by its top two bits, is made from a key.
        if ((bytes[0] & 0xc0) != 0x40)
            return false;
        AirPodsKey reversed;
        std::reverse_copy(key.begin(), key.end(), reversed.begin());
        return resolves(bytes, key) || resolves(bytes, reversed);
    }

    std::string airpods_keys_path() {
        const std::filesystem::path dir = paths::state_dir();
        return dir.empty() ? std::string{} : (dir / "airpods_keys.json").string();
    }

    std::optional<AirPodsKey> load_airpods_key(const std::string& buds) {
        const auto keys = read_keys();
        const auto found = keys.find(buds);
        if (found == keys.end() || !found->is_array() || found->size() != std::tuple_size_v<AirPodsKey>)
            return std::nullopt;
        AirPodsKey key;
        for (size_t i = 0; i < key.size(); ++i) {
            if (!(*found)[i].is_number_unsigned() || (*found)[i].get<unsigned>() > 0xff)
                return std::nullopt;
            key[i] = (*found)[i].get<uint8_t>();
        }
        return key;
    }

    bool save_airpods_key(const std::string& buds, const AirPodsKey& key) {
        const std::string path = airpods_keys_path();
        if (path.empty())
            return false;
        auto keys = read_keys();
        keys[buds] = key;
        const std::string body = keys.dump();

        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        const std::string tmp = path + ".tmp";
        std::filesystem::remove(tmp, ec);
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR);
        bool ok = fd >= 0 && ::write(fd, body.data(), body.size()) == static_cast<ssize_t>(body.size());
        if (fd >= 0)
            ok = ::close(fd) == 0 && ok;
        if (ok)
            ok = std::rename(tmp.c_str(), path.c_str()) == 0;
        if (!ok)
            debug::log(ERR, "bluetooth: cannot write {}: {}", path, std::strerror(errno));
        return ok;
    }

} // namespace tether::bluetooth
