// Copyright 2015-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <fmt/format.h>
#include <httplib.h>

#include "common/archives.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/applets/mii_selector.h"
#include "core/hle/ipc_helpers.h"
#include "core/hle/kernel/event.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/thread.h"
#include "core/hle/mii.h"
#include "core/hle/result.h"
#include "core/hle/service/cfg/cfg.h"
#include "core/hle/service/frd/frd.h"
#include "core/hle/service/frd/frd_a.h"
#include "core/hle/service/frd/frd_u.h"
#include "core/loader/loader.h"
#include "core/openpak_3ds_identity.h"
#include "core/openpak_profile.h"

SERVICE_CONSTRUCT_IMPL(Service::FRD::Module)

namespace Service::FRD {
namespace {

constexpr u16 kNncsPrimaryPort = 10025;
constexpr u16 kNncsSecondaryPort = 10125;
constexpr std::size_t kMaxNotifications = 128;

#ifdef _WIN32
using UdpHandle = SOCKET;
constexpr UdpHandle kInvalidUdp = INVALID_SOCKET;
#define FRD_CLOSE_SOCKET closesocket
#else
using UdpHandle = int;
constexpr UdpHandle kInvalidUdp = -1;
#define FRD_CLOSE_SOCKET close
#endif

#ifdef __ANDROID__
const std::string& AndroidRoots() {
    static const std::string roots = [] {
        std::string pem;
        for (const char* dir :
             {"/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts"}) {
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                std::ifstream file(entry.path(), std::ios::binary);
                std::stringstream buffer;
                buffer << file.rdbuf();
                pem += buffer.str();
                pem += '\n';
            }
            if (!pem.empty()) {
                break;
            }
        }
        return pem;
    }();
    return roots;
}
#endif

template <std::size_t N>
void CopyStringToFixedBuffer(std::array<char, N>& dst, std::string_view src) {
    dst.fill(0);
    if constexpr (N > 1) {
        const std::size_t copy_len = std::min(src.size(), N - 1);
        std::memcpy(dst.data(), src.data(), copy_len);
    }
}

std::string ReadAsciiFromFixed(const char* src, std::size_t max_len) {
    const char* nul = static_cast<const char*>(std::memchr(src, '\0', max_len));
    const std::size_t len = nul ? static_cast<std::size_t>(nul - src) : max_len;
    return std::string(src, len);
}

std::string UrlEncodeNascValue(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '-' || c == '_' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out += fmt::format("%{:02X}", c);
        }
    }
    return out;
}

std::string UrlDecodeComponent(std::string_view value) {
    auto hex_val = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') {
            return ch - '0';
        }
        if (ch >= 'A' && ch <= 'F') {
            return ch - 'A' + 10;
        }
        if (ch >= 'a' && ch <= 'f') {
            return ch - 'a' + 10;
        }
        return -1;
    };
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' && i + 2 < value.size()) {
            const int hi = hex_val(value[i + 1]);
            const int lo = hex_val(value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(value[i] == '+' ? ' ' : value[i]);
    }
    return out;
}

