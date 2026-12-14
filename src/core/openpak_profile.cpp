// OpenPak: see openpak_profile.h.
#include "openpak_profile.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif
#include <cryptopp/sha.h>
#include <fmt/format.h>
#include <httplib.h>
#include <json.hpp>

#include "common/file_util.h"
#include "common/logging/log.h"
#include "core/openpak_3ds_identity.h"

namespace OpenPakProfile {
namespace {

constexpr const char* kPlatform = "3ds";
constexpr const char* kDefaultServerAddress = "145.241.199.19";
constexpr const char* kDefaultNatAddress = "145.241.228.207";
// Two seconds is generous for a request a game must never wait on twice.
constexpr auto kTimeout = std::chrono::seconds{2};

std::mutex g_mutex;
Applied g_applied;
ClientHooks g_hooks;

ClientHooks Hooks() {
    std::lock_guard lock(g_mutex);
    return g_hooks;
}

std::filesystem::path ProfilePath() {
    return std::filesystem::path(FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir)) /
           "openpak_network_profile.json";
}

std::filesystem::path EtagPath() {
    return std::filesystem::path(FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir)) /
           "openpak_network_profile.etag";
}

std::filesystem::path CaPath() {
    return std::filesystem::path(FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir)) /
           "openpak" / "ca.pem";
}

std::string Sha256Hex(std::string_view data) {
    std::array<u8, CryptoPP::SHA256::DIGESTSIZE> digest{};
    CryptoPP::SHA256 sha;
    sha.CalculateDigest(digest.data(), reinterpret_cast<const u8*>(data.data()), data.size());
    std::string hex;
    hex.reserve(digest.size() * 2);
    for (u8 b : digest) {
        hex += fmt::format("{:02x}", b);
    }
    return hex;
}

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

bool IsValidSha256Hex(std::string_view s) {
    return s.size() == 64 &&
           std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
}

std::string ApiBaseUrl() {
    std::string base = "https://openpak.org";
    if (const char* env = getenv("OPENPAK_API")) {
        std::string candidate = ToLower(env);
        if (candidate.rfind("https://", 0) == 0 || candidate.rfind("http://127.0.0.1", 0) == 0 ||
            candidate.rfind("http://localhost", 0) == 0 || candidate.rfind("http://[::1]", 0) == 0)
            base = env;
    }
    return base;
}

std::string ReadFile(const std::filesystem::path& path) {
    std::string contents;
    if (!FileUtil::Exists(path.string()))
        return {};
    FileUtil::ReadFileToString(false, path.string(), contents);
    return contents;
}

bool WriteFile(const std::filesystem::path& path, const std::string& contents) {
    FileUtil::CreateFullPath(path.string());
    return FileUtil::WriteStringToFile(false, path.string(), contents) == contents.size();
}

#ifdef __ANDROID__
// The bundled TLS library has no root store on a phone: the system's public roots, read once.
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
            if (!pem.empty())
                break;
        }
        return pem;
    }();
    return roots;
}
#endif

// The ceiling: the verified one from the client library when the frontend has it, else the
// families every build carried before the ceiling was signed -- frozen, only for builds without
// the library (libretro, Android), never extended here.
std::vector<std::string> Families() {
    if (const auto hooks = Hooks(); hooks.families)
        return hooks.families();
    return {
        ".nintendo.net",        ".nintendo.com", ".nintendo.co.jp", ".nintendowifi.net",
        ".nintendo-europe.com", ".gamespy.com",  ".openpak.org",
    };
}

bool NameAllowed(const std::string& host, const std::vector<std::string>& families) {
    const std::string name = ToLower(host);
    if (name.empty() || name.find('/') != std::string::npos ||
        name.find('@') != std::string::npos)
        return false;
    for (const std::string& family : families) {
        const size_t n = family.size();
        if (name == family || name == family.substr(1) ||
            (name.size() > n && name.compare(name.size() - n, n, family) == 0))
            return true;
    }
    return false;
}

