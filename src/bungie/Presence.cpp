#include "bungie/Presence.h"
#include "bungie/BungieHttp.h"

#include "config/Config.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <regex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vermillion::bungie {
namespace {

constexpr auto kPollInterval = std::chrono::seconds(10);
constexpr auto kRetryInterval = std::chrono::seconds(20);

std::wstring widen(const std::string& value) {
    if (value.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
    if (size <= 0) {
        return L"?";
    }
    std::wstring result(static_cast<std::size_t>(size - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, result.data(), size);
    return result;
}

std::string trim(std::string value) {
    const auto first = std::find_if_not(value.begin(), value.end(), [](unsigned char ch) {
        return std::isspace(ch) != 0;
    });
    const auto last = std::find_if_not(value.rbegin(), value.rend(), [](unsigned char ch) {
        return std::isspace(ch) != 0;
    }).base();
    if (first >= last) {
        return {};
    }
    return std::string(first, last);
}

std::string json_escape(const std::string& value) {
    std::string result;
    result.reserve(value.size());
    for (const char ch : value) {
        switch (ch) {
        case '\\': result += "\\\\"; break;
        case '"': result += "\\\""; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default: result.push_back(ch); break;
        }
    }
    return result;
}

std::string json_unescape(std::string value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] != '\\' || i + 1 >= value.size()) {
            result.push_back(value[i]);
            continue;
        }
        const char next = value[++i];
        switch (next) {
        case '"':
        case '\\':
        case '/': result.push_back(next); break;
        case 'n': result.push_back('\n'); break;
        case 'r': result.push_back('\r'); break;
        case 't': result.push_back('\t'); break;
        default: result.push_back(next); break;
        }
    }
    return result;
}

std::string json_string(const std::string& text, const std::string& key) {
    const std::regex pattern("\"" + key + "\"\\s*:\\s*\"((?:\\\\.|[^\"])*)\"");
    std::smatch match;
    if (!std::regex_search(text, match, pattern)) {
        return {};
    }
    return json_unescape(match[1].str());
}

unsigned long long json_uint(const std::string& text, const std::string& key) {
    const std::regex pattern("\"" + key + "\"\\s*:\\s*(\\d+)");
    std::smatch match;
    if (!std::regex_search(text, match, pattern)) {
        return 0;
    }
    try {
        return std::stoull(match[1].str());
    } catch (...) {
        return 0;
    }
}

// Returns the substring of the brace-balanced object/array that starts at the
// first '[' or '{' after `key`. Empty if the key or a balanced span is missing.
std::string balanced_span(const std::string& text, const std::string& key) {
    const auto key_pos = text.find("\"" + key + "\"");
    if (key_pos == std::string::npos) {
        return {};
    }
    auto begin = text.find_first_of("[{", key_pos);
    if (begin == std::string::npos) {
        return {};
    }
    const char open = text[begin];
    const char close = open == '[' ? ']' : '}';
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (std::size_t i = begin; i < text.size(); ++i) {
        const char ch = text[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                in_string = false;
            }
            continue;
        }
        if (ch == '"') {
            in_string = true;
        } else if (ch == open) {
            ++depth;
        } else if (ch == close) {
            if (--depth == 0) {
                return text.substr(begin, i - begin + 1);
            }
        }
    }
    return {};
}

// Splits a JSON array span ("[ {..}, {..} ]") into its top-level object strings.
std::vector<std::string> array_objects(const std::string& array_span) {
    std::vector<std::string> objects;
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    std::size_t object_start = std::string::npos;
    for (std::size_t i = 0; i < array_span.size(); ++i) {
        const char ch = array_span[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                in_string = false;
            }
            continue;
        }
        if (ch == '"') {
            in_string = true;
        } else if (ch == '{') {
            if (depth == 0) {
                object_start = i;
            }
            ++depth;
        } else if (ch == '}') {
            if (--depth == 0 && object_start != std::string::npos) {
                objects.push_back(array_span.substr(object_start, i - object_start + 1));
                object_start = std::string::npos;
            }
        }
    }
    return objects;
}

bool crack_url(const std::wstring& url, URL_COMPONENTSW& components, std::wstring& host, std::wstring& path) {
    components = {};
    components.dwStructSize = sizeof(components);
    components.dwHostNameLength = static_cast<DWORD>(-1);
    components.dwUrlPathLength = static_cast<DWORD>(-1);
    components.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &components)) {
        return false;
    }
    host.assign(components.lpszHostName, components.dwHostNameLength);
    path.assign(components.lpszUrlPath, components.dwUrlPathLength);
    if (components.dwExtraInfoLength > 0) {
        path.append(components.lpszExtraInfo, components.dwExtraInfoLength);
    }
    return true;
}

