// Copyright 2026 OpenPak
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "common/file_util.h"
#include "common/scope_exit.h"
#include "core/openpak_3ds_identity.h"
#include "core/openpak_profile.h"

TEST_CASE("OpenPakProfile redirect, override, and dev domain rules", "[core][openpak]") {
    OpenPakProfile::ResetForTest();
    SCOPE_EXIT({ OpenPakProfile::ResetForTest(); });

    SECTION("Built-in socket redirects before profile fetch") {
        REQUIRE(OpenPakProfile::ServerAddress() == "145.241.199.19");
        REQUIRE(OpenPakProfile::NatAddress() == "145.241.228.207");
        REQUIRE(OpenPakProfile::MapSocketHost("nasc.nintendowifi.net") == "nasc.openpak.org");
        REQUIRE(OpenPakProfile::MapSocketHost("nasc.dev.nintendowifi.net") == "nasc.openpak.org");
        REQUIRE(OpenPakProfile::MapSocketHost("account.dev.nintendo.net") == "account.openpak.org");
        REQUIRE(OpenPakProfile::MapSocketHost("nncs2.app.nintendowifi.net") == "145.241.228.207");
        REQUIRE(OpenPakProfile::MapSocketHost("conntest.nintendowifi.net").empty());
        REQUIRE(OpenPakProfile::MapSocketHost("example.com").empty());
    }

    SECTION("Applied JSON profile with overrides, exact, never, and dev collapsing") {
        const std::string profile_json = R"json({
            "version": 3,
            "platform": "3ds",
            "server": { "address": "203.0.113.10" },
            "redirect": {
                "suffixes": [".nintendo.net", ".nintendowifi.net", ".openpak.org"],
                "exact": ["special.nintendo.co.jp"],
                "never": ["conntest.nintendowifi.net"],
                "overrides": {
                    "nncs2.app.nintendowifi.net": "203.0.113.20"
                }
            }
        })json";

        REQUIRE(OpenPakProfile::ApplyJsonForTest(profile_json, "fetched"));
        REQUIRE(OpenPakProfile::ServerAddress() == "203.0.113.10");
        REQUIRE(OpenPakProfile::NatAddress() == "203.0.113.20");

        REQUIRE(OpenPakProfile::MapHost("nasc.nintendowifi.net") == "nasc.openpak.org");
        REQUIRE(OpenPakProfile::MapHost("nasc.dev.nintendowifi.net") == "nasc.openpak.org");
        REQUIRE(OpenPakProfile::MapHost("account.dev.nintendo.net") == "account.openpak.org");
        REQUIRE(OpenPakProfile::MapHost("special.nintendo.co.jp") == "special.openpak.org");
        // Non-matching exact entry must NOT rewrite other nintendo.co.jp hosts.
        REQUIRE(OpenPakProfile::MapHost("other.nintendo.co.jp").empty());
        REQUIRE(OpenPakProfile::MapHost("conntest.nintendowifi.net").empty());
        REQUIRE(OpenPakProfile::MapHost("api.openpak.org").empty());

        REQUIRE(OpenPakProfile::MapSocketHost("nncs2.app.nintendowifi.net") == "203.0.113.20");
        REQUIRE(OpenPakProfile::MapSocketHost("nncs2.app.openpak.org") == "203.0.113.20");
        REQUIRE(OpenPakProfile::MapSocketHost("conntest.nintendowifi.net").empty());
    }

    SECTION("Rejects loopback or malformed redirect.overrides literal") {
        const std::string bad_override = R"json({
            "version": 1,
            "platform": "3ds",
            "redirect": {
                "suffixes": [".nintendowifi.net"],
                "overrides": {
                    "nncs2.app.nintendowifi.net": "127.0.0.1"
                }
            }
        })json";
        REQUIRE_FALSE(OpenPakProfile::ApplyJsonForTest(bad_override));
    }

    SECTION("Validates CA URL/SHA-256 and loads pinned openpak/ca.pem") {
        const std::string prev_config = FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir);
        const std::filesystem::path test_cfg =
            std::filesystem::current_path() / "openpak_test_ca_cfg";
        std::filesystem::create_directories(test_cfg / "openpak");
        FileUtil::UpdateUserPath(FileUtil::UserPath::ConfigDir, test_cfg.string() + "/");
        SCOPE_EXIT({
            FileUtil::UpdateUserPath(FileUtil::UserPath::ConfigDir, prev_config);
            std::error_code ec;
            std::filesystem::remove_all(test_cfg, ec);
        });

        const std::string dummy_pem =
            "-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----\n";
        const std::string sha_hex =
            "8010bfcee1842b2a4ce8f67c3e9455f0188f7a15bf39ec61a26feb75cd785821";

        const std::string bad_ca_json = R"json({
            "version": 1,
            "platform": "3ds",
            "ca": {
                "url": "https://openpak.org/api/v1/network/ca.pem",
                "sha256": "not-a-sha"
            }
        })json";
        REQUIRE_FALSE(OpenPakProfile::ApplyJsonForTest(bad_ca_json));

        const std::string good_ca_json = fmt::format(R"json({{
            "version": 1,
            "platform": "3ds",
            "ca": {{
                "url": "https://openpak.org/api/v1/network/ca.pem",
                "sha256": "{}"
            }}
        }})json",
                                                     sha_hex);
        REQUIRE(OpenPakProfile::ApplyJsonForTest(good_ca_json));
        REQUIRE(FileUtil::WriteStringToFile(
                    false, (test_cfg / "openpak" / "ca.pem").string(), dummy_pem) ==
                dummy_pem.size());
        REQUIRE(OpenPakProfile::EnsureCaPem() == dummy_pem);
    }
}