bool AddressUsable(const std::string& literal) {
    in_addr v4{};
    in6_addr v6{};
    if (inet_pton(AF_INET, literal.c_str(), &v4) == 1) {
        const uint32_t ip = ntohl(v4.s_addr);
        return (ip >> 24) != 127 && (ip >> 24) != 0 && (ip >> 16) != 0xA9FE &&
               ((ip >> 24) & 0xF0) != 0xE0 && ip != 0xFFFFFFFF;
    }
    if (inet_pton(AF_INET6, literal.c_str(), &v6) == 1) {
        return !IN6_IS_ADDR_LOOPBACK(&v6) && !IN6_IS_ADDR_LINKLOCAL(&v6) &&
               !IN6_IS_ADDR_UNSPECIFIED(&v6) && !IN6_IS_ADDR_MULTICAST(&v6);
    }
    return false;
}

// "https://host/..." — only what validation needs.
bool SplitURL(const std::string& url, std::string& scheme, std::string& host) {
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos || scheme_end == 0)
        return false;
    scheme = ToLower(url.substr(0, scheme_end));
    std::string rest = url.substr(scheme_end + 3);
    const auto path = rest.find_first_of("/?#");
    if (path != std::string::npos)
        rest = rest.substr(0, path);
    if (rest.empty() || rest.find('@') != std::string::npos)
        return false;
    const auto colon = rest.rfind(':');
    host = colon == std::string::npos ? rest : rest.substr(0, colon);
    return !host.empty();
}

std::string Validate(const nlohmann::json& doc) {
    if (!doc.is_object())
        return "profile is not an object";
    if (!doc.contains("version") || !doc["version"].is_number_integer() ||
        doc["version"].get<long long>() < 0)
        return "version is missing or negative";
    if (!doc.contains("platform") || !doc["platform"].is_string() ||
        doc["platform"].get<std::string>() != kPlatform)
        return fmt::format("platform is not \"{}\"", kPlatform);

    if (doc.contains("server") && doc["server"].is_object()) {
        auto const& server = doc["server"];
        if (!server.contains("address") || !server["address"].is_string() ||
            !AddressUsable(server["address"].get<std::string>()))
            return "server.address is not a usable literal address";
    }

    // Which names may be rewritten is the ceiling's call, name by name, in Parse: a name outside
    // it is dropped on its own, never grounds to reject the profile (docs/signed-ceiling.md).
    for (const char* field : {"suffixes", "exact", "never"}) {
        if (!doc.contains("redirect") || !doc["redirect"].is_object() ||
            !doc["redirect"].contains(field))
            continue;
        auto const& list = doc["redirect"][field];
        if (!list.is_array())
            return fmt::format("redirect.{} is not an array", field);
        for (auto const& entry : list) {
            if (!entry.is_string())
                return fmt::format("redirect.{} has a non-string entry", field);
        }
    }

    if (doc.contains("redirect") && doc["redirect"].is_object() &&
        doc["redirect"].contains("overrides")) {
        auto const& overrides = doc["redirect"]["overrides"];
        if (!overrides.is_object())
            return "redirect.overrides is not an object";
        for (auto it = overrides.begin(); it != overrides.end(); ++it) {
            if (!it.value().is_string() || !AddressUsable(it.value().get<std::string>()))
                return fmt::format("redirect.overrides[{}] is not a usable literal address",
                                   it.key());
        }
    }

    if (doc.contains("ca")) {
        if (!doc["ca"].is_object())
            return "ca is not an object";
        auto const& ca = doc["ca"];
        if (!ca.contains("url") || !ca["url"].is_string())
            return "ca.url is missing or not a string";
        std::string scheme, host;
        const std::string ca_url = ca["url"].get<std::string>();
        if (!SplitURL(ca_url, scheme, host))
            return "ca.url is unparsable";
        const std::string host_lower = ToLower(host);
        const bool loopback =
            (host_lower == "127.0.0.1" || host_lower == "localhost" || host_lower == "::1");
        if (scheme == "http" && !loopback)
            return "ca.url must be https";
        if (scheme != "https" && scheme != "http")
            return "ca.url scheme is unsupported";
        if (!loopback && !NameAllowed(host_lower, Families()))
            return "ca.url points outside the ceiling";
        if (!ca.contains("sha256") || !ca["sha256"].is_string() ||
            !IsValidSha256Hex(ca["sha256"].get<std::string>()))
            return "ca.sha256 is not a SHA-256 hex digest";
    }

    if (doc.contains("services") && doc["services"].is_array()) {
        for (auto const& entry : doc["services"]) {
            if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string() ||
                !entry.contains("url") || !entry["url"].is_string())
                return "services contains a malformed entry";
            std::string scheme, host;
            if (!SplitURL(entry["url"].get<std::string>(), scheme, host))
                return fmt::format("service {} has an unparsable url",
                                   entry["id"].get<std::string>());
            if (!NameAllowed(host, Families()))
                LOG_WARNING(Service_HTTP,
                            "network profile: service {} points outside the ceiling; ignored",
                            entry["id"].get<std::string>());
        }
    }
    return {};
}

