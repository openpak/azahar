// Copyright 2026 OpenPak
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include "core/openpak_3ds_identity.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <system_error>

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#ifndef _WIN32
#include <sys/stat.h>
#endif

#include <cryptopp/osrng.h>
#include <cryptopp/sha.h>
#include <fmt/format.h>
#include <json.hpp>

#include "common/file_util.h"
#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "common/string_util.h"
#include "core/hle/mii.h"
#include "core/hw/unique_data.h"

namespace OpenPak3DSIdentity {
namespace {

std::mutex g_mutex;
std::optional<Identity> g_identity;
std::optional<Device> g_device_cache;

std::filesystem::path IdentityPath() {
    return std::filesystem::path(FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir)) /
           "openpak_3ds_identity.json";
}

std::filesystem::path DevicePath() {
    return std::filesystem::path(FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir)) /
           "openpak_3ds_device.json";
}

std::string ReadTextFile(const std::filesystem::path& path) {
    if (!FileUtil::Exists(path.string())) {
        return {};
    }
    std::string contents;
    if (!FileUtil::ReadFileToString(false, path.string(), contents)) {
        return {};
    }
    return contents;
}

bool WritePrivateTextFile(const std::filesystem::path& path, const std::string& contents) {
    FileUtil::CreateFullPath(path.string());
    if (FileUtil::WriteStringToFile(false, path.string(), contents) != contents.size()) {
        return false;
    }
#ifndef _WIN32
    ::chmod(path.string().c_str(), S_IRUSR | S_IWUSR);
#endif
    return true;
}

std::string BytesToLowerHex(const std::vector<u8>& bytes) {
    std::string out;
    out.reserve(bytes.size() * 2);
    for (u8 b : bytes) {
        out += fmt::format("{:02x}", b);
    }
    return out;
}

bool IsValidSerial(std::string_view serial) {
    if (serial.size() < 4 || serial.size() > 15) {
        return false;
    }
    switch (serial.front()) {
    case 'C':
    case 'S':
    case 'A':
    case 'Y':
    case 'Q':
    case 'N':
        break;
    default:
        return false;
    }
    return std::all_of(serial.begin(), serial.end(),
                       [](unsigned char c) { return std::isalnum(c) != 0; });
}

bool IsValidSyntheticMac(std::string_view mac) {
    if (mac.size() != 12) {
        return false;
    }
    const bool hex_ok = std::all_of(mac.begin(), mac.end(),
                                    [](unsigned char c) { return std::isxdigit(c) != 0; });
    if (!hex_ok) {
        return false;
    }
    const std::string lower = Common::ToLower(std::string(mac));
    // Matches nn-account's nintendoOUIs entry "001B7A".
    return lower.starts_with("001b7a");
}

std::optional<u64> ParseFriendCodeString(std::string_view fc_str) {
    std::string digits;
    digits.reserve(12);
    for (char c : fc_str) {
        if (c == '-') {
            continue;
        }
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        digits.push_back(c);
    }
    if (digits.size() != 12) {
        return std::nullopt;
    }
    try {
        std::size_t idx = 0;
        const u64 value = std::stoull(digits, &idx, 10);
        if (idx != digits.size()) {
            return std::nullopt;
        }
        return value;
    } catch (...) {
        return std::nullopt;
    }
}

Device GenerateSyntheticDevice() {
    Device dev;
    dev.synthetic = true;

    CryptoPP::OS_GenerateRandomBlock(false, dev.fcdcert.data(), dev.fcdcert.size());
    // Format as LFCS-shaped 0x110 bytes: RSA signature block [0x00..0xFF], reserved header [0x100..0x107]=0,
    // non-zero LFCS seed [0x108..0x10F].
    std::fill(dev.fcdcert.begin() + 0x100, dev.fcdcert.begin() + 0x108, 0);
    if (std::all_of(dev.fcdcert.begin() + 0x108, dev.fcdcert.end(), [](u8 b) { return b == 0; })) {
        dev.fcdcert[0x108] = 0x01;
    }

    std::array<u8, 12> rng{};
    CryptoPP::OS_GenerateRandomBlock(false, rng.data(), rng.size());

    dev.serial = "CW";
    for (std::size_t i = 0; i < 9; ++i) {
        dev.serial.push_back(static_cast<char>('0' + (rng[i] % 10)));
    }
    dev.mac_hex = fmt::format("001b7a{:02x}{:02x}{:02x}", rng[9], rng[10], rng[11]);
    return dev;
}