// Core HTTP helper. `send_api_key` adds the Bungie X-API-Key header (used for
// api.bungie.net Platform calls; omitted for raw image downloads).
bool http_fetch(const std::wstring& url,
                const std::wstring& method,
                const std::string& body,
                bool send_api_key,
                std::vector<unsigned char>& out_bytes) {
    out_bytes.clear();
    URL_COMPONENTSW components{};
    std::wstring host;
    std::wstring path;
    if (!crack_url(url, components, host, path)) {
        return false;
    }

    HINTERNET session = WinHttpOpen(L"BobLimt Bungie presence", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        return false;
    }
    configure_bungie_session(session);

    HINTERNET connect = WinHttpConnect(session, host.c_str(), components.nPort, 0);
    if (!connect) {
        WinHttpCloseHandle(session);
        return false;
    }

    const DWORD flags = components.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = WinHttpOpenRequest(connect, method.c_str(), path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return false;
    }

    std::wstring headers = L"Accept: application/json\r\n";
    if (send_api_key) {
        headers += L"X-API-Key: ";
        headers += widen(kBungieApiKey);
        headers += L"\r\n";
    }
    if (!body.empty()) {
        headers += L"Content-Type: application/json\r\n";
    }

    const bool sent = WinHttpSendRequest(request, headers.c_str(), static_cast<DWORD>(-1),
                                         body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
                                         static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) != FALSE;
    bool ok = sent && WinHttpReceiveResponse(request, nullptr);
    if (ok) {
        DWORD status = 0;
        DWORD status_size = sizeof(status);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX);
        ok = status >= 200 && status < 300;
    }

    while (sent) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request, &available) || available == 0) {
            break;
        }
        const auto start = out_bytes.size();
        if (start + available > kMaxResponseBytes) {
            ok = false;  // far bigger than any real response
            break;
        }
        out_bytes.resize(start + available);
        DWORD read = 0;
        if (!WinHttpReadData(request, out_bytes.data() + start, available, &read)) {
            ok = false;
            break;
        }
        out_bytes.resize(start + read);
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}

bool http_get_json(const std::wstring& url, std::string& response) {
    std::vector<unsigned char> bytes;
    if (!http_fetch(url, L"GET", {}, true, bytes)) {
        return false;
    }
    response.assign(bytes.begin(), bytes.end());
    return true;
}

bool parse_bungie_id(const std::string& value, std::string& display_name, int& display_code) {
    const auto trimmed = trim(value);
    const auto split = trimmed.rfind('#');
    if (split == std::string::npos || split + 1 >= trimmed.size()) {
        return false;
    }
    display_name = trim(trimmed.substr(0, split));
    const auto code_text = trim(trimmed.substr(split + 1));
    if (display_name.empty() || code_text.empty()) {
        return false;
    }
    try {
        display_code = std::stoi(code_text);
    } catch (...) {
        return false;
    }
    return display_code >= 0 && display_code <= 9999;
}

// Resolves a Bungie name to the primary cross-save membership.
bool resolve_membership(const std::string& bungie_id, int& membership_type, std::string& membership_id) {
    std::string display_name;
    int display_code = 0;
    if (!parse_bungie_id(bungie_id, display_name, display_code)) {
        return false;
    }
    std::ostringstream body;
    body << "{\"displayName\":\"" << json_escape(display_name) << "\",\"displayNameCode\":" << display_code << "}";
    std::vector<unsigned char> bytes;
    if (!http_fetch(L"https://www.bungie.net/Platform/Destiny2/SearchDestinyPlayerByBungieName/-1/",
                    L"POST", body.str(), true, bytes)) {
        return false;
    }
    const std::string response(bytes.begin(), bytes.end());
    const auto span = balanced_span(response, "Response");
    const auto objects = array_objects(span);
    // Prefer the membership flagged as the cross-save primary, else the first.
    for (const auto& object : objects) {
        const auto type = json_uint(object, "membershipType");
        const auto id = json_string(object, "membershipId");
        const auto primary = json_uint(object, "crossSaveOverride");
        if (id.empty() || type == 0) {
            continue;
        }
        if (primary != 0 && primary == type) {
            membership_type = static_cast<int>(type);
            membership_id = id;
            return true;
        }
    }
    for (const auto& object : objects) {
        const auto type = json_uint(object, "membershipType");
        const auto id = json_string(object, "membershipId");
        if (!id.empty() && type != 0) {
            membership_type = static_cast<int>(type);
            membership_id = id;
            return true;
        }
    }
    return false;
}

