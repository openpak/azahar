// Copyright 2026 OpenPak
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "common/common_types.h"

namespace OpenPak3DSIdentity {

struct Identity {
    std::string account_id;
    u32 pid = 0;
    std::string username;
    std::string friend_code_str;
    u64 friend_code = 0;
    std::string nex_password;
    std::string password_cache_hex; // 64 lowercase hex chars decoded from base64 password_cache
    std::string mii_name;
    std::string mii_data_b64;
    std::string country;
    std::string language;
};

struct Device {
    std::array<u8, 0x110> fcdcert{};
    std::string serial;
    std::string mac_hex;
    bool synthetic = true;
};

// Persisted signed-in 3DS identity (<ConfigDir>/openpak_3ds_identity.json).
bool LoadFromDisk();
void Set(Identity identity);
void Clear();
std::optional<Identity> Current();
bool IsSignedIn();
void SetForTest(std::optional<Identity> identity);

// Parses GET /api/v1/me/3ds JSON. Returns nullopt if invalid or missing a valid 32-bit PID.
std::optional<Identity> ParseFromJson(const std::string& body);

// Returns real LocalFriendCodeSeedB/SecureInfoA when valid; otherwise loads or generates and
// persists a synthetic console device (<ConfigDir>/openpak_3ds_device.json).
Device EnsureDevice();
void ResetDeviceCacheForTest();

// 3DS friend code <-> principal ID math (3dbrew / nn-account FriendCodeForPID).
u64 PrincipalIdToFriendCode(u32 pid);
bool IsValidFriendCode(u64 friend_code);
u32 FriendCodeToPrincipalId(u64 friend_code);
std::string FormatFriendCode(u64 friend_code);

// Standard Base64 (RFC 4648).
std::string Base64Encode(const std::vector<u8>& data);
std::string Base64Encode(const u8* data, std::size_t size);
std::vector<u8> Base64Decode(std::string_view encoded);

// Nintendo NASC Base64: standard Base64 with '+' -> '.', '/' -> '-', '=' -> '*'.
std::string NascBase64Encode(const std::vector<u8>& data);
std::string NascBase64Encode(std::string_view text);
std::vector<u8> NascBase64DecodeBytes(std::string_view encoded);
std::string NascBase64DecodeString(std::string_view encoded);

// "azahar/<version> (<os>)" matching openpak::Platform::ClientHeader().
std::string ClientHeaderValue();

// Decodes identity.mii_data_b64 into a 0x60-byte ChecksummedMiiData buffer (handling both 0x60
// and 0x5C payloads and ensuring a valid CRC-16). Returns false if unavailable or malformed.
bool TryDecodeMiiBytes(const Identity& identity, std::array<u8, 0x60>& out);

} // namespace OpenPak3DSIdentity