Applied Parse(const nlohmann::json& doc) {
    Applied applied;
    applied.fetched = true;
    applied.version = doc.value("version", 0);
    applied.source = "fetched";
    applied.server_address = kDefaultServerAddress;
    if (doc.contains("server") && doc["server"].is_object() &&
        doc["server"].contains("address") && doc["server"]["address"].is_string()) {
        applied.server_address = doc["server"]["address"].get<std::string>();
    }
    if (doc.contains("ca") && doc["ca"].is_object()) {
        applied.ca_url = doc["ca"].value("url", std::string{});
        applied.ca_sha256 = ToLower(doc["ca"].value("sha256", std::string{}));
    }
    const std::vector<std::string> families = Families();
    // A name outside the ceiling goes on its own, logged; the rest applies.
    auto inside = [&families](const std::string& name) {
        if (NameAllowed(name, families))
            return true;
        LOG_WARNING(Service_HTTP, "network profile: dropped {}: outside the 3DS ceiling", name);
        return false;
    };
    if (doc.contains("redirect") && doc["redirect"].is_object()) {
        auto const& redirect = doc["redirect"];
        if (redirect.contains("suffixes") && redirect["suffixes"].is_array())
            for (auto const& s : redirect["suffixes"])
                if (inside(s.get<std::string>()))
                    applied.suffixes.push_back(ToLower(s.get<std::string>()));
        if (redirect.contains("exact") && redirect["exact"].is_array())
            for (auto const& s : redirect["exact"])
                if (inside(s.get<std::string>()))
                    applied.exact.push_back(ToLower(s.get<std::string>()));
        if (redirect.contains("never") && redirect["never"].is_array())
            for (auto const& s : redirect["never"])
                applied.never.push_back(ToLower(s.get<std::string>()));
        if (redirect.contains("overrides") && redirect["overrides"].is_object())
            for (auto it = redirect["overrides"].begin(); it != redirect["overrides"].end(); ++it)
                if (inside(it.key()))
                    applied.overrides[ToLower(it.key())] = it.value().get<std::string>();
    }
    return applied;
}

bool FetchOnce(const std::string& etag_sent, std::string& body, std::string& etag_out,
               long& status) {
    const std::string base = ApiBaseUrl();

    httplib::Client client(base);
#ifdef __ANDROID__
    client.load_ca_cert_store(AndroidRoots().data(), AndroidRoots().size());
#endif
    client.set_connection_timeout(kTimeout);
    client.set_read_timeout(kTimeout);
    client.set_follow_location(false);

    httplib::Headers headers{
        {"User-Agent", "OpenPak-Azahar"},
        {"X-OpenPak-Client", OpenPak3DSIdentity::ClientHeaderValue()},
    };
    if (!etag_sent.empty())
        headers.emplace("If-None-Match", etag_sent);

    auto result =
        client.Get(fmt::format("/api/v1/network/profile?platform={}", kPlatform), headers);
    if (!result)
        return false;
    status = result->status;
    body = result->body;
    etag_out = result->get_header_value("ETag");
    return true;
}