TEST_CASE("OpenPak3DSIdentity encoding, friend codes, JSON, and device persistence",
          "[core][openpak]") {
    SECTION("NASC and standard Base64 roundtrip") {
        // 0xFB, 0xFF, 0xBF, 0x3E encodes to "+/+/Pg==" -> NASC ".-/-Pg**"
        const std::vector<u8> raw{0xFB, 0xFF, 0xBF, 0x3E};
        const std::string std_b64 = OpenPak3DSIdentity::Base64Encode(raw);
        REQUIRE(std_b64.find('+') != std::string::npos);
        REQUIRE(std_b64.find('/') != std::string::npos);
        REQUIRE(std_b64.back() == '=');
        REQUIRE(OpenPak3DSIdentity::Base64Decode(std_b64) == raw);

        const std::string nasc_b64 = OpenPak3DSIdentity::NascBase64Encode(raw);
        REQUIRE(nasc_b64.find('+') == std::string::npos);
        REQUIRE(nasc_b64.find('/') == std::string::npos);
        REQUIRE(nasc_b64.find('=') == std::string::npos);
        REQUIRE(nasc_b64.find('.') != std::string::npos);
        REQUIRE(nasc_b64.find('-') != std::string::npos);
        REQUIRE(nasc_b64.back() == '*');
        REQUIRE(OpenPak3DSIdentity::NascBase64DecodeBytes(nasc_b64) == raw);

        const std::string text_enc = OpenPak3DSIdentity::NascBase64Encode("LOGIN");
        REQUIRE(text_enc == "TE9HSU4*");
        REQUIRE(OpenPak3DSIdentity::NascBase64DecodeString(text_enc) == "LOGIN");
    }

    SECTION("Friend code derivation and validation") {
        const u32 pid = 1000001234U;
        const u64 fc = OpenPak3DSIdentity::PrincipalIdToFriendCode(pid);
        REQUIRE(fc != 0);
        REQUIRE((fc & 0xFFFFFFFFULL) == pid);
        REQUIRE((fc >> 32) <= 127);
        REQUIRE(OpenPak3DSIdentity::IsValidFriendCode(fc));
        REQUIRE(OpenPak3DSIdentity::FriendCodeToPrincipalId(fc) == pid);
        REQUIRE_FALSE(OpenPak3DSIdentity::IsValidFriendCode(fc ^ (1ULL << 32)));
        REQUIRE(OpenPak3DSIdentity::FriendCodeToPrincipalId(fc ^ 0x100000000ULL) == 0);
        const std::string formatted = OpenPak3DSIdentity::FormatFriendCode(fc);
        REQUIRE(formatted.size() == 14);
        REQUIRE(formatted[4] == '-');
        REQUIRE(formatted[9] == '-');
    }

    SECTION("ParseFromJson decodes password_cache to 64 lowercase hex chars") {
        // 32 zero-indexed bytes 0x00..0x1f in standard base64
        const std::string payload = R"json({
            "account_id": "acc_123",
            "pid": 1000001234,
            "username": "testplayer",
            "nex_password": "secret_nex_password",
            "password_cache": "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=",
            "mii_name": "Tester",
            "country": "US",
            "language": "en"
        })json";
        const auto parsed = OpenPak3DSIdentity::ParseFromJson(payload);
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->pid == 1000001234U);
        REQUIRE(parsed->username == "testplayer");
        REQUIRE(parsed->nex_password == "secret_nex_password");
        REQUIRE(parsed->password_cache_hex ==
                "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
        REQUIRE(OpenPak3DSIdentity::IsValidFriendCode(parsed->friend_code));
    }

    SECTION("Identity and synthetic device persistence on disk") {
        const std::string prev_config = FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir);
        const std::filesystem::path test_cfg =
            std::filesystem::current_path() / "openpak_test_cfg";
        std::filesystem::create_directories(test_cfg);
        FileUtil::UpdateUserPath(FileUtil::UserPath::ConfigDir, test_cfg.string() + "/");
        OpenPak3DSIdentity::ResetDeviceCacheForTest();
        OpenPak3DSIdentity::SetForTest(std::nullopt);
        SCOPE_EXIT({
            OpenPak3DSIdentity::Clear();
            OpenPak3DSIdentity::ResetDeviceCacheForTest();
            FileUtil::UpdateUserPath(FileUtil::UserPath::ConfigDir, prev_config);
            std::error_code ec;
            std::filesystem::remove_all(test_cfg, ec);
        });

        const auto dev1 = OpenPak3DSIdentity::EnsureDevice();
        REQUIRE(dev1.serial.size() == 11);
        REQUIRE(dev1.serial[0] == 'C');
        REQUIRE(dev1.mac_hex.size() == 12);
        REQUIRE(dev1.mac_hex.starts_with("001b7a"));

        OpenPak3DSIdentity::ResetDeviceCacheForTest();
        const auto dev2 = OpenPak3DSIdentity::EnsureDevice();
        REQUIRE(dev2.fcdcert == dev1.fcdcert);
        REQUIRE(dev2.serial == dev1.serial);
        REQUIRE(dev2.mac_hex == dev1.mac_hex);

        OpenPak3DSIdentity::Identity id;
        id.account_id = "acc_disk";
        id.pid = 1000009876U;
        id.username = "diskuser";
        id.nex_password = "pw";
        id.password_cache_hex = std::string(64, 'a');
        OpenPak3DSIdentity::Set(id);
        OpenPak3DSIdentity::SetForTest(std::nullopt);
        REQUIRE(OpenPak3DSIdentity::LoadFromDisk());
        const auto loaded = OpenPak3DSIdentity::Current();
        REQUIRE(loaded.has_value());
        REQUIRE(loaded->pid == 1000009876U);
        REQUIRE(loaded->password_cache_hex == std::string(64, 'a'));
    }

    SECTION("ClientHeaderValue format") {
        REQUIRE(OpenPak3DSIdentity::ClientHeaderValue().starts_with("azahar/"));
    }
}