// Manifest lookups are immutable for a session, so cache them on the (single)
// worker thread. Returns the human display name for a definition hash.
std::string manifest_name(const std::string& definition, unsigned long long hash) {
    if (hash == 0) {
        return {};
    }
    static std::unordered_map<std::string, std::string> cache;
    const std::string cache_key = definition + ":" + std::to_string(hash);
    const auto found = cache.find(cache_key);
    if (found != cache.end()) {
        return found->second;
    }
    const auto url = std::wstring(L"https://www.bungie.net/Platform/Destiny2/Manifest/") +
                     widen(definition) + L"/" + widen(std::to_string(hash)) + L"/";
    std::string response;
    std::string name;
    if (http_get_json(url, response)) {
        const auto display = balanced_span(response, "displayProperties");
        name = json_string(display.empty() ? response : display, "name");
    }
    cache.emplace(cache_key, name);
    return name;
}

// Downloads (and caches) the raw emblem icon bytes for the UI thread to decode.
std::shared_ptr<const std::vector<unsigned char>> fetch_image(const std::string& url) {
    if (url.empty()) {
        return nullptr;
    }
    static std::unordered_map<std::string, std::shared_ptr<const std::vector<unsigned char>>> cache;
    const auto found = cache.find(url);
    if (found != cache.end()) {
        return found->second;
    }
    auto bytes = std::make_shared<std::vector<unsigned char>>();
    std::shared_ptr<const std::vector<unsigned char>> result;
    if (http_fetch(widen(url), L"GET", {}, false, *bytes) && !bytes->empty()) {
        result = bytes;
    }
    cache.emplace(url, result);
    return result;
}

std::chrono::system_clock::time_point parse_iso_utc(const std::string& value) {
    if (value.size() < 19) {
        return {};
    }
    std::tm tm{};
    std::istringstream input(value.substr(0, 19));
    input >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (input.fail()) {
        return {};
    }
    return std::chrono::system_clock::from_time_t(_mkgmtime(&tm));
}

// Zero-pads a Bungie name code to the 4-digit "#0000" form.
std::string code4(unsigned long long code) {
    std::ostringstream out;
    out << std::setw(4) << std::setfill('0') << code;
    return out.str();
}

struct ResolvedId {
    std::string name;  // "Name#0000"
    int type = 0;      // primary destiny membershipType
};

// Resolves a Destiny membershipId to its Bungie name + platform via the public
// LinkedProfiles endpoint (transitory party members carry only the id). Cached
// for the session since names/platforms don't change mid-fireteam.
ResolvedId resolve_id(const std::string& membership_id) {
    static std::unordered_map<std::string, ResolvedId> cache;
    if (membership_id.empty()) {
        return {};
    }
    const auto found = cache.find(membership_id);
    if (found != cache.end()) {
        return found->second;
    }
    ResolvedId out;
    const auto url = std::wstring(L"https://www.bungie.net/Platform/Destiny2/-1/Profile/") +
                     widen(membership_id) + L"/LinkedProfiles/";
    std::string response;
    if (http_get_json(url, response)) {
        const auto profiles = balanced_span(response, "profiles");
        const auto objects = array_objects(profiles);
        if (!objects.empty()) {
            const auto& first = objects.front();
            const auto name = json_string(first, "bungieGlobalDisplayName");
            const auto code = json_uint(first, "bungieGlobalDisplayNameCode");
            out.type = static_cast<int>(json_uint(first, "membershipType"));
            if (!name.empty()) {
                out.name = name + "#" + code4(code);
            }
        }
    }
    cache.emplace(membership_id, out);
    return out;
}