void ApplyStoredOrBuiltIn(const std::string& reason) {
    const std::string stored = ReadFile(ProfilePath());
    if (!stored.empty()) {
        try {
            auto doc = nlohmann::json::parse(stored);
            const std::string problem = Validate(doc);
            if (problem.empty()) {
                Applied applied = Parse(doc);
                applied.source = "cached";
                const int version = applied.version;
                {
                    std::lock_guard lock(g_mutex);
                    g_applied = std::move(applied);
                }
                LOG_INFO(Service_HTTP, "network profile: cached v{} in use ({})", version, reason);
                EnsureCaPem();
                if (const auto hooks = Hooks(); hooks.applied)
                    hooks.applied(stored);
                return;
            }
            LOG_WARNING(Service_HTTP,
                        "network profile: stored profile rejected ({}); the "
                        "compiled-in map applies",
                        problem);
        } catch (const nlohmann::json::exception& e) {
            LOG_WARNING(Service_HTTP, "network profile: stored profile does not parse ({})",
                        e.what());
        }
    }
    {
        std::lock_guard lock(g_mutex);
        g_applied = Applied{};
        g_applied.source = "built-in";
    }
    LOG_INFO(Service_HTTP, "network profile: the compiled-in host map applies ({})", reason);
    if (const auto hooks = Hooks(); hooks.applied)
        hooks.applied({});
}

} // namespace

void FetchAtLaunch() {
    // Off the caller's thread (the UI thread, when a game boots): the compiled-in or
    // last-known-good map applies until the answer lands, and one fetch at a time is enough.
    static std::atomic<bool> in_flight{false};
    if (in_flight.exchange(true)) {
        return;
    }
    std::thread([] {
        Refresh();
        in_flight = false;
    }).detach();
}

void SetClientHooks(ClientHooks hooks) {
    std::lock_guard lock(g_mutex);
    g_hooks = std::move(hooks);
}

void Refresh() {
    // The ceiling first (docs/signed-ceiling.md, rule 1): it decides which of the profile's names
    // are kept.
    if (const auto hooks = Hooks(); hooks.before_fetch)
        hooks.before_fetch();
    const std::string etag_sent = ReadFile(EtagPath());
    std::string body, etag;
    long status = 0;
    if (!FetchOnce(etag_sent, body, etag, status)) {
        ApplyStoredOrBuiltIn("the profile endpoint could not be reached");
        return;
    }

    if (status == 304) {
        ApplyStoredOrBuiltIn("unchanged at the server");
        return;
    }

    if (status != 200) {
        ApplyStoredOrBuiltIn(fmt::format("HTTP {}", status));
        return;
    }

    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(body);
    } catch (const nlohmann::json::exception& e) {
        LOG_WARNING(Service_HTTP, "network profile: rejected the fetched profile ({})", e.what());
        ApplyStoredOrBuiltIn("the fetched profile did not parse");
        return;
    }

    const std::string problem = Validate(doc);
    if (!problem.empty()) {
        // Rejected whole, never partially applied.
        LOG_WARNING(Service_HTTP, "network profile: rejected the fetched profile ({})", problem);
        ApplyStoredOrBuiltIn("the fetched profile failed validation");
        return;
    }

    WriteFile(ProfilePath(), body);
    WriteFile(EtagPath(), etag);

    Applied applied = Parse(doc);
    {
        std::lock_guard lock(g_mutex);
        g_applied = applied;
    }
    LOG_INFO(Service_HTTP, "network profile: fetched v{} for {}", applied.version, kPlatform);
    EnsureCaPem();
    if (const auto hooks = Hooks(); hooks.applied)
        hooks.applied(body);
}

Applied Current() {
    std::lock_guard lock(g_mutex);
    return g_applied;
}

bool IsInNeverList(const std::string& name, const std::vector<std::string>& never_list) {
    for (const std::string& never : never_list) {
        const size_t n = never.size();
        if (name == never || (name.size() > n && name.compare(name.size() - n, n, never) == 0 &&
                              name[name.size() - n - 1] == '.'))
            return true;
    }
    return false;
}