std::map<std::string, std::string> ParseFormResponse(std::string_view body) {
    std::map<std::string, std::string> params;
    std::size_t pos = 0;
    while (pos <= body.size()) {
        const std::size_t amp = body.find('&', pos);
        const std::string_view pair =
            amp == std::string_view::npos ? body.substr(pos) : body.substr(pos, amp - pos);
        if (const std::size_t eq = pair.find('='); eq != std::string_view::npos) {
            std::string key = UrlDecodeComponent(pair.substr(0, eq));
            std::string val = UrlDecodeComponent(pair.substr(eq + 1));
            params.emplace(std::move(key), std::move(val));
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return params;
}

s64 DaysFromCivil(s64 y, unsigned m, unsigned d) {
    y -= m <= 2;
    const s64 era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<s64>(doe) - 719468;
}

struct ParsedNascDateTime {
    u64 nex_timestamp = 0;
    u64 time_diff_ns = 0;
};

ParsedNascDateTime ParseNascDateTime(std::string_view dt) {
    ParsedNascDateTime out{};
    if (dt.size() != 14 ||
        !std::all_of(dt.begin(), dt.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return out;
    }
    auto digits = [&](std::size_t off, std::size_t len) -> u64 {
        u64 val = 0;
        for (std::size_t i = 0; i < len; ++i) {
            val = val * 10 + static_cast<u64>(dt[off + i] - '0');
        }
        return val;
    };
    const u64 year = digits(0, 4);
    const u64 month = digits(4, 2);
    const u64 day = digits(6, 2);
    const u64 hour = digits(8, 2);
    const u64 minute = digits(10, 2);
    const u64 second = digits(12, 2);

    out.nex_timestamp =
        (year << 26) | (month << 22) | (day << 17) | (hour << 12) | (minute << 6) | second;

    if (month >= 1 && month <= 12 && day >= 1 && day <= 31) {
        const s64 days = DaysFromCivil(static_cast<s64>(year), static_cast<unsigned>(month),
                                       static_cast<unsigned>(day));
        const s64 server_epoch =
            days * 86400 + static_cast<s64>(hour) * 3600 + static_cast<s64>(minute) * 60 +
            static_cast<s64>(second);
        const s64 local_epoch = static_cast<s64>(std::time(nullptr));
        const s64 diff = server_epoch - local_epoch;
        out.time_diff_ns = diff > 0 ? static_cast<u64>(diff) * 1'000'000'000ULL : 0ULL;
    }
    return out;
}

std::string CurrentDevTimeYYMMDDHHMMSS() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    return fmt::format("{:02d}{:02d}{:02d}{:02d}{:02d}{:02d}", (utc.tm_year + 1900) % 100,
                       utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
}

std::vector<u8> Utf8ToUtf16LeBytes(std::string_view utf8, std::size_t max_chars) {
    std::u16string utf16 = Common::UTF8ToUTF16(utf8);
    if (utf16.size() > max_chars) {
        utf16.resize(max_chars);
    }
    std::vector<u8> bytes;
    bytes.reserve(utf16.size() * 2);
    for (char16_t ch : utf16) {
        const u16 v = static_cast<u16>(ch);
        bytes.push_back(static_cast<u8>(v & 0xFF));
        bytes.push_back(static_cast<u8>((v >> 8) & 0xFF));
    }
    return bytes;
}

std::vector<u8> Utf16NullTerminatedPrefixBytes(const char16_t* data, std::size_t max_chars) {
    std::size_t len = 0;
    while (len < max_chars && data[len] != u'\0') {
        ++len;
    }
    std::vector<u8> bytes;
    bytes.reserve(len * 2);
    for (std::size_t i = 0; i < len; ++i) {
        const u16 v = static_cast<u16>(data[i]);
        bytes.push_back(static_cast<u8>(v & 0xFF));
        bytes.push_back(static_cast<u8>((v >> 8) & 0xFF));
    }
    return bytes;
}

std::pair<std::string, std::string> ResolveNascEndpoint() {
    if (const char* env = std::getenv("OPENPAK_NASC_URL"); env && *env != '\0') {
        const std::string raw(env);
        const std::string lower = Common::ToLower(raw);
        if (lower.starts_with("https://") || lower.starts_with("http://127.0.0.1") ||
            lower.starts_with("http://localhost") || lower.starts_with("http://[::1]")) {
            const std::size_t scheme_end = raw.find("://");
            const std::size_t path_start = raw.find('/', scheme_end + 3);
            if (path_start == std::string::npos) {
                return {raw, "/ac"};
            }
            std::string path = raw.substr(path_start);
            return {raw.substr(0, path_start), path.empty() ? "/ac" : std::move(path)};
        }
    }
    std::string host = OpenPakProfile::MapHost("nasc.nintendowifi.net");
    if (host.empty()) {
        host = "nasc.openpak.org";
    }
    return {"https://" + host, "/ac"};
}

struct NascResponse {
    u32 http_status = 0;
    u32 returncd = 0;
    std::string locator_host = "0.0.0.0";
    u16 locator_port = 0;
    std::string token_raw;
    std::string svc_host;
    std::string svc_token_raw;
    u8 status_data = 0;
    u64 server_time = 0;
    u64 time_diff_ns = 0;
};

NascResponse PerformNascRequest(const std::string& action, u64 title_id, u32 game_server_id,
                                u8 sdk_major, u8 sdk_minor, const std::vector<u8>& ingamesn_bytes,
                                const std::string& keyhash, const std::string& svc,
                                const OpenPak3DSIdentity::Identity& identity,
                                const OpenPak3DSIdentity::Device& device) {
    NascResponse out;
    const auto [base_url, path] = ResolveNascEndpoint();
    const std::string title_hex = fmt::format("{:016X}", title_id);
    const std::string game_hex = fmt::format("{:08X}", game_server_id);
    const std::string sdk_ver = fmt::format("{:02d}{:02d}00", sdk_major, sdk_minor);
    const std::string passwd =
        !identity.password_cache_hex.empty() ? identity.password_cache_hex : identity.nex_password;
    const std::vector<u8> fcdcert(device.fcdcert.begin(), device.fcdcert.end());
    const std::string devname_src =
        !identity.mii_name.empty() ? identity.mii_name : identity.username;
    const std::vector<u8> devname_bytes = Utf8ToUtf16LeBytes(devname_src, 10);

    std::vector<std::pair<std::string, std::string>> fields = {
        {"action", OpenPak3DSIdentity::NascBase64Encode(action)},
        {"fcdcert", OpenPak3DSIdentity::NascBase64Encode(fcdcert)},
        {"csnum", OpenPak3DSIdentity::NascBase64Encode(device.serial)},
        {"macadr", OpenPak3DSIdentity::NascBase64Encode(device.mac_hex)},
        {"titleid", OpenPak3DSIdentity::NascBase64Encode(title_hex)},
        {"gameid", OpenPak3DSIdentity::NascBase64Encode(game_hex)},
        {"servertype", OpenPak3DSIdentity::NascBase64Encode("L1")},
        {"fpdver", OpenPak3DSIdentity::NascBase64Encode("000F")},
        {"sdkver", OpenPak3DSIdentity::NascBase64Encode(sdk_ver)},
        {"gamecd", OpenPak3DSIdentity::NascBase64Encode("----")},
        {"gamever", OpenPak3DSIdentity::NascBase64Encode("0010")},
        {"mediatype", OpenPak3DSIdentity::NascBase64Encode("0")},
        {"makercd", OpenPak3DSIdentity::NascBase64Encode("00")},
        {"unitcd", OpenPak3DSIdentity::NascBase64Encode("2")},
        {"bssid", OpenPak3DSIdentity::NascBase64Encode("000000000000")},
        {"apinfo", OpenPak3DSIdentity::NascBase64Encode("04:0000000000")},
        {"devname", OpenPak3DSIdentity::NascBase64Encode(devname_bytes)},
        {"devtime", OpenPak3DSIdentity::NascBase64Encode(CurrentDevTimeYYMMDDHHMMSS())},
        {"lang", OpenPak3DSIdentity::NascBase64Encode("01")},
        {"region", OpenPak3DSIdentity::NascBase64Encode("01")},
        {"userid", OpenPak3DSIdentity::NascBase64Encode(std::to_string(identity.pid))},
        {"passwd", OpenPak3DSIdentity::NascBase64Encode(passwd)},
    };
    if (action == "LOGIN") {
        fields.emplace_back("ingamesn", OpenPak3DSIdentity::NascBase64Encode(ingamesn_bytes));
    } else if (action == "SVCLOC") {
        fields.emplace_back("keyhash", OpenPak3DSIdentity::NascBase64Encode(keyhash));
        fields.emplace_back("svc", OpenPak3DSIdentity::NascBase64Encode(svc));
    }

    std::string body;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i > 0) {
            body.push_back('&');
        }
        body += fields[i].first;
        body.push_back('=');
        body += UrlEncodeNascValue(fields[i].second);
    }

    LOG_INFO(Service_FRD, "OpenPak NASC {}: endpoint={}{} titleid={} gameid={} pid={}", action,
             base_url, path, title_hex, game_hex, identity.pid);

    httplib::Client client(base_url);
    if (base_url.starts_with("https://")) {
        const std::string ca_pem = OpenPakProfile::EnsureCaPem();
        if (!ca_pem.empty()) {
            client.load_ca_cert_store(ca_pem.data(), ca_pem.size());
        } else {
#ifdef __ANDROID__
            client.load_ca_cert_store(AndroidRoots().data(), AndroidRoots().size());
#endif
        }
    }
    client.set_connection_timeout(5);
    client.set_read_timeout(10);
    client.set_follow_location(false);

    const httplib::Headers headers{
        {"X-GameId", game_hex},
        {"User-Agent", "CTR FPD/000F"},
        {"X-OpenPak-Client", OpenPak3DSIdentity::ClientHeaderValue()},
    };

    const auto res = client.Post(path, headers, body, "application/x-www-form-urlencoded");
    if (!res) {
        LOG_WARNING(Service_FRD, "OpenPak NASC {} failed: {}", action,
                    httplib::to_string(res.error()));
        return out;
    }

    out.http_status = static_cast<u32>(res->status);
    if (res->status != 200) {
        LOG_WARNING(Service_FRD, "OpenPak NASC {} HTTP {}", action, res->status);
        return out;
    }

    const auto params = ParseFormResponse(res->body);
    std::string returncd_str;
    if (auto it = params.find("returncd"); it != params.end()) {
        returncd_str = OpenPak3DSIdentity::NascBase64DecodeString(it->second);
        try {
            if (!returncd_str.empty() &&
                std::all_of(returncd_str.begin(), returncd_str.end(),
                            [](unsigned char c) { return std::isdigit(c) != 0; })) {
                out.returncd = static_cast<u32>(std::stoul(returncd_str));
            }
        } catch (...) {
            out.returncd = 0;
        }
    }

    if (auto it = params.find("datetime"); it != params.end()) {
        const auto parsed_dt =
            ParseNascDateTime(OpenPak3DSIdentity::NascBase64DecodeString(it->second));
        out.server_time = parsed_dt.nex_timestamp;
        out.time_diff_ns = parsed_dt.time_diff_ns;
    }

    std::string locator_decoded;
    if (auto it = params.find("locator"); it != params.end()) {
        locator_decoded = OpenPak3DSIdentity::NascBase64DecodeString(it->second);
        const std::size_t colon = locator_decoded.rfind(':');
        if (colon != std::string::npos) {
            out.locator_host = locator_decoded.substr(0, colon);
            try {
                out.locator_port = static_cast<u16>(std::stoul(locator_decoded.substr(colon + 1)));
            } catch (...) {
                out.locator_port = 0;
            }
        } else if (!locator_decoded.empty()) {
            out.locator_host = locator_decoded;
        }
    }

    if (auto it = params.find("token"); it != params.end()) {
        // nn-account hashes and stores the raw NASC-encoded token string verbatim.
        out.token_raw = it->second;
    }
    if (auto it = params.find("svchost"); it != params.end()) {
        out.svc_host = OpenPak3DSIdentity::NascBase64DecodeString(it->second);
    }
    if (auto it = params.find("servicetoken"); it != params.end()) {
        out.svc_token_raw = it->second;
    }
    if (auto it = params.find("statusdata"); it != params.end()) {
        const std::string status_decoded = OpenPak3DSIdentity::NascBase64DecodeString(it->second);
        if (!status_decoded.empty()) {
            out.status_data = static_cast<u8>(status_decoded[0]);
        }
    }

    LOG_INFO(Service_FRD, "OpenPak NASC {} result: http={} returncd={} locator={}", action,
             out.http_status, returncd_str, locator_decoded);
    return out;
}

class UdpSocketGuard {
public:
    UdpSocketGuard() {
#ifdef _WIN32
        static const bool started = [] {
            WSADATA data{};
            return WSAStartup(MAKEWORD(2, 2), &data) == 0;
        }();
        (void)started;
#endif
        handle = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (handle != kInvalidUdp) {
            sockaddr_in any{};
            any.sin_family = AF_INET;
            ::bind(handle, reinterpret_cast<sockaddr*>(&any), sizeof(any));
        }
    }
    ~UdpSocketGuard() {
        if (handle != kInvalidUdp) {
            FRD_CLOSE_SOCKET(handle);
        }
    }
    UdpSocketGuard(const UdpSocketGuard&) = delete;
    UdpSocketGuard& operator=(const UdpSocketGuard&) = delete;

    UdpHandle handle = kInvalidUdp;
};

std::optional<u32> ResolveIPv4(const std::string& host) {
    if (host.empty()) {
        return std::nullopt;
    }
    in_addr parsed{};
    if (inet_pton(AF_INET, host.c_str(), &parsed) == 1) {
        return parsed.s_addr;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) {
        return std::nullopt;
    }
    std::optional<u32> addr;
    for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
        if (p->ai_family == AF_INET && p->ai_addrlen >= sizeof(sockaddr_in)) {
            addr = reinterpret_cast<const sockaddr_in*>(p->ai_addr)->sin_addr.s_addr;
            break;
        }
    }
    freeaddrinfo(res);
    return addr;
}