// Resolves a member's equipped emblem icon URL via component 200 (the transitory
// emblemHash is the null sentinel for many members). Cached by membershipId.
std::string member_emblem_url(const std::string& membership_id, int membership_type) {
    static std::unordered_map<std::string, std::string> cache;
    if (membership_id.empty() || membership_type == 0) {
        return {};
    }
    const auto found = cache.find(membership_id);
    if (found != cache.end()) {
        return found->second;
    }
    std::string out;
    const auto url = std::wstring(L"https://www.bungie.net/Platform/Destiny2/") +
                     widen(std::to_string(membership_type)) + L"/Profile/" +
                     widen(membership_id) + L"/?components=200";
    std::string response;
    if (http_get_json(url, response)) {
        const auto path = json_string(response, "emblemPath");
        if (!path.empty()) {
            out = path.rfind("http", 0) == 0 ? path : "https://www.bungie.net" + path;
        }
    }
    cache.emplace(membership_id, out);
    return out;
}

// Parses the live fireteam from the Transitory (1000) component, resolving each
// member's name + emblem from their membershipId.
std::vector<PresenceMember> parse_party(const std::string& profile) {
    std::vector<PresenceMember> members;
    const auto transitory = balanced_span(profile, "profileTransitoryData");
    if (transitory.empty()) {
        return members;
    }
    const auto party_span = balanced_span(transitory, "partyMembers");
    for (const auto& object : array_objects(party_span)) {
        const auto id = json_string(object, "membershipId");
        if (id.empty()) {
            continue;
        }
        const auto resolved = resolve_id(id);
        PresenceMember member;
        member.name = widen(!resolved.name.empty() ? resolved.name : json_string(object, "displayName"));
        if (member.name.empty()) {
            member.name = L"Guardian";
        }
        member.emblem_url = member_emblem_url(id, resolved.type);
        member.emblem_bytes = fetch_image(member.emblem_url);
        members.push_back(std::move(member));
    }
    return members;
}

} // namespace

PresenceTracker::PresenceTracker(config::Config& config) : config_(config) {
    copy_settings_from_config();
}

PresenceTracker::~PresenceTracker() {
    stop();
}

void PresenceTracker::start(HWND notify_window) {
    notify_window_ = notify_window;
    {
        std::lock_guard lock(mutex_);
        if (worker_.joinable()) {
            return;
        }
        stopping_ = false;
    }
    worker_ = std::thread(&PresenceTracker::worker_loop, this);
}

void PresenceTracker::stop() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void PresenceTracker::settings_changed() {
    copy_settings_from_config();
}

PresenceSnapshot PresenceTracker::snapshot() const {
    std::lock_guard lock(mutex_);
    return snapshot_;
}

// Reads the current Bungie ID from config (call from the UI/main thread only,
// which is the sole writer of config_). Only acts when the ID actually changes,
// so it is cheap to call every UI tick; on change it drops the cached membership
// and forces a fresh lookup.
void PresenceTracker::copy_settings_from_config() {
    const auto bungie_id = trim(config_.bungie_id);
    std::lock_guard lock(mutex_);
    snapshot_.configured = !bungie_id.empty();
    if (bungie_id == settings_.bungie_id) {
        return;
    }
    settings_.bungie_id = bungie_id;
    membership_type_ = 0;
    membership_id_.clear();
    refresh_requested_ = true;
}