std::optional<Device> LoadSyntheticDeviceFromDisk() {
    const std::string raw = ReadTextFile(DevicePath());
    if (raw.empty()) {
        return std::nullopt;
    }
    try {
        const auto doc = nlohmann::json::parse(raw);
        if (!doc.is_object()) {
            return std::nullopt;
        }
        const auto fcd_bytes = Base64Decode(doc.value("fcdcert_b64", std::string{}));
        const std::string serial = doc.value("serial", std::string{});
        const std::string mac_hex = Common::ToLower(doc.value("mac_hex", std::string{}));
        if (fcd_bytes.size() != 0x110 || !IsValidSerial(serial) ||
            mac_hex.size() != 12 ||
            !std::all_of(mac_hex.begin(), mac_hex.end(),
                         [](unsigned char c) { return std::isxdigit(c) != 0; })) {
            return std::nullopt;
        }
        Device dev;
        std::copy_n(fcd_bytes.begin(), dev.fcdcert.size(), dev.fcdcert.begin());
        dev.serial = serial;
        dev.mac_hex = mac_hex;
        dev.synthetic = true;
        return dev;
    } catch (const nlohmann::json::exception&) {
        return std::nullopt;
    }
}

void SaveSyntheticDeviceToDisk(const Device& dev) {
    const nlohmann::json doc = {
        {"fcdcert_b64", Base64Encode(dev.fcdcert.data(), dev.fcdcert.size())},
        {"serial", dev.serial},
        {"mac_hex", dev.mac_hex},
    };
    WritePrivateTextFile(DevicePath(), doc.dump(2));
}

} // namespace

bool LoadFromDisk() {
    const std::string raw = ReadTextFile(IdentityPath());
    if (raw.empty()) {
        std::lock_guard lock(g_mutex);
        g_identity.reset();
        return false;
    }
    try {
        const auto doc = nlohmann::json::parse(raw);
        if (!doc.is_object()) {
            return false;
        }
        const u64 pid64 = doc.value("pid", static_cast<u64>(0));
        if (pid64 == 0 || pid64 > 0xFFFFFFFFULL) {
            return false;
        }
        Identity id;
        id.account_id = doc.value("account_id", std::string{});
        id.pid = static_cast<u32>(pid64);
        id.username = doc.value("username", std::string{});
        id.friend_code_str = doc.value("friend_code_str", std::string{});
        id.friend_code = doc.value("friend_code", static_cast<u64>(0));
        if (id.friend_code == 0 || !IsValidFriendCode(id.friend_code)) {
            id.friend_code = PrincipalIdToFriendCode(id.pid);
        }
        if (id.friend_code_str.empty()) {
            id.friend_code_str = FormatFriendCode(id.friend_code);
        }
        id.nex_password = doc.value("nex_password", std::string{});
        id.password_cache_hex = doc.value("password_cache_hex", std::string{});
        id.mii_name = doc.value("mii_name", std::string{});
        id.mii_data_b64 = doc.value("mii_data_b64", std::string{});
        id.country = doc.value("country", std::string{"US"});
        id.language = doc.value("language", std::string{"en"});

        std::lock_guard lock(g_mutex);
        g_identity = std::move(id);
        return true;
    } catch (const nlohmann::json::exception& e) {
        LOG_WARNING(Config, "OpenPak: failed to parse stored 3DS identity: {}", e.what());
        return false;
    }
}

void Set(Identity identity) {
    if (identity.pid != 0 && !IsValidFriendCode(identity.friend_code)) {
        identity.friend_code = PrincipalIdToFriendCode(identity.pid);
    }
    if (identity.friend_code_str.empty() && identity.friend_code != 0) {
        identity.friend_code_str = FormatFriendCode(identity.friend_code);
    }

    const nlohmann::json doc = {
        {"account_id", identity.account_id},
        {"pid", identity.pid},
        {"username", identity.username},
        {"friend_code_str", identity.friend_code_str},
        {"friend_code", identity.friend_code},
        {"nex_password", identity.nex_password},
        {"password_cache_hex", identity.password_cache_hex},
        {"mii_name", identity.mii_name},
        {"mii_data_b64", identity.mii_data_b64},
        {"country", identity.country},
        {"language", identity.language},
    };
    WritePrivateTextFile(IdentityPath(), doc.dump(2));

    std::lock_guard lock(g_mutex);
    g_identity = std::move(identity);
}