u32 Be32(const unsigned char* data) {
    return (u32{data[0]} << 24) | (u32{data[1]} << 16) | (u32{data[2]} << 8) | u32{data[3]};
}

struct NncsEndpoint {
    u32 address = 0; // network order
    u16 port = 0;    // host order

    bool operator<(const NncsEndpoint& o) const {
        return std::pair{address, port} < std::pair{o.address, o.port};
    }
    bool operator==(const NncsEndpoint& o) const = default;
};

struct NncsReply {
    u32 ext_port = 0;
    u32 ext_addr = 0;
};

std::map<NncsEndpoint, NncsReply> ProbeNncs(UdpSocketGuard& sock, u32 type,
                                            const std::vector<NncsEndpoint>& targets,
                                            const std::vector<NncsEndpoint>& match_from) {
    std::map<NncsEndpoint, NncsReply> replies;
    if (sock.handle == kInvalidUdp || targets.empty()) {
        return replies;
    }

    std::array<unsigned char, 16> packet{};
    packet[0] = static_cast<unsigned char>(type >> 24);
    packet[1] = static_cast<unsigned char>(type >> 16);
    packet[2] = static_cast<unsigned char>(type >> 8);
    packet[3] = static_cast<unsigned char>(type);

    for (int round = 0; round < 3; ++round) {
        for (const NncsEndpoint& t : targets) {
            if (!match_from.empty() && replies.contains(t)) {
                continue;
            }
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_addr.s_addr = t.address;
            to.sin_port = htons(t.port);
            ::sendto(sock.handle, reinterpret_cast<const char*>(packet.data()),
                     static_cast<int>(packet.size()), 0, reinterpret_cast<const sockaddr*>(&to),
                     sizeof(to));
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
        while (true) {
            const auto left = std::chrono::duration_cast<std::chrono::microseconds>(
                deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0) {
                break;
            }
            fd_set read_set;
            FD_ZERO(&read_set);
            FD_SET(sock.handle, &read_set);
            timeval tv{static_cast<decltype(timeval::tv_sec)>(left.count() / 1000000),
                       static_cast<decltype(timeval::tv_usec)>(left.count() % 1000000)};
            if (::select(static_cast<int>(sock.handle) + 1, &read_set, nullptr, nullptr, &tv) <= 0) {
                break;
            }

            std::array<unsigned char, 64> buf{};
            sockaddr_in sender{};
            socklen_t sender_len = sizeof(sender);
            const auto n = ::recvfrom(sock.handle, reinterpret_cast<char*>(buf.data()),
                                      static_cast<int>(buf.size()), 0,
                                      reinterpret_cast<sockaddr*>(&sender), &sender_len);
            if (n < 16 || Be32(buf.data()) != type) {
                continue;
            }
            const NncsEndpoint key{sender.sin_addr.s_addr, ntohs(sender.sin_port)};
            if (!match_from.empty() &&
                std::find(match_from.begin(), match_from.end(), key) == match_from.end()) {
                continue;
            }
            u32 ext_addr = 0;
            std::memcpy(&ext_addr, buf.data() + 8, 4);
            replies[key] = {Be32(buf.data() + 4), ext_addr};

            if (match_from.empty() || replies.size() == match_from.size()) {
                return replies;
            }
        }
    }
    return replies;
}

struct NatPropertiesResult {
    u32 mapping_type = 0;
    u32 filtering_type = 0;
    u32 port_increment = 0;
};

NatPropertiesResult RunNncsProbe(const std::string& primary_host, const std::string& secondary_host) {
    NatPropertiesResult out;
    const auto p_ip = ResolveIPv4(primary_host);
    if (!p_ip) {
        return out;
    }
    const auto s_ip = ResolveIPv4(secondary_host);
    const NncsEndpoint p1{*p_ip, kNncsPrimaryPort};
    const NncsEndpoint p2{*p_ip, kNncsSecondaryPort};

    std::vector<NncsEndpoint> map_targets = {p1, p2};
    std::optional<NncsEndpoint> s1;
    if (s_ip && *s_ip != *p_ip) {
        s1 = NncsEndpoint{*s_ip, kNncsPrimaryPort};
        map_targets.push_back(*s1);
    }

    UdpSocketGuard map_sock;
    const auto mapped = ProbeNncs(map_sock, 1, map_targets, map_targets);
    const auto it_p1 = mapped.find(p1);
    if (it_p1 == mapped.end()) {
        return out;
    }

    const u32 p1_port = it_p1->second.ext_port;
    const u32 p1_addr = it_p1->second.ext_addr;
    out.mapping_type = 1; // Endpoint-Independent Mapping unless differing mapping observed

    if (s1) {
        if (const auto it_s1 = mapped.find(*s1); it_s1 != mapped.end()) {
            if (it_s1->second.ext_addr != p1_addr || it_s1->second.ext_port != p1_port) {
                out.mapping_type = 2; // Endpoint-Dependent Mapping
                const s64 diff = static_cast<s64>(it_s1->second.ext_port) - static_cast<s64>(p1_port);
                out.port_increment = static_cast<u32>(diff >= 0 ? diff : -diff);
            }
        }
    }
    if (out.mapping_type == 1) {
        if (const auto it_p2 = mapped.find(p2); it_p2 != mapped.end()) {
            if (it_p2->second.ext_addr != p1_addr || it_p2->second.ext_port != p1_port) {
                out.mapping_type = 2;
                const s64 diff =
                    static_cast<s64>(it_p2->second.ext_port) - static_cast<s64>(p1_port);
                out.port_increment = static_cast<u32>(diff >= 0 ? diff : -diff);
            }
        }
    }

    UdpSocketGuard filter_sock;
    const auto type2 = s1 ? ProbeNncs(filter_sock, 2, {p1}, {}) : std::map<NncsEndpoint, NncsReply>{};
    if (!type2.empty()) {
        out.filtering_type = 1; // Port-Independent Filtering
    } else {
        const auto type3 = ProbeNncs(filter_sock, 3, {p1}, {});
        out.filtering_type = type3.empty() ? 2u : 1u;
    }

    LOG_INFO(Service_FRD, "OpenPak NNCS NAT probe: mapping={} filtering={} increment={}",
             out.mapping_type, out.filtering_type, out.port_increment);
    return out;
}

} // namespace