PresenceSnapshot PresenceTracker::refresh_now(const Settings& settings) {
    PresenceSnapshot result;
    result.configured = !settings.bungie_id.empty();
    if (!result.configured) {
        result.status = L"Set your Bungie ID in Settings to see your fireteam.";
        return result;
    }

    int membership_type = 0;
    std::string membership_id;
    {
        std::lock_guard lock(mutex_);
        membership_type = membership_type_;
        membership_id = membership_id_;
    }
    if (membership_id.empty()) {
        if (!resolve_membership(settings.bungie_id, membership_type, membership_id)) {
            result.status = L"Bungie ID not found.";
            return result;
        }
        std::lock_guard lock(mutex_);
        membership_type_ = membership_type;
        membership_id_ = membership_id;
    }

    const auto profile_url = std::wstring(L"https://www.bungie.net/Platform/Destiny2/") +
                             widen(std::to_string(membership_type)) + L"/Profile/" +
                             widen(membership_id) + L"/?components=204,1000";
    std::string profile;
    if (!http_get_json(profile_url, profile)) {
        result.status = L"Could not reach Bungie.";
        return result;
    }

    // Current activity from CharacterActivities (204). Every character keeps a
    // currentActivityHash, including the ones not being played: those keep
    // their last activity (usually Orbit) and its old start time. So pair each
    // character's currentActivityHash with its dateActivityStarted (the
    // nearest one before it; the availableActivities array in between holds no
    // such key) and take the character whose activity started most recently:
    // that is the one being played.
    unsigned long long activity_hash = 0;
    std::string started_text;
    {
        const std::regex hash_re("\"currentActivityHash\"\\s*:\\s*(\\d+)");
        const std::regex date_re("\"dateActivityStarted\"\\s*:\\s*\"([^\"]*)\"");
        std::chrono::system_clock::time_point newest{};
        std::size_t searched_from = 0;
        for (std::sregex_iterator it(profile.begin(), profile.end(), hash_re), last; it != last; ++it) {
            unsigned long long value = 0;
            try {
                value = std::stoull((*it)[1].str());
            } catch (...) {
                continue;
            }
            const auto hash_pos = static_cast<std::size_t>(it->position(0));
            // This character's start date: the last one between the previous
            // character's hash and this hash.
            std::string date_text;
            const std::string between = profile.substr(searched_from, hash_pos - searched_from);
            for (std::sregex_iterator d(between.begin(), between.end(), date_re), end_d; d != end_d; ++d) {
                date_text = (*d)[1].str();
            }
            searched_from = hash_pos;
            if (value == 0) {
                continue;
            }
            const auto started = parse_iso_utc(date_text);
            if (activity_hash == 0 || started > newest) {
                activity_hash = value;
                started_text = date_text;
                newest = started;
            }
        }
    }

    if (activity_hash != 0) {
        result.in_activity = true;
        result.activity_started = parse_iso_utc(started_text);
        const auto activity_url = std::wstring(L"https://www.bungie.net/Platform/Destiny2/Manifest/DestinyActivityDefinition/") +
                                  widen(std::to_string(activity_hash)) + L"/";
        std::string activity_def;
        std::string name;
        std::string type;
        if (http_get_json(activity_url, activity_def)) {
            const auto display = balanced_span(activity_def, "displayProperties");
            name = json_string(display.empty() ? activity_def : display, "name");
            const auto type_hash = json_uint(activity_def, "activityTypeHash");
            type = manifest_name("DestinyActivityTypeDefinition", type_hash);
        }
        if (!name.empty()) {
            result.activity = type.empty() ? widen(name) : widen(type + ": " + name);
        } else if (!type.empty()) {
            result.activity = widen(type);
        } else {
            // Orbit / character select / loading screens have no activity-def
            // name; the API exposes them as the well-known empty-name activity.
            result.activity = L"Orbit";
        }
    }

    auto members = parse_party(profile);
    result.members = std::make_shared<const std::vector<PresenceMember>>(std::move(members));
    result.ok = true;
    if (!result.in_activity && result.members->empty()) {
        result.status = L"Not in an activity.";
    } else if (result.in_activity && result.activity.empty()) {
        result.activity = L"In an activity";
    }
    return result;
}

void PresenceTracker::worker_loop() {
    auto next_due = std::chrono::steady_clock::now();
    while (true) {
        {
            std::lock_guard lock(mutex_);
            if (stopping_) {
                return;
            }
        }

        const auto now = std::chrono::steady_clock::now();
        bool due = now >= next_due;
        {
            std::lock_guard lock(mutex_);
            if (refresh_requested_) {
                due = true;
                refresh_requested_ = false;
            }
        }

        if (due) {
            Settings settings;
            {
                std::lock_guard lock(mutex_);
                settings = settings_;
            }

            {
                std::lock_guard lock(mutex_);
                snapshot_.configured = !settings.bungie_id.empty();
                snapshot_.loading = !snapshot_.ok;
            }

            auto fresh = refresh_now(settings);

            {
                std::lock_guard lock(mutex_);
                // Preserve the prior roster/activity if a transient poll failed, so
                // the card does not flicker to empty between successful polls.
                if (!fresh.ok && snapshot_.ok) {
                    fresh.in_activity = snapshot_.in_activity;
                    fresh.activity = snapshot_.activity;
                    fresh.activity_started = snapshot_.activity_started;
                    fresh.members = snapshot_.members;
                    fresh.ok = true;
                }
                fresh.loading = false;
                snapshot_ = fresh;
            }

            if (notify_window_) {
                PostMessageW(notify_window_, kPresenceUpdatedMessage, 0, 0);
            }
            next_due = std::chrono::steady_clock::now() + (fresh.ok ? kPollInterval : kRetryInterval);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

} // namespace vermillion::bungie