std::string RewriteMatchedSuffix(const std::string& name, const std::string& matched_family) {
    const std::string openpak = ".openpak.org";
    if (matched_family == openpak)
        return {};

    // Dev-environment Nintendo suffixes (from NASC_ENV_Dev / slot 3) map straight onto
    // .openpak.org (e.g. nasc.dev.nintendowifi.net -> nasc.openpak.org) to match Traefik.
    size_t replace_len = matched_family.size();
    if (matched_family == ".nintendowifi.net" && name.size() > 21 &&
        name.ends_with(".dev.nintendowifi.net")) {
        replace_len = 21;
    } else if (matched_family == ".nintendo.net" && name.size() > 17 &&
               name.ends_with(".dev.nintendo.net")) {
        replace_len = 17;
    }

    std::string out = name;
    out.replace(out.size() - replace_len, replace_len, openpak);
    return out == name ? std::string{} : out;
}

std::string MapHostWithApplied(const Applied& applied, const std::string& host) {
    if (!applied.fetched)
        return {}; // nothing applied: the caller's compiled-in map is the truth

    const std::string name = ToLower(host);

    // `never`: these names must reach the real internet. A connection test pointed at
    // OpenPak measures OpenPak.
    if (IsInNeverList(name, applied.never))
        return {};

    // The rewrite: the longest applied family wins; the Nintendo suffix becomes
    // ".openpak.org", which is exactly how the compiled-in map pairs names.
    const std::string openpak = ".openpak.org";
    const std::string* best = nullptr;
    size_t best_len = 0;
    auto consider = [&](const std::string& family) {
        const size_t n = family.size();
        if (name.size() > n && name.compare(name.size() - n, n, family) == 0 && n > best_len) {
            best = &family;
            best_len = n;
        }
    };
    for (const std::string& family : applied.suffixes)
        consider(family);
    const std::vector<std::string> families = Families();
    for (const std::string& exact : applied.exact) {
        if (name != exact)
            continue;
        // an exact name rewrites by whatever family it sits under
        for (const std::string& family : families) {
            const size_t n = family.size();
            if (name.size() > n && name.compare(name.size() - n, n, family) == 0) {
                consider(family);
                break;
            }
        }
    }
    if (!best || *best == openpak)
        return {};

    return RewriteMatchedSuffix(name, *best);
}

std::string MapHost(const std::string& host) {
    Applied applied;
    {
        std::lock_guard lock(g_mutex);
        applied = g_applied;
    }
    return MapHostWithApplied(applied, host);
}

std::string MapSocketHost(const std::string& host) {
    Applied applied;
    {
        std::lock_guard lock(g_mutex);
        applied = g_applied;
    }
    const std::string name = ToLower(host);
    if (name.empty())
        return {};

    if (applied.fetched) {
        if (IsInNeverList(name, applied.never))
            return {};
        if (auto it = applied.overrides.find(name); it != applied.overrides.end())
            return it->second;
        if (name == "nncs2.app.openpak.org" || name == "nncs2-lp1.n.n.srv.openpak.org") {
            if (auto it = applied.overrides.find("nncs2.app.nintendowifi.net");
                it != applied.overrides.end())
                return it->second;
        }
        return MapHostWithApplied(applied, name);
    }

    if (name == "conntest.nintendowifi.net")
        return {};
    if (name == "nncs2.app.nintendowifi.net" || name == "nncs2-lp1.n.n.srv.nintendo.net" ||
        name == "nncs2.app.openpak.org")
        return kDefaultNatAddress;
    if (name.size() > 17 && name.ends_with(".nintendowifi.net"))
        return RewriteMatchedSuffix(name, ".nintendowifi.net");
    if (name.size() > 13 && name.ends_with(".nintendo.net"))
        return RewriteMatchedSuffix(name, ".nintendo.net");
    return {};
}