Module::Module(Core::System& system_)
    : async_state(std::make_shared<AsyncState>()), system(system_) {
    async_signal_event = system.CoreTiming().RegisterEvent(
        "FRD::AsyncSignal", [state = async_state](std::uintptr_t, s64) {
            if (!state->alive.load()) {
                return;
            }
            std::deque<std::shared_ptr<Kernel::Event>> batch;
            {
                std::lock_guard lock(state->mutex);
                batch.swap(state->pending_signals);
            }
            for (const auto& ev : batch) {
                if (ev) {
                    ev->Signal();
                }
            }
        });
}

Module::~Module() {
    async_state->alive.store(false);
    std::lock_guard lock(async_state->mutex);
    async_state->pending_signals.clear();
}

void Module::SignalEventAsync(std::shared_ptr<Kernel::Event> event, s64 delay_cycles) {
    if (!event || !async_state->alive.load() || !system.IsPoweredOn()) {
        return;
    }
    if (delay_cycles == 0 && system.GetCoreLoopThreadId() == std::this_thread::get_id()) {
        event->Signal();
        return;
    }
    {
        std::lock_guard lock(async_state->mutex);
        async_state->pending_signals.push_back(std::move(event));
    }
    // Core ID 0 always exists (both Old3DS and New3DS).
    system.CoreTiming().ScheduleEvent(delay_cycles, async_signal_event, 0, 0, true);
}

void Module::PushNotificationLocked(u8 type, const FriendKey& sender) {
    if (type >= 1 && type <= 31 && (notification_mask & (1u << (type - 1))) == 0) {
        return;
    }
    if (notifications.size() >= kMaxNotifications) {
        notifications_overflow = true;
        notifications.pop_front();
    }
    EventNotification notif{};
    notif.type = type;
    notif.friend_key = sender;
    notifications.push_back(notif);
    if (notification_event) {
        SignalEventAsync(notification_event);
    }
}

u64 Module::ResolveCallerTitleId(Kernel::HLERequestContext& ctx) const {
    if (auto thread = ctx.ClientThread()) {
        if (auto proc = thread->owner_process.lock()) {
            if (proc->codeset && proc->codeset->program_id != 0) {
                return proc->codeset->program_id;
            }
        }
    }
    u64 title_id = 0;
    system.GetAppLoader().ReadProgramId(title_id);
    return title_id;
}

Module::Interface::Interface(std::shared_ptr<Module> frd, const char* name, u32 max_session)
    : ServiceFramework(name, max_session), frd(std::move(frd)) {}

Module::Interface::~Interface() = default;

void Module::Interface::GetMyPresence(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);

    std::vector<u8> buffer(sizeof(MyPresence));
    {
        std::lock_guard lock(frd->state_mutex);
        std::memcpy(buffer.data(), &frd->my_presence, buffer.size());
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);

    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::GetFriendKeyList(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 unknown = rp.Pop<u32>();
    const u32 frd_count = rp.Pop<u32>();

    std::vector<u8> buffer(sizeof(FriendKey) * std::min<u32>(frd_count, 100), 0);

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 2);
    rb.Push(ResultSuccess);
    rb.Push<u32>(0); // 0 friends
    rb.PushStaticBuffer(std::move(buffer), 0);

    LOG_DEBUG(Service_FRD, "called, unknown={}, frd_count={}", unknown, frd_count);
}

void Module::Interface::GetFriendProfile(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 count = rp.Pop<u32>();
    const std::vector<u8> frd_keys = rp.PopStaticBuffer();
    ASSERT(frd_keys.size() == count * sizeof(FriendKey));

    std::vector<u8> buffer(sizeof(Profile) * count, 0);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);

    LOG_DEBUG(Service_FRD, "called, count={}", count);
}

void Module::Interface::GetFriendAttributeFlags(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 count = rp.Pop<u32>();
    const std::vector<u8> frd_keys = rp.PopStaticBuffer();
    ASSERT(frd_keys.size() == count * sizeof(FriendKey));

    std::vector<u8> buffer(count, 0);
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);

    LOG_DEBUG(Service_FRD, "called, count={}", count);
}