void Clear() {
    {
        std::lock_guard lock(g_mutex);
        g_identity.reset();
    }
    std::error_code ec;
    std::filesystem::remove(IdentityPath(), ec);
}

std::optional<Identity> Current() {
    std::lock_guard lock(g_mutex);
    return g_identity;
}

bool IsSignedIn() {
    std::lock_guard lock(g_mutex);
    return g_identity.has_value() && g_identity->pid != 0;
}

void SetForTest(std::optional<Identity> identity) {
    std::lock_guard lock(g_mutex);
    g_identity = std::move(identity);
}

std::optional<Identity> ParseFromJson(const std::string& body) {
    try {
        const auto doc = nlohmann::json::parse(body);
        if (!doc.is_object()) {
            return std::nullopt;
        }
        const u64 pid64 = doc.value("pid", static_cast<u64>(0));
        if (pid64 == 0 || pid64 > 0xFFFFFFFFULL) {
            return std::nullopt;
        }
        Identity id;
        id.account_id = doc.value("account_id", std::string{});
        id.pid = static_cast<u32>(pid64);
        id.username = doc.value("username", std::string{});
        id.friend_code_str = doc.value("friend_code", std::string{});
        if (!id.friend_code_str.empty()) {
            if (const auto parsed_fc = ParseFriendCodeString(id.friend_code_str);
                parsed_fc && IsValidFriendCode(*parsed_fc) &&
                FriendCodeToPrincipalId(*parsed_fc) == id.pid) {
                id.friend_code = *parsed_fc;
            }
        }
        if (id.friend_code == 0) {
            id.friend_code = PrincipalIdToFriendCode(id.pid);
        }
        if (id.friend_code_str.empty()) {
            id.friend_code_str = FormatFriendCode(id.friend_code);
        }
        id.nex_password = doc.value("nex_password", std::string{});
        const std::string pw_cache_b64 = doc.value("password_cache", std::string{});
        if (!pw_cache_b64.empty()) {
            const auto cache_bytes = Base64Decode(pw_cache_b64);
            id.password_cache_hex = BytesToLowerHex(cache_bytes);
        }
        id.mii_name = doc.value("mii_name", std::string{});
        id.mii_data_b64 = doc.value("mii_data", std::string{});
        id.country = doc.value("country", std::string{"US"});
        id.language = doc.value("language", std::string{"en"});
        return id;
    } catch (const nlohmann::json::exception&) {
        return std::nullopt;
    }
}

Device EnsureDevice() {
    std::lock_guard lock(g_mutex);

    auto ensure_synthetic = []() -> Device {
        if (g_device_cache && g_device_cache->synthetic &&
            IsValidSerial(g_device_cache->serial) &&
            IsValidSyntheticMac(g_device_cache->mac_hex)) {
            return *g_device_cache;
        }
        if (auto disk = LoadSyntheticDeviceFromDisk()) {
            if (!IsValidSyntheticMac(disk->mac_hex)) {
                disk->mac_hex = GenerateSyntheticDevice().mac_hex;
                SaveSyntheticDeviceToDisk(*disk);
            }
            g_device_cache = *disk;
            return *g_device_cache;
        }
        Device synthetic = GenerateSyntheticDevice();
        SaveSyntheticDeviceToDisk(synthetic);
        g_device_cache = synthetic;
        return *g_device_cache;
    };

    const auto& lfcs = HW::UniqueData::GetLocalFriendCodeSeedB();
    if (lfcs.IsValid()) {
        Device real_dev;
        real_dev.synthetic = false;
        static_assert(sizeof(HW::UniqueData::LocalFriendCodeSeedB) == 0x110);
        std::memcpy(real_dev.fcdcert.data(), &lfcs, sizeof(lfcs));

        Device fallback = ensure_synthetic();
        const auto& secure_info = HW::UniqueData::GetSecureInfoA();
        if (secure_info.IsValid()) {
            const auto& sn = secure_info.body.serial_number;
            const auto nul = std::find(sn.begin(), sn.end(), 0);
            std::string hw_serial(reinterpret_cast<const char*>(sn.data()),
                                  static_cast<std::size_t>(nul - sn.begin()));
            if (IsValidSerial(hw_serial)) {
                real_dev.serial = std::move(hw_serial);
            }
        }
        if (real_dev.serial.empty()) {
            real_dev.serial = fallback.serial;
        }
        real_dev.mac_hex = fallback.mac_hex;
        return real_dev;
    }

    return ensure_synthetic();
}