std::string ServerAddress() {
    std::lock_guard lock(g_mutex);
    if (g_applied.fetched && !g_applied.server_address.empty())
        return g_applied.server_address;
    return kDefaultServerAddress;
}

std::string NatAddress() {
    std::lock_guard lock(g_mutex);
    if (g_applied.fetched) {
        if (auto it = g_applied.overrides.find("nncs2.app.nintendowifi.net");
            it != g_applied.overrides.end() && !it->second.empty())
            return it->second;
    }
    return kDefaultNatAddress;
}

std::string EnsureCaPem() {
    static std::mutex ca_mutex;
    std::lock_guard ca_lock(ca_mutex);

    std::string ca_url;
    std::string ca_sha256;
    {
        std::lock_guard lock(g_mutex);
        ca_url = g_applied.ca_url;
        ca_sha256 = g_applied.ca_sha256;
    }

    const std::filesystem::path ca_path = CaPath();
    const std::string stored = ReadFile(ca_path);
    if (stored.find("-----BEGIN CERTIFICATE-----") != std::string::npos) {
        if (ca_sha256.empty() || Sha256Hex(stored) == ca_sha256) {
            return stored;
        }
    }

    std::string url = ca_url.empty() ? "https://openpak.org/api/v1/network/ca.pem" : ca_url;
    const std::string api_base = ApiBaseUrl();
    if (url.rfind("https://openpak.org", 0) == 0 && api_base != "https://openpak.org") {
        url = api_base + url.substr(std::strlen("https://openpak.org"));
    }

    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) {
        return {};
    }
    const std::size_t path_pos = url.find('/', scheme_end + 3);
    const std::string base = path_pos == std::string::npos ? url : url.substr(0, path_pos);
    const std::string path = path_pos == std::string::npos ? "/api/v1/network/ca.pem"
                                                           : url.substr(path_pos);

    httplib::Client client(base);
#ifdef __ANDROID__
    client.load_ca_cert_store(AndroidRoots().data(), AndroidRoots().size());
#endif
    client.set_connection_timeout(kTimeout);
    client.set_read_timeout(kTimeout);
    client.set_follow_location(false);

    const httplib::Headers headers{
        {"User-Agent", "OpenPak-Azahar"},
        {"X-OpenPak-Client", OpenPak3DSIdentity::ClientHeaderValue()},
    };
    const auto result = client.Get(path, headers);
    if (!result || result->status != 200) {
        LOG_WARNING(Service_HTTP, "network profile: could not download CA from {} ({})", url,
                    result ? std::to_string(result->status) : std::string("no answer"));
        return {};
    }
    if (result->body.find("-----BEGIN CERTIFICATE-----") == std::string::npos) {
        LOG_WARNING(Service_HTTP, "network profile: CA response from {} is not PEM", url);
        return {};
    }
    const std::string got_hash = Sha256Hex(result->body);
    if (!ca_sha256.empty() && got_hash != ca_sha256) {
        LOG_WARNING(Service_HTTP, "network profile: CA digest mismatch ({} != {})", ca_sha256,
                    got_hash);
        return {};
    }
    WriteFile(ca_path, result->body);
    LOG_INFO(Service_HTTP, "network profile: CA pinned at {}", ca_path.string());
    return result->body;
}

bool ApplyJsonForTest(const std::string& body, const std::string& source) {
    try {
        auto doc = nlohmann::json::parse(body);
        if (!Validate(doc).empty())
            return false;
        Applied applied = Parse(doc);
        applied.source = source;
        std::lock_guard lock(g_mutex);
        g_applied = std::move(applied);
        return true;
    } catch (const nlohmann::json::exception&) {
        return false;
    }
}

void ResetForTest() {
    std::lock_guard lock(g_mutex);
    g_applied = Applied{};
}

std::string StatusLine() {
    std::lock_guard lock(g_mutex);
    if (g_applied.fetched)
        return fmt::format("Network profile: {} (v{})", g_applied.source, g_applied.version);
    return "Network profile: built-in host map";
}

} // namespace OpenPakProfile