void Module::Interface::GetMyFriendKey(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    FriendKey key = frd->my_friend_key;
    if (Settings::values.use_openpak_network.GetValue()) {
        const auto identity = OpenPak3DSIdentity::Current();
        const auto device = OpenPak3DSIdentity::EnsureDevice();
        u64 lfcs_seed = 0;
        std::memcpy(&lfcs_seed, device.fcdcert.data() + 0x108, sizeof(lfcs_seed));
        key.friend_id = identity ? identity->pid : 0;
        key.unknown = 0;
        key.friend_code = lfcs_seed;
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(5, 0);
    rb.Push(ResultSuccess);
    rb.PushRaw(key);

    LOG_DEBUG(Service_FRD, "called, pid={} fc={:#018x}", key.friend_id, key.friend_code);
}

void Module::Interface::GetMyScreenName(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    IPC::RequestBuilder rb = rp.MakeBuilder(7, 0);

    std::u16string username;
    if (Settings::values.use_openpak_network.GetValue()) {
        if (const auto identity = OpenPak3DSIdentity::Current()) {
            const std::string& src =
                !identity->mii_name.empty() ? identity->mii_name : identity->username;
            if (!src.empty()) {
                username = Common::UTF8ToUTF16(src);
                if (username.length() > 10) {
                    username.resize(10);
                }
            }
        }
    }
    if (username.empty()) {
        auto cfg = Service::CFG::GetModule(frd->system);
        username = cfg->GetUsername();
        if (username.length() > 10) {
            username.resize(10);
        }
    }
    ScreenName screen_name{};
    std::memcpy(screen_name.name.data(), username.data(), username.length() * sizeof(char16_t));

    rb.Push(ResultSuccess);
    rb.PushRaw(screen_name);
    rb.Push(0);

    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::GetMyComment(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    IPC::RequestBuilder rb = rp.MakeBuilder(10, 0);

    constexpr Comment comment{};

    rb.Push(ResultSuccess);
    rb.PushRaw<Comment>(comment);
    rb.Push(0);

    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::GetMyMii(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    IPC::RequestBuilder rb = rp.MakeBuilder(0x19, 0);

    Mii::ChecksummedMiiData mii{};
    std::array<u8, 0x60> decoded_mii{};
    const auto identity =
        Settings::values.use_openpak_network.GetValue() ? OpenPak3DSIdentity::Current()
                                                        : std::nullopt;
    const bool loaded_openpak_mii =
        identity && OpenPak3DSIdentity::TryDecodeMiiBytes(*identity, decoded_mii);
    if (loaded_openpak_mii) {
        std::memcpy(&mii, decoded_mii.data(), sizeof(mii));
    } else {
        const auto mii_data = HLE::Applets::MiiSelector::GetStandardMiiResult().selected_mii_data;
        mii.SetMiiData(mii_data);
    }

    rb.Push(ResultSuccess);
    rb.PushRaw<Mii::ChecksummedMiiData>(mii);

    LOG_DEBUG(Service_FRD, "called, openpak={}", loaded_openpak_mii);
}

void Module::Interface::GetMyProfile(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    IPC::RequestBuilder rb = rp.MakeBuilder(3, 0);

    auto cfg = Service::CFG::GetModule(frd->system);
    Profile profile{
        .region = static_cast<u8>(cfg->GetRegionValue(false)),
        .country = cfg->GetCountryCode(),
        .area = cfg->GetStateCode(),
        .language = static_cast<u8>(cfg->GetSystemLanguage()),
        .platform = 2, // PLATFORM_CTR
    };
    if (profile.country == 0) {
        profile.region = 1;
        profile.country = 49; // US
    }

    rb.Push(ResultSuccess);
    rb.PushRaw<Profile>(profile);

    LOG_DEBUG(Service_FRD, "called, region={} country={} lang={} platform={}", profile.region,
              profile.country, profile.language, profile.platform);
}

void Module::Interface::GetMyFavoriteGame(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    IPC::RequestBuilder rb = rp.MakeBuilder(5, 0);

    constexpr Game game{.title_id = 0, .version = 0};

    rb.Push(ResultSuccess);
    rb.PushRaw<Game>(game);

    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::GetMyPlayingGame(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    IPC::RequestBuilder rb = rp.MakeBuilder(5, 0);

    const u64 tid = frd->ResolveCallerTitleId(ctx);
    const Game game{.title_id = tid, .version = 0};

    rb.Push(ResultSuccess);
    rb.PushRaw<Game>(game);

    LOG_DEBUG(Service_FRD, "called, title_id={:016X}", tid);
}

void Module::Interface::GetMyPreference(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    IPC::RequestBuilder rb = rp.MakeBuilder(4, 0);

    constexpr u32 is_public = 1;
    constexpr u32 show_game = 1;
    constexpr u32 show_history = 1;

    rb.Push(ResultSuccess);
    rb.Push<u32>(is_public);
    rb.Push<u32>(show_game);
    rb.Push<u32>(show_history);

    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::GetMyLocalAccountId(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push<u8>(1);
    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::GetMyNcPrincipalId(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u32 pid = 0;
    if (Settings::values.use_openpak_network.GetValue()) {
        if (const auto identity = OpenPak3DSIdentity::Current()) {
            pid = identity->pid;
        }
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push<u32>(pid);
    LOG_DEBUG(Service_FRD, "called, pid={}", pid);
}

void Module::Interface::GetMyPassword(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 buf_size = std::min<u32>(rp.Pop<u32>(), 0x800);

    std::vector<u8> buffer(buf_size, 0);
    if (buf_size > 0 && Settings::values.use_openpak_network.GetValue()) {
        if (const auto identity = OpenPak3DSIdentity::Current();
            identity && !identity->nex_password.empty()) {
            const std::size_t copy_len =
                std::min<std::size_t>(identity->nex_password.size(), buf_size - 1);
            std::memcpy(buffer.data(), identity->nex_password.data(), copy_len);
        }
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);
    LOG_DEBUG(Service_FRD, "called, buf_size={}", buf_size);
}

void Module::Interface::GetFriendPresence(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 count = rp.Pop<u32>();
    [[maybe_unused]] const auto frd_keys = rp.PopStaticBuffer();

    std::vector<u8> buffer(sizeof(FriendPresence) * count, 0);
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);
    LOG_DEBUG(Service_FRD, "called, count={}", count);
}

void Module::Interface::GetFriendScreenName(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 name_chars = rp.Pop<u32>();
    const u32 charset_size = rp.Pop<u32>();
    const u32 count = rp.Pop<u32>();
    [[maybe_unused]] const bool mask_non_ascii = rp.Pop<bool>();
    [[maybe_unused]] const bool profanity_flag = rp.Pop<bool>();
    [[maybe_unused]] const auto frd_keys = rp.PopStaticBuffer();

    const std::size_t clamped_chars =
        std::min<std::size_t>(name_chars, std::min<std::size_t>(count * 11ULL, 0x800));
    std::vector<u8> names_buf(clamped_chars * sizeof(char16_t), 0);
    std::vector<u8> charsets_buf(std::min<u32>(charset_size, 0x800), 0);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 4);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(names_buf), 0);
    rb.PushStaticBuffer(std::move(charsets_buf), 1);
    LOG_DEBUG(Service_FRD, "called, count={}", count);
}

void Module::Interface::GetFriendMii(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 count = rp.Pop<u32>();
    [[maybe_unused]] const auto frd_keys = rp.PopStaticBuffer();
    auto& out_buffer = rp.PopMappedBuffer();

    std::vector<u8> zeros(out_buffer.GetSize(), 0);
    out_buffer.Write(zeros.data(), 0, zeros.size());

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushMappedBuffer(out_buffer);
    LOG_DEBUG(Service_FRD, "called, count={}", count);
}

void Module::Interface::GetFriendRelationship(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 count = rp.Pop<u32>();
    [[maybe_unused]] const auto frd_keys = rp.PopStaticBuffer();

    // 2 = Relationship::NotFound
    std::vector<u8> buffer(count, 2);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);
    LOG_DEBUG(Service_FRD, "called, count={}", count);
}

void Module::Interface::GetFriendPlayingGame(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 count = rp.Pop<u32>();
    [[maybe_unused]] const auto frd_keys = rp.PopStaticBuffer();
    auto& out_buffer = rp.PopMappedBuffer();

    std::vector<u8> zeros(out_buffer.GetSize(), 0);
    out_buffer.Write(zeros.data(), 0, zeros.size());

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushMappedBuffer(out_buffer);
    LOG_DEBUG(Service_FRD, "called, count={}", count);
}

void Module::Interface::GetFriendFavoriteGame(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 count = rp.Pop<u32>();
    [[maybe_unused]] const auto frd_keys = rp.PopStaticBuffer();

    std::vector<u8> buffer(sizeof(Game) * count, 0);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);
    LOG_DEBUG(Service_FRD, "called, count={}", count);
}

void Module::Interface::GetFriendInfo(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 count = rp.Pop<u32>();
    [[maybe_unused]] const bool mask_non_ascii = rp.Pop<bool>();
    [[maybe_unused]] const bool profanity_flag = rp.Pop<bool>();
    [[maybe_unused]] const auto frd_keys = rp.PopStaticBuffer();
    auto& out_buffer = rp.PopMappedBuffer();

    std::vector<u8> zeros(out_buffer.GetSize(), 0);
    out_buffer.Write(zeros.data(), 0, zeros.size());

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushMappedBuffer(out_buffer);
    LOG_DEBUG(Service_FRD, "called, count={}", count);
}

void Module::Interface::GetFriendComment(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 comment_chars = rp.Pop<u32>();
    const u32 count = rp.Pop<u32>();
    [[maybe_unused]] const auto frd_keys = rp.PopStaticBuffer();

    const std::size_t clamped_chars =
        std::min<std::size_t>(comment_chars, std::min<std::size_t>(count * 17ULL, 0xC00));
    std::vector<u8> buffer(clamped_chars * sizeof(char16_t), 0);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);
    LOG_DEBUG(Service_FRD, "called, count={}", count);
}

void Module::Interface::IsIncludedInFriendList(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    [[maybe_unused]] const u64 friend_code = rp.Pop<u64>();

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(false);
    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::UnscrambleLocalFriendCode(Kernel::HLERequestContext& ctx) {
    constexpr std::size_t scrambled_friend_code_size = 12;
    constexpr std::size_t friend_code_size = 8;

    IPC::RequestParser rp(ctx);
    const u32 friend_code_count = rp.Pop<u32>();
    const std::vector<u8> scrambled_friend_codes = rp.PopStaticBuffer();
    ASSERT_MSG(scrambled_friend_codes.size() == (friend_code_count * scrambled_friend_code_size),
               "Wrong input buffer size");

    std::vector<u8> unscrambled_friend_codes(friend_code_count * friend_code_size, 0);
    for (u32 i = 0; i < friend_code_count; ++i) {
        const u8* in_ptr = scrambled_friend_codes.data() + i * scrambled_friend_code_size;
        std::array<u16, 6> scrambled{};
        std::memcpy(scrambled.data(), in_ptr, sizeof(scrambled));
        std::array<u16, 4> unscrambled{
            static_cast<u16>(scrambled[0] ^ scrambled[5]),
            static_cast<u16>(scrambled[1] ^ scrambled[5]),
            static_cast<u16>(scrambled[2] ^ scrambled[5]),
            static_cast<u16>(scrambled[3] ^ scrambled[5]),
        };
        std::memcpy(unscrambled_friend_codes.data() + i * friend_code_size, unscrambled.data(),
                    friend_code_size);
    }

    LOG_DEBUG(Service_FRD, "called, count={}", friend_code_count);
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(unscrambled_friend_codes), 0);
}

void Module::Interface::UpdateGameModeDescription(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto desc = rp.PopStaticBuffer();
    {
        std::lock_guard lock(frd->state_mutex);
        std::fill(std::begin(frd->my_presence.unknown) + 0x2C, std::end(frd->my_presence.unknown), 0);
        const std::size_t copy_len = std::min<std::size_t>(desc.size(), 0x100);
        std::memcpy(frd->my_presence.unknown + 0x2C, desc.data(), copy_len);
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::UpdateGameMode(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto presence = rp.PopRaw<std::array<u32, 11>>();
    const auto desc = rp.PopStaticBuffer();
    {
        std::lock_guard lock(frd->state_mutex);
        static_assert(sizeof(presence) == 0x2C);
        std::memcpy(frd->my_presence.unknown, presence.data(), sizeof(presence));
        std::fill(std::begin(frd->my_presence.unknown) + 0x2C, std::end(frd->my_presence.unknown), 0);
        const std::size_t copy_len = std::min<std::size_t>(desc.size(), 0x100);
        std::memcpy(frd->my_presence.unknown + 0x2C, desc.data(), copy_len);
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::SendInvitation(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 count = rp.Pop<u32>();
    [[maybe_unused]] const auto keys = rp.PopStaticBuffer();
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
    LOG_DEBUG(Service_FRD, "(STUBBED) called, count={}", count);
}

void Module::Interface::AttachToEventNotification(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto ev = rp.PopObject<Kernel::Event>();
    {
        std::lock_guard lock(frd->state_mutex);
        frd->notification_event = std::move(ev);
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::SetNotificationMask(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 mask = rp.Pop<u32>();
    {
        std::lock_guard lock(frd->state_mutex);
        frd->notification_mask = mask;
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
    LOG_DEBUG(Service_FRD, "called, mask={:#010x}", mask);
}

void Module::Interface::GetEventNotification(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 count = std::min<u32>(rp.Pop<u32>(), static_cast<u32>(kMaxNotifications));

    std::vector<u8> buffer(count * sizeof(EventNotification), 0);
    u32 read_count = 0;
    bool overflow = false;
    {
        std::lock_guard lock(frd->state_mutex);
        overflow = frd->notifications_overflow;
        frd->notifications_overflow = false;
        while (read_count < count && !frd->notifications.empty()) {
            const EventNotification item = frd->notifications.front();
            frd->notifications.pop_front();
            std::memcpy(buffer.data() + read_count * sizeof(EventNotification), &item, sizeof(item));
            ++read_count;
        }
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(3, 2);
    rb.Push(ResultSuccess);
    rb.Push(overflow);
    rb.Push<u32>(read_count);
    rb.PushStaticBuffer(std::move(buffer), 0);
    LOG_DEBUG(Service_FRD, "called, read_count={} overflow={}", read_count, overflow);
}

void Module::Interface::SetClientSdkVersion(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 version = rp.Pop<u32>();
    rp.PopPID();

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);

    LOG_DEBUG(Service_FRD, "called, version: 0x{:08X}", version);
}

void Module::Interface::IsOnline(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    bool online = false;
    {
        std::lock_guard lock(frd->state_mutex);
        online = frd->logged_in;
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(online);

    LOG_DEBUG(Service_FRD, "called, online={}", online);
}

void Module::Interface::HasLoggedIn(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    bool online = false;
    {
        std::lock_guard lock(frd->state_mutex);
        online = frd->logged_in;
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(online);

    LOG_DEBUG(Service_FRD, "called, logged_in={}", online);
}

void Module::Interface::Login(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto login_event = rp.PopObject<Kernel::Event>();

    if (!Settings::values.use_openpak_network.GetValue()) {
        std::weak_ptr<Module> weak_frd = frd;
        // Preserve offline stub behavior with a 500ms delay when OpenPak is off.
        auto alive = frd->async_state;
        std::thread([weak_frd, alive, ev = std::move(login_event)]() mutable {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            if (!alive->alive.load()) {
                return;
            }
            if (auto locked = weak_frd.lock()) {
                {
                    std::lock_guard lock(locked->state_mutex);
                    locked->logged_in = true;
                    locked->last_response_result = ResultSuccess;
                }
                locked->SignalEventAsync(std::move(ev));
            }
        }).detach();

        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultSuccess);
        return;
    }

    const auto identity = OpenPak3DSIdentity::Current();
    if (!identity) {
        LOG_WARNING(Service_FRD,
                    "OpenPak is enabled, but no OpenPak account is signed in; FRD login refused");
        {
            std::lock_guard lock(frd->state_mutex);
            frd->logged_in = false;
            frd->last_response_result = Result(ErrorDescription::NotAuthorized, ErrorModule::Friends,
                                               ErrorSummary::InvalidState, ErrorLevel::Permanent);
        }
        frd->SignalEventAsync(std::move(login_event), msToCycles(10));
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultSuccess);
        return;
    }

    const auto device = OpenPak3DSIdentity::EnsureDevice();
    std::weak_ptr<Module> weak_frd = frd;
    auto alive = frd->async_state;
    std::thread([weak_frd, alive, id = *identity, device, ev = std::move(login_event)]() mutable {
        const NascResponse resp =
            PerformNascRequest("LOGIN", 0x0004013000003202ULL, 0x00003200U, 0, 0, {}, {}, {}, id,
                               device);
        if (!alive->alive.load()) {
            return;
        }
        auto locked = weak_frd.lock();
        if (!locked) {
            return;
        }
        {
            std::lock_guard lock(locked->state_mutex);
            if (resp.time_diff_ns != 0) {
                locked->server_time_diff_ns = resp.time_diff_ns;
            }
            if (resp.http_status == 200 && resp.returncd == 1) {
                locked->logged_in = true;
                locked->last_response_result = ResultSuccess;
                FriendKey self_key{id.pid, 0, id.friend_code};
                locked->PushNotificationLocked(1 /* USER_WENT_ONLINE */, self_key);
            } else if (resp.http_status == 200 && resp.returncd == 110) {
                LOG_WARNING(Service_FRD,
                            "OpenPak NASC friends login returned 110 (friends server row not ready); "
                            "continuing so title authentication can proceed");
                locked->logged_in = true;
                locked->last_response_result = ResultSuccess;
            } else {
                LOG_WARNING(Service_FRD, "OpenPak NASC friends login failed (http={} returncd={})",
                            resp.http_status, resp.returncd);
                locked->logged_in = false;
                locked->last_response_result =
                    Result(ErrorDescription::NotAuthorized, ErrorModule::Friends,
                           ErrorSummary::InvalidState, ErrorLevel::Permanent);
            }
        }
        locked->SignalEventAsync(std::move(ev));
    }).detach();

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

void Module::Interface::Logout(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    {
        std::lock_guard lock(frd->state_mutex);
        if (frd->logged_in) {
            frd->PushNotificationLocked(2 /* USER_WENT_OFFLINE */, frd->my_friend_key);
        }
        frd->logged_in = false;
        frd->game_auth_data = {};
        frd->service_locator_data = {};
        frd->last_response_result = ResultSuccess;
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::GetLastResponseResult(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    Result last_res = ResultSuccess;
    {
        std::lock_guard lock(frd->state_mutex);
        last_res = frd->last_response_result;
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(last_res);
    LOG_DEBUG(Service_FRD, "called, res={:#010x}", last_res.raw);
}

void Module::Interface::PrincipalIdToFriendCode(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 pid = rp.Pop<u32>();
    const u64 fc = OpenPak3DSIdentity::PrincipalIdToFriendCode(pid);

    IPC::RequestBuilder rb = rp.MakeBuilder(3, 0);
    rb.Push(ResultSuccess);
    rb.Push<u64>(fc);
    LOG_DEBUG(Service_FRD, "called, pid={} fc={:#018x}", pid, fc);
}

void Module::Interface::FriendCodeToPrincipalId(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u64 fc = rp.Pop<u64>();
    const u32 pid = OpenPak3DSIdentity::FriendCodeToPrincipalId(fc);

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    if (pid == 0) {
        rb.Push(Result(ErrorDescription::InvalidCombination, ErrorModule::Friends,
                       ErrorSummary::InvalidArgument, ErrorLevel::Permanent));
    } else {
        rb.Push(ResultSuccess);
    }
    rb.Push<u32>(pid);
    LOG_DEBUG(Service_FRD, "called, fc={:#018x} pid={}", fc, pid);
}

void Module::Interface::IsValidFriendCode(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u64 fc = rp.Pop<u64>();
    const bool valid = OpenPak3DSIdentity::IsValidFriendCode(fc);

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(valid);
    LOG_DEBUG(Service_FRD, "called, fc={:#018x} valid={}", fc, valid);
}

void Module::Interface::ResultToErrorCode(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const Result res = rp.Pop<Result>();

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    if (res.IsSuccess()) {
        rb.Push(ResultSuccess);
        rb.Push<u32>(0);
    } else if (res.module == ErrorModule::Friends) {
        rb.Push(ResultSuccess);
        rb.Push<u32>(10000u + static_cast<u32>(res.description));
    } else {
        rb.Push(Result{0xE0E0C403});
        rb.Push<u32>(0);
    }
    LOG_DEBUG(Service_FRD, "called, res={:#010x}", res.raw);
}

void Module::Interface::RequestGameAuthentication(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 game_server_id = rp.Pop<u32>();
    const auto ingamesn_raw = rp.PopRaw<std::array<char16_t, 12>>();
    const u8 sdk_major = rp.Pop<u8>();
    const u8 sdk_minor = rp.Pop<u8>();
    [[maybe_unused]] const u32 caller_pid = rp.PopPID();
    auto completion_event = rp.PopObject<Kernel::Event>();

    const u64 title_id = frd->ResolveCallerTitleId(ctx);
    const std::vector<u8> ingamesn_bytes =
        Utf16NullTerminatedPrefixBytes(ingamesn_raw.data(), ingamesn_raw.size());

    if (!Settings::values.use_openpak_network.GetValue()) {
        {
            std::lock_guard lock(frd->state_mutex);
            frd->game_auth_data = {};
            frd->last_response_result = Result(ErrorDescription::NotAuthorized, ErrorModule::Friends,
                                               ErrorSummary::InvalidState, ErrorLevel::Permanent);
        }
        frd->SignalEventAsync(std::move(completion_event), msToCycles(10));
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultSuccess);
        return;
    }

    const auto identity = OpenPak3DSIdentity::Current();
    if (!identity) {
        LOG_WARNING(Service_FRD,
                    "RequestGameAuthentication({:016X}, {:08X}) refused: not signed in to OpenPak",
                    title_id, game_server_id);
        {
            std::lock_guard lock(frd->state_mutex);
            frd->game_auth_data = {};
            frd->game_auth_data.nasc_result = 102;
            frd->last_response_result = Result(ErrorDescription::NotAuthorized, ErrorModule::Friends,
                                               ErrorSummary::InvalidState, ErrorLevel::Permanent);
        }
        frd->SignalEventAsync(std::move(completion_event), msToCycles(10));
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultSuccess);
        return;
    }

    const auto device = OpenPak3DSIdentity::EnsureDevice();
    std::weak_ptr<Module> weak_frd = frd;
    auto alive = frd->async_state;
    std::thread([weak_frd, alive, title_id, game_server_id, sdk_major, sdk_minor, ingamesn_bytes,
                 id = *identity, device, ev = std::move(completion_event)]() mutable {
        const NascResponse resp =
            PerformNascRequest("LOGIN", title_id, game_server_id, sdk_major, sdk_minor,
                               ingamesn_bytes, {}, {}, id, device);
        if (!alive->alive.load()) {
            return;
        }
        auto locked = weak_frd.lock();
        if (!locked) {
            return;
        }
        {
            std::lock_guard lock(locked->state_mutex);
            GameAuthenticationData data{};
            data.nasc_result = resp.returncd;
            data.http_status_code = resp.http_status;
            CopyStringToFixedBuffer(data.server_address, resp.locator_host);
            data.server_port = resp.locator_port;
            CopyStringToFixedBuffer(data.auth_token, resp.token_raw);
            data.server_time = resp.server_time;
            locked->game_auth_data = data;
            if (resp.time_diff_ns != 0) {
                locked->server_time_diff_ns = resp.time_diff_ns;
            }
            if (resp.http_status == 200 && resp.returncd == 1) {
                locked->last_response_result = ResultSuccess;
            } else {
                locked->last_response_result =
                    Result(ErrorDescription::NotFound, ErrorModule::Friends,
                           ErrorSummary::InvalidState, ErrorLevel::Permanent);
            }
        }
        locked->SignalEventAsync(std::move(ev));
    }).detach();

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

void Module::Interface::GetGameAuthenticationData(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    std::vector<u8> buffer(sizeof(GameAuthenticationData), 0);
    {
        std::lock_guard lock(frd->state_mutex);
        std::memcpy(buffer.data(), &frd->game_auth_data, sizeof(GameAuthenticationData));
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);
    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::RequestServiceLocator(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const u32 game_server_id = rp.Pop<u32>();
    const auto keyhash_raw = rp.PopRaw<std::array<char, 12>>();
    const auto svc_raw = rp.PopRaw<std::array<char, 8>>();
    const u8 sdk_major = rp.Pop<u8>();
    const u8 sdk_minor = rp.Pop<u8>();
    [[maybe_unused]] const u32 caller_pid = rp.PopPID();
    auto completion_event = rp.PopObject<Kernel::Event>();

    const u64 title_id = frd->ResolveCallerTitleId(ctx);
    const std::string keyhash = ReadAsciiFromFixed(keyhash_raw.data(), keyhash_raw.size());
    const std::string svc = ReadAsciiFromFixed(svc_raw.data(), svc_raw.size());

    if (!Settings::values.use_openpak_network.GetValue()) {
        {
            std::lock_guard lock(frd->state_mutex);
            frd->service_locator_data = {};
            frd->last_response_result = Result(ErrorDescription::NotAuthorized, ErrorModule::Friends,
                                               ErrorSummary::InvalidState, ErrorLevel::Permanent);
        }
        frd->SignalEventAsync(std::move(completion_event), msToCycles(10));
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultSuccess);
        return;
    }

    const auto identity = OpenPak3DSIdentity::Current();
    if (!identity) {
        LOG_WARNING(Service_FRD,
                    "RequestServiceLocator({:016X}, {:08X}) refused: not signed in to OpenPak",
                    title_id, game_server_id);
        {
            std::lock_guard lock(frd->state_mutex);
            frd->service_locator_data = {};
            frd->service_locator_data.nasc_result = 102;
            frd->last_response_result = Result(ErrorDescription::NotAuthorized, ErrorModule::Friends,
                                               ErrorSummary::InvalidState, ErrorLevel::Permanent);
        }
        frd->SignalEventAsync(std::move(completion_event), msToCycles(10));
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultSuccess);
        return;
    }

    const auto device = OpenPak3DSIdentity::EnsureDevice();
    std::weak_ptr<Module> weak_frd = frd;
    auto alive = frd->async_state;
    std::thread([weak_frd, alive, title_id, game_server_id, sdk_major, sdk_minor, keyhash, svc,
                 id = *identity, device, ev = std::move(completion_event)]() mutable {
        const NascResponse resp =
            PerformNascRequest("SVCLOC", title_id, game_server_id, sdk_major, sdk_minor, {},
                               keyhash, svc, id, device);
        if (!alive->alive.load()) {
            return;
        }
        auto locked = weak_frd.lock();
        if (!locked) {
            return;
        }
        {
            std::lock_guard lock(locked->state_mutex);
            ServiceLocatorData data{};
            data.nasc_result = resp.returncd;
            data.http_status_code = resp.http_status;
            CopyStringToFixedBuffer(data.service_host, resp.svc_host);
            CopyStringToFixedBuffer(data.service_token, resp.svc_token_raw);
            data.status_data = resp.status_data;
            data.server_time = resp.server_time;
            locked->service_locator_data = data;
            if (resp.time_diff_ns != 0) {
                locked->server_time_diff_ns = resp.time_diff_ns;
            }
            if (resp.http_status == 200 && resp.returncd == 7) {
                locked->last_response_result = ResultSuccess;
            } else {
                locked->last_response_result =
                    Result(ErrorDescription::NotFound, ErrorModule::Friends,
                           ErrorSummary::InvalidState, ErrorLevel::Permanent);
            }
        }
        locked->SignalEventAsync(std::move(ev));
    }).detach();

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

void Module::Interface::GetServiceLocatorData(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    std::vector<u8> buffer(sizeof(ServiceLocatorData), 0);
    {
        std::lock_guard lock(frd->state_mutex);
        std::memcpy(buffer.data(), &frd->service_locator_data, sizeof(ServiceLocatorData));
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushStaticBuffer(std::move(buffer), 0);
    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::DetectNatProperties(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    auto completion_event = rp.PopObject<Kernel::Event>();

    if (!Settings::values.use_openpak_network.GetValue()) {
        {
            std::lock_guard lock(frd->state_mutex);
            frd->nat_mapping_type = 0;
            frd->nat_filtering_type = 0;
            frd->nat_port_increment = 0;
        }
        frd->SignalEventAsync(std::move(completion_event), msToCycles(10));
        IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
        rb.Push(ResultSuccess);
        return;
    }

    const std::string primary = OpenPakProfile::ServerAddress();
    const std::string secondary = OpenPakProfile::NatAddress();
    std::weak_ptr<Module> weak_frd = frd;
    auto alive = frd->async_state;
    std::thread([weak_frd, alive, primary, secondary, ev = std::move(completion_event)]() mutable {
        const NatPropertiesResult nat = RunNncsProbe(primary, secondary);
        if (!alive->alive.load()) {
            return;
        }
        auto locked = weak_frd.lock();
        if (!locked) {
            return;
        }
        {
            std::lock_guard lock(locked->state_mutex);
            locked->nat_mapping_type = nat.mapping_type;
            locked->nat_filtering_type = nat.filtering_type;
            locked->nat_port_increment = nat.port_increment;
        }
        locked->SignalEventAsync(std::move(ev));
    }).detach();

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

void Module::Interface::GetNatProperties(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u32 mapping = 0;
    u32 filtering = 0;
    {
        std::lock_guard lock(frd->state_mutex);
        mapping = frd->nat_mapping_type;
        filtering = frd->nat_filtering_type;
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(3, 0);
    rb.Push(ResultSuccess);
    rb.Push<u32>(mapping);
    rb.Push<u32>(filtering);
    LOG_DEBUG(Service_FRD, "called, mapping={} filtering={}", mapping, filtering);
}

void Module::Interface::GetExtendedNatProperties(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u32 mapping = 0;
    u32 filtering = 0;
    u32 increment = 0;
    {
        std::lock_guard lock(frd->state_mutex);
        mapping = frd->nat_mapping_type;
        filtering = frd->nat_filtering_type;
        increment = frd->nat_port_increment;
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(4, 0);
    rb.Push(ResultSuccess);
    rb.Push<u32>(mapping);
    rb.Push<u32>(filtering);
    rb.Push<u32>(increment);
    LOG_DEBUG(Service_FRD, "called, mapping={} filtering={} increment={}", mapping, filtering,
              increment);
}

void Module::Interface::GetServerTimeInterval(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    u64 diff_ns = 0;
    {
        std::lock_guard lock(frd->state_mutex);
        diff_ns = frd->server_time_diff_ns;
    }
    IPC::RequestBuilder rb = rp.MakeBuilder(3, 0);
    rb.Push(ResultSuccess);
    rb.Push<u64>(diff_ns);
    LOG_DEBUG(Service_FRD, "called, diff_ns={}", diff_ns);
}

void Module::Interface::AllowHalfAwake(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    [[maybe_unused]] const bool allow = rp.Pop<bool>();
    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
    LOG_DEBUG(Service_FRD, "called");
}

void Module::Interface::GetServerTypes(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    IPC::RequestBuilder rb = rp.MakeBuilder(4, 0);
    rb.Push(ResultSuccess);
    rb.Push<u8>(0); // NASC_PRODUCTION
    rb.Push<u8>(0); // NFS type 'L'
    rb.Push<u8>(1); // NFS number 1 -> "L1"
    LOG_DEBUG(Service_FRD, "called");
}

void InstallInterfaces(Core::System& system) {
    auto& service_manager = system.ServiceManager();
    auto frd = std::make_shared<Module>(system);
    std::make_shared<FRD_U>(frd)->InstallAsService(service_manager);
    std::make_shared<FRD_A>(frd)->InstallAsService(service_manager);
}

} // namespace Service::FRD