void ResetDeviceCacheForTest() {
    std::lock_guard lock(g_mutex);
    g_device_cache.reset();
}

u64 PrincipalIdToFriendCode(u32 pid) {
    if (pid == 0) {
        return 0;
    }
    const std::array<u8, 4> pid_le{
        static_cast<u8>(pid & 0xFF),
        static_cast<u8>((pid >> 8) & 0xFF),
        static_cast<u8>((pid >> 16) & 0xFF),
        static_cast<u8>((pid >> 24) & 0xFF),
    };
    std::array<u8, CryptoPP::SHA1::DIGESTSIZE> digest{};
    CryptoPP::SHA1 sha1;
    sha1.CalculateDigest(digest.data(), pid_le.data(), pid_le.size());
    const u64 checksum = static_cast<u64>(digest[0] >> 1);
    return (checksum << 32) | static_cast<u64>(pid);
}

bool IsValidFriendCode(u64 friend_code) {
    if (friend_code == 0 || (friend_code >> 32) > 127) {
        return false;
    }
    const u32 pid = static_cast<u32>(friend_code & 0xFFFFFFFFULL);
    return PrincipalIdToFriendCode(pid) == friend_code;
}

u32 FriendCodeToPrincipalId(u64 friend_code) {
    return IsValidFriendCode(friend_code) ? static_cast<u32>(friend_code & 0xFFFFFFFFULL) : 0;
}

std::string FormatFriendCode(u64 friend_code) {
    const std::string digits = fmt::format("{:012}", friend_code);
    if (digits.size() <= 8) {
        return digits;
    }
    return fmt::format("{}-{}-{}", digits.substr(0, 4), digits.substr(4, 4), digits.substr(8));
}

std::string Base64Encode(const std::vector<u8>& data) {
    return Base64Encode(data.data(), data.size());
}

std::string Base64Encode(const u8* data, std::size_t size) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!data || size == 0) {
        return {};
    }
    std::string out;
    out.reserve(((size + 2) / 3) * 4);
    for (std::size_t i = 0; i < size; i += 3) {
        const u32 b0 = data[i];
        const bool has1 = (i + 1) < size;
        const bool has2 = (i + 2) < size;
        const u32 b1 = has1 ? data[i + 1] : 0;
        const u32 b2 = has2 ? data[i + 2] : 0;
        const u32 triple = (b0 << 16) | (b1 << 8) | b2;

        out.push_back(kAlphabet[(triple >> 18) & 0x3F]);
        out.push_back(kAlphabet[(triple >> 12) & 0x3F]);
        out.push_back(has1 ? kAlphabet[(triple >> 6) & 0x3F] : '=');
        out.push_back(has2 ? kAlphabet[triple & 0x3F] : '=');
    }
    return out;
}

std::vector<u8> Base64Decode(std::string_view encoded) {
    static constexpr std::array<int, 256> kTable = [] {
        std::array<int, 256> t{};
        t.fill(-1);
        for (int i = 0; i < 26; ++i) {
            t[static_cast<unsigned char>('A' + i)] = i;
            t[static_cast<unsigned char>('a' + i)] = 26 + i;
        }
        for (int i = 0; i < 10; ++i) {
            t[static_cast<unsigned char>('0' + i)] = 52 + i;
        }
        t[static_cast<unsigned char>('+')] = 62;
        t[static_cast<unsigned char>('/')] = 63;
        t[static_cast<unsigned char>('=')] = -2;
        return t;
    }();

    std::string clean;
    clean.reserve(encoded.size());
    for (unsigned char ch : encoded) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        }
        if (kTable[ch] == -1) {
            return {};
        }
        clean.push_back(static_cast<char>(ch));
    }
    if (clean.empty()) {
        return {};
    }
    if (clean.size() % 4 == 1) {
        return {};
    }
    while (clean.size() % 4 != 0) {
        clean.push_back('=');
    }

    std::vector<u8> out;
    out.reserve((clean.size() / 4) * 3);
    for (std::size_t i = 0; i < clean.size(); i += 4) {
        const int v0 = kTable[static_cast<unsigned char>(clean[i])];
        const int v1 = kTable[static_cast<unsigned char>(clean[i + 1])];
        const int v2 = kTable[static_cast<unsigned char>(clean[i + 2])];
        const int v3 = kTable[static_cast<unsigned char>(clean[i + 3])];
        if (v0 < 0 || v1 < 0) {
            return {};
        }
        if (v2 == -2 && v3 != -2) {
            return {};
        }
        if ((v2 == -2 || v3 == -2) && i + 4 != clean.size()) {
            return {};
        }
        const u32 d0 = static_cast<u32>(v0);
        const u32 d1 = static_cast<u32>(v1);
        const u32 d2 = v2 >= 0 ? static_cast<u32>(v2) : 0U;
        const u32 d3 = v3 >= 0 ? static_cast<u32>(v3) : 0U;
        const u32 triple = (d0 << 18) | (d1 << 12) | (d2 << 6) | d3;
        out.push_back(static_cast<u8>((triple >> 16) & 0xFF));
        if (v2 >= 0) {
            out.push_back(static_cast<u8>((triple >> 8) & 0xFF));
        }
        if (v3 >= 0) {
            out.push_back(static_cast<u8>(triple & 0xFF));
        }
    }
    return out;
}

std::string NascBase64Encode(const std::vector<u8>& data) {
    std::string s = Base64Encode(data);
    for (char& ch : s) {
        if (ch == '+') {
            ch = '.';
        } else if (ch == '/') {
            ch = '-';
        } else if (ch == '=') {
            ch = '*';
        }
    }
    return s;
}

std::string NascBase64Encode(std::string_view text) {
    std::string s = Base64Encode(reinterpret_cast<const u8*>(text.data()), text.size());
    for (char& ch : s) {
        if (ch == '+') {
            ch = '.';
        } else if (ch == '/') {
            ch = '-';
        } else if (ch == '=') {
            ch = '*';
        }
    }
    return s;
}

std::vector<u8> NascBase64DecodeBytes(std::string_view encoded) {
    std::string s(encoded);
    for (char& ch : s) {
        if (ch == '.') {
            ch = '+';
        } else if (ch == '-') {
            ch = '/';
        } else if (ch == '*') {
            ch = '=';
        }
    }
    return Base64Decode(s);
}

std::string NascBase64DecodeString(std::string_view encoded) {
    const std::vector<u8> bytes = NascBase64DecodeBytes(encoded);
    return std::string(bytes.begin(), bytes.end());
}

std::string ClientHeaderValue() {
#if defined(__ANDROID__)
    constexpr const char* openpak_os = " (android)";
#elif defined(_WIN32)
    constexpr const char* openpak_os = " (windows)";
#elif defined(__APPLE__) && TARGET_OS_IPHONE
    constexpr const char* openpak_os = " (ios)";
#elif defined(__APPLE__)
    constexpr const char* openpak_os = " (macos)";
#elif defined(__linux__)
    constexpr const char* openpak_os = " (linux)";
#else
    constexpr const char* openpak_os = "";
#endif
    return fmt::format("azahar/{}{}", Common::g_build_version, openpak_os);
}

bool TryDecodeMiiBytes(const Identity& identity, std::array<u8, 0x60>& out) {
    if (identity.mii_data_b64.empty()) {
        return false;
    }
    const std::vector<u8> bytes = Base64Decode(identity.mii_data_b64);
    Mii::ChecksummedMiiData mii{};
    if (bytes.size() == sizeof(Mii::ChecksummedMiiData)) {
        std::memcpy(&mii, bytes.data(), sizeof(mii));
        if (!mii.IsChecksumValid()) {
            mii.FixChecksum();
        }
    } else if (bytes.size() == sizeof(Mii::MiiData)) {
        Mii::MiiData raw_mii{};
        std::memcpy(&raw_mii, bytes.data(), sizeof(raw_mii));
        mii.SetMiiData(raw_mii);
    } else {
        return false;
    }
    static_assert(sizeof(Mii::ChecksummedMiiData) == 0x60);
    std::memcpy(out.data(), &mii, sizeof(mii));
    return true;
}

} // namespace OpenPak3DSIdentity
