#include "bungie/ClearTracker.h"
#include "bungie/BungieHttp.h"

#include "config/Config.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <iomanip>
#include <limits>
#include <regex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace vermillion::bungie {
namespace {

constexpr auto kPollInterval = std::chrono::minutes(3);
constexpr auto kRetryInterval = std::chrono::seconds(30);
constexpr auto kNotificationDuration = std::chrono::milliseconds(3200);
// After an activity ends we poll quickly for a short window so the clear (which
// lands in the Bungie API shortly after you reach orbit) shows up within
// seconds, then fall back to the idle interval. Mirrors threepole's approach of
// only polling fast around an activity transition.
constexpr auto kWatchInterval = std::chrono::seconds(4);
constexpr auto kWatchWindow = std::chrono::seconds(120);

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

int json_int(const std::string& text, const std::string& key, int fallback = 0) {
    const std::regex pattern("\"" + key + "\"\\s*:\\s*(-?\\d+)");
    std::smatch match;
    if (!std::regex_search(text, match, pattern)) {
        return fallback;
    }
    try {
        return std::stoi(match[1].str());
    } catch (...) {
        return fallback;
    }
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

bool http_request(const std::wstring& url,
                  const std::wstring& method,
                  const std::string& body,
                  std::string& response,
                  std::string& error) {
    URL_COMPONENTSW components{};
    std::wstring host;
    std::wstring path;
    if (!crack_url(url, components, host, path)) {
        error = "Bad Bungie URL";
        return false;
    }

    HINTERNET session = WinHttpOpen(L"BobLimt Bungie tracker", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        error = "Could not open HTTP session";
        return false;
    }

    configure_bungie_session(session);

    HINTERNET connect = WinHttpConnect(session, host.c_str(), components.nPort, 0);
    if (!connect) {
        WinHttpCloseHandle(session);
        error = "Could not connect to Bungie";
        return false;
    }

    const DWORD flags = components.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = WinHttpOpenRequest(connect, method.c_str(), path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        error = "Could not create Bungie request";
        return false;
    }

    std::wstring headers = L"Accept: application/json\r\nX-API-Key: ";
    headers += widen(kBungieApiKey);
    headers += L"\r\n";
    if (!body.empty()) {
        headers += L"Content-Type: application/json\r\n";
    }

    const bool sent = WinHttpSendRequest(request,
                                         headers.c_str(),
                                         static_cast<DWORD>(-1),
                                         body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
                                         static_cast<DWORD>(body.size()),
                                         static_cast<DWORD>(body.size()),
                                         0) != FALSE;
    bool ok = sent && WinHttpReceiveResponse(request, nullptr);

    DWORD status = 0;
    if (ok) {
        DWORD status_size = sizeof(status);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX);
        ok = status >= 200 && status < 300;
    }

    std::vector<char> bytes;
    while (sent) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request, &available) || available == 0) {
            break;
        }
        const auto start = bytes.size();
        if (start + available > kMaxResponseBytes) {
            ok = false;  // far bigger than any real response
            break;
        }
        bytes.resize(start + available);
        DWORD read = 0;
        if (!WinHttpReadData(request, bytes.data() + start, available, &read)) {
            ok = false;
            break;
        }
        bytes.resize(start + read);
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);

    response.assign(bytes.begin(), bytes.end());
    if (!ok) {
        std::ostringstream out;
        out << "Bungie request failed";
        if (status != 0) {
            out << " (" << status << ")";
        }
        const auto api_error = json_string(response, "ErrorStatus");
        if (!api_error.empty()) {
            out << ": " << api_error;
        }
        error = out.str();
        return false;
    }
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

struct MembershipCandidate {
    int membership_type = 0;
    std::string membership_id;
};

std::vector<MembershipCandidate> parse_membership_candidates(const std::string& text) {
    std::vector<MembershipCandidate> candidates;
    const auto add_candidate = [&](int type, std::string id) {
        if (id.empty() || type == 0) {
            return;
        }
        const bool exists = std::any_of(candidates.begin(), candidates.end(), [&](const MembershipCandidate& candidate) {
            return candidate.membership_type == type && candidate.membership_id == id;
        });
        if (!exists) {
            candidates.push_back({type, id});
        }
    };

    const std::regex type_then_id("\"membershipType\"\\s*:\\s*([0-9]+)[\\s\\S]{0,800}?\"membershipId\"\\s*:\\s*\"([0-9]+)\"");
    for (std::sregex_iterator it(text.begin(), text.end(), type_then_id), last; it != last; ++it) {
        add_candidate(std::stoi((*it)[1].str()), (*it)[2].str());
    }

    const std::regex id_then_type("\"membershipId\"\\s*:\\s*\"([0-9]+)\"[\\s\\S]{0,800}?\"membershipType\"\\s*:\\s*([0-9]+)");
    for (std::sregex_iterator it(text.begin(), text.end(), id_then_type), last; it != last; ++it) {
        add_candidate(std::stoi((*it)[2].str()), (*it)[1].str());
    }

    return candidates;
}

std::vector<std::string> parse_character_ids(const std::string& text) {
    std::vector<std::string> ids;
    const auto key = text.find("\"characterIds\"");
    if (key != std::string::npos) {
        const auto begin = text.find('[', key);
        const auto end = begin == std::string::npos ? std::string::npos : text.find(']', begin);
        if (begin != std::string::npos && end != std::string::npos) {
            const std::string list = text.substr(begin, end - begin);
            const std::regex id_pattern("\"([0-9]+)\"");
            for (std::sregex_iterator it(list.begin(), list.end(), id_pattern), last; it != last; ++it) {
                ids.push_back((*it)[1].str());
            }
        }
    }

    const std::regex character_id_pattern("\"characterId\"\\s*:\\s*\"([0-9]+)\"");
    for (std::sregex_iterator it(text.begin(), text.end(), character_id_pattern), last; it != last; ++it) {
        const auto id = (*it)[1].str();
        if (std::find(ids.begin(), ids.end(), id) == ids.end()) {
            ids.push_back(id);
        }
    }

    const std::regex keyed_character_pattern("\"([0-9]{16,})\"\\s*:\\s*\\{[\\s\\S]*?\"characterId\"");
    for (std::sregex_iterator it(text.begin(), text.end(), keyed_character_pattern), last; it != last; ++it) {
        const auto id = (*it)[1].str();
        if (std::find(ids.begin(), ids.end(), id) == ids.end()) {
            ids.push_back(id);
        }
    }

    return ids;
}

std::pair<std::chrono::system_clock::time_point, std::chrono::system_clock::time_point> current_reset_window() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t now_time = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
    gmtime_s(&utc, &now_time);
    utc.tm_hour = 17;
    utc.tm_min = 0;
    utc.tm_sec = 0;
    const auto reset_time = _mkgmtime(&utc);
    auto start = std::chrono::system_clock::from_time_t(reset_time);
    if (now < start) {
        start -= std::chrono::hours(24);
    }
    return {start, start + std::chrono::hours(24)};
}

std::chrono::system_clock::time_point parse_period_utc(const std::string& value) {
    std::tm tm{};
    std::istringstream input(value.substr(0, 19));
    input >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (input.fail()) {
        return {};
    }
    return std::chrono::system_clock::from_time_t(_mkgmtime(&tm));
}

// Local-calendar day index for an instant, matching the UI heatmap's buckets.
int local_day_index(std::chrono::system_clock::time_point tp) {
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm lt{};
    localtime_s(&lt, &t);
    return days_from_civil(lt.tm_year + 1900, static_cast<unsigned>(lt.tm_mon + 1),
                           static_cast<unsigned>(lt.tm_mday));
}

// First day (local index) of the month `months_back` months before this one, so
// the heatmap can show the current month plus that many prior months.
int history_earliest_day(int months_back) {
    const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm lt{};
    localtime_s(&lt, &t);
    int year = lt.tm_year + 1900;
    int month = lt.tm_mon + 1 - months_back;
    while (month < 1) {
        month += 12;
        --year;
    }
    return days_from_civil(year, static_cast<unsigned>(month), 1);
}

bool activity_completed(const std::string& chunk) {
    const std::regex pattern("\"completed\"\\s*:\\s*\\{[\\s\\S]*?\"value\"\\s*:\\s*([0-9]+(?:\\.[0-9]+)?)");
    std::smatch match;
    if (!std::regex_search(chunk, match, pattern)) {
        return false;
    }
    try {
        return std::stod(match[1].str()) >= 1.0;
    } catch (...) {
        return false;
    }
}

int parse_duration_seconds(const std::string& text);

int count_recent_clears(const std::string& history,
                        std::chrono::system_clock::time_point start,
                        std::chrono::system_clock::time_point end,
                        std::chrono::system_clock::time_point& latest_period,
                        int& latest_duration) {
    int count = 0;
    std::size_t cursor = 0;
    while (true) {
        const auto period_pos = history.find("\"period\"", cursor);
        if (period_pos == std::string::npos) {
            break;
        }
        const auto next_pos = history.find("\"period\"", period_pos + 8);
        const auto chunk = history.substr(period_pos, next_pos == std::string::npos ? std::string::npos : next_pos - period_pos);
        cursor = next_pos == std::string::npos ? history.size() : next_pos;

        const auto period = parse_period_utc(json_string(chunk, "period"));
        if (period < start || period >= end || !activity_completed(chunk)) {
            continue;
        }

        ++count;
        const int duration = parse_duration_seconds(chunk);
        if (period > latest_period && duration >= 0) {
            latest_period = period;
            latest_duration = duration;
        }
    }
    return count;
}

int fetch_recent_clears(int membership_type,
                        const std::string& membership_id,
                        const std::vector<std::string>& character_ids,
                        int mode,
                        std::chrono::system_clock::time_point start,
                        std::chrono::system_clock::time_point end,
                        std::chrono::system_clock::time_point& latest_period,
                        int& latest_duration,
                        std::string& error) {
    int total = 0;
    bool any_request_ok = false;
    for (const auto& character_id : character_ids) {
        const auto history_url = std::wstring(L"https://www.bungie.net/Platform/Destiny2/") + std::to_wstring(membership_type) +
                                 L"/Account/" + widen(membership_id) +
                                 L"/Character/" + widen(character_id) +
                                 L"/Stats/Activities/?count=250&mode=" + std::to_wstring(mode) + L"&page=0";
        std::string history;
        if (!http_request(history_url, L"GET", {}, history, error)) {
            continue;
        }
        any_request_ok = true;
        total += count_recent_clears(history, start, end, latest_period, latest_duration);
    }
    return any_request_ok ? total : -1;
}

constexpr int kMaxHistoryPages = 6;  // 250 activities/page; caps the look-back fetch.

// Bucket one page of activity history into `out` by local calendar day. Reports
// how many activities the page held and the oldest day seen so the caller knows
// whether to keep paging further back.
void accumulate_history(const std::string& history,
                        int earliest_day,
                        bool is_raid,
                        ClearHistory& out,
                        int& entries,
                        int& oldest_day) {
    entries = 0;
    oldest_day = std::numeric_limits<int>::max();
    std::size_t cursor = 0;
    while (true) {
        const auto period_pos = history.find("\"period\"", cursor);
        if (period_pos == std::string::npos) {
            break;
        }
        const auto next_pos = history.find("\"period\"", period_pos + 8);
        const auto chunk = history.substr(period_pos, next_pos == std::string::npos ? std::string::npos : next_pos - period_pos);
        cursor = next_pos == std::string::npos ? history.size() : next_pos;
        ++entries;

        const auto period = parse_period_utc(json_string(chunk, "period"));
        if (period.time_since_epoch().count() == 0) {
            continue;
        }
        const int day = local_day_index(period);
        if (day < oldest_day) {
            oldest_day = day;
        }
        if (day < earliest_day || !activity_completed(chunk)) {
            continue;
        }
        if (is_raid) {
            ++out[day].raid;
        } else {
            ++out[day].dungeon;
        }
    }
}

// Page through each character's raid (mode 4) and dungeon (mode 82) history back
// to `earliest_day`, tallying completed clears per local day for the heatmap.
ClearHistory build_history_map(int membership_type,
                               const std::string& membership_id,
                               const std::vector<std::string>& character_ids,
                               int earliest_day) {
    ClearHistory history;
    const int modes[2] = {4, 82};
    for (int mode_index = 0; mode_index < 2; ++mode_index) {
        const bool is_raid = mode_index == 0;
        for (const auto& character_id : character_ids) {
            for (int page = 0; page < kMaxHistoryPages; ++page) {
                const auto history_url = std::wstring(L"https://www.bungie.net/Platform/Destiny2/") + std::to_wstring(membership_type) +
                                         L"/Account/" + widen(membership_id) +
                                         L"/Character/" + widen(character_id) +
                                         L"/Stats/Activities/?count=250&mode=" + std::to_wstring(modes[mode_index]) +
                                         L"&page=" + std::to_wstring(page);
                std::string response;
                std::string error;
                if (!http_request(history_url, L"GET", {}, response, error)) {
                    break;
                }
                int entries = 0;
                int oldest_day = std::numeric_limits<int>::max();
                accumulate_history(response, earliest_day, is_raid, history, entries, oldest_day);
                // Stop once the page is short (no more history) or we've paged
                // past the earliest day the heatmap can display.
                if (entries < 250 || oldest_day < earliest_day) {
                    break;
                }
            }
        }
    }
    return history;
}

int parse_duration_seconds(const std::string& text) {
    const std::regex pattern("\"activityDurationSeconds\"\\s*:\\s*\\{[\\s\\S]*?\"value\"\\s*:\\s*([0-9]+(?:\\.[0-9]+)?)");
    std::smatch match;
    if (!std::regex_search(text, match, pattern)) {
        return -1;
    }
    try {
        return static_cast<int>(std::stod(match[1].str()));
    } catch (...) {
        return -1;
    }
}

std::string format_duration(int seconds) {
    if (seconds < 0) {
        return {};
    }
    const int hours = seconds / 3600;
    const int minutes = (seconds / 60) % 60;
    const int secs = seconds % 60;
    char buffer[32]{};
    if (hours > 0) {
        std::snprintf(buffer, sizeof(buffer), "%d:%02d:%02d", hours, minutes, secs);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%02d:%02d", minutes, secs);
    }
    return buffer;
}

} // namespace

ClearTracker::ClearTracker(config::Config& config)
    : config_(config) {
    copy_settings_from_config();
}

ClearTracker::~ClearTracker() {
    stop();
}

void ClearTracker::start(HWND notify_window) {
    {
        std::lock_guard lock(mutex_);
        notify_window_ = notify_window;
        stopping_ = false;
        refresh_requested_ = true;
    }
    if (!worker_.joinable()) {
        worker_ = std::thread(&ClearTracker::worker_loop, this);
    }
}

void ClearTracker::stop() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        refresh_requested_ = true;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void ClearTracker::settings_changed() {
    {
        std::lock_guard lock(mutex_);
        copy_settings_from_config();
        refresh_requested_ = true;
        connection_notice_pending_ = !settings_.bungie_id.empty();
        last_seen_raid_clears_ = -1;
        last_seen_dungeon_clears_ = -1;
        history_loaded_ = false;
        history_rebuild_pending_ = false;
        snapshot_ = {};
        snapshot_.configured = !settings_.bungie_id.empty();
        snapshot_.loading = snapshot_.configured;
        snapshot_.status = snapshot_.configured ? L"Loading" : L"Enter Bungie ID";
    }
    if (notify_window_) {
        PostMessageW(notify_window_, kClearTrackerUpdatedMessage, 0, 0);
    }
}

void ClearTracker::request_refresh(bool watch_for_clear) {
    {
        std::lock_guard lock(mutex_);
        if (settings_.bungie_id.empty()) {
            return;
        }
        refresh_requested_ = true;
        if (watch_for_clear) {
            watch_until_ = std::chrono::steady_clock::now() + kWatchWindow;
        }
    }
    if (notify_window_) {
        PostMessageW(notify_window_, kClearTrackerUpdatedMessage, 0, 0);
    }
}

ClearSnapshot ClearTracker::snapshot() const {
    std::lock_guard lock(mutex_);
    return snapshot_;
}

void ClearTracker::worker_loop() {
    auto next_refresh = std::chrono::steady_clock::now();
    while (true) {
        Settings settings;
        bool should_refresh = false;
        {
            std::lock_guard lock(mutex_);
            if (stopping_) {
                return;
            }
            settings = settings_;
            const auto now = std::chrono::steady_clock::now();
            should_refresh = refresh_requested_ || now >= next_refresh;
            if (should_refresh) {
                refresh_requested_ = false;
                snapshot_.configured = !settings.bungie_id.empty();
                snapshot_.loading = snapshot_.configured;
                if (snapshot_.configured && snapshot_.status.empty()) {
                    snapshot_.status = L"Loading";
                }
            }
        }

        if (should_refresh && !settings.bungie_id.empty()) {
            if (notify_window_) {
                PostMessageW(notify_window_, kClearTrackerUpdatedMessage, 0, 0);
            }

            bool build_history = false;
            {
                std::lock_guard lock(mutex_);
                const auto now = std::chrono::steady_clock::now();
                build_history = !history_loaded_ || history_rebuild_pending_ ||
                                (now - history_built_) >= std::chrono::minutes(30);
            }
            const auto result = refresh_now(settings, build_history);
            ClearSnapshot published;
            published.configured = true;
            published.loading = false;
            published.ok = result.ok;
            published.raid_clears = result.raid_clears;
            published.dungeon_clears = result.dungeon_clears;
            published.player = widen(result.player.empty() ? settings.bungie_id : result.player);
            published.status = result.ok ? L"Updated" : widen(result.error.empty() ? "Could not load clears" : result.error);

            bool clear_detected = false;
            {
                std::lock_guard lock(mutex_);
                if (result.ok && connection_notice_pending_) {
                    published.notification_title = L"Bungie ID Connected";
                    published.notification_time = published.player.empty() ? L"Connected" : published.player;
                    published.notification_icon = "Player";
                    published.notification_until = std::chrono::steady_clock::now() + kNotificationDuration;
                    connection_notice_pending_ = false;
                }
                if (result.ok && (result.raid_clears >= 0 || result.dungeon_clears >= 0)) {
                    const bool raid_increased = last_seen_raid_clears_ >= 0 && result.raid_clears > last_seen_raid_clears_;
                    const bool dungeon_increased = last_seen_dungeon_clears_ >= 0 && result.dungeon_clears > last_seen_dungeon_clears_;
                    clear_detected = raid_increased || dungeon_increased;
                    if ((raid_increased || dungeon_increased) && settings.notifications) {
                        const bool show_dungeon = dungeon_increased && !raid_increased;
                        published.notification_title = show_dungeon ? L"Dungeon Clear Result" : L"Raid Clear Result";
                        published.notification_time = widen(result.latest_clear_time.empty() ? "Clear recorded" : result.latest_clear_time);
                        published.notification_icon = show_dungeon ? "Dungeon" : "Raid";
                        published.notification_until = std::chrono::steady_clock::now() + kNotificationDuration;
                    } else {
                        published.notification_title = snapshot_.notification_title;
                        published.notification_time = snapshot_.notification_time;
                        published.notification_icon = snapshot_.notification_icon;
                        published.notification_until = snapshot_.notification_until;
                    }
                    last_seen_raid_clears_ = result.raid_clears;
                    last_seen_dungeon_clears_ = result.dungeon_clears;
                }
                // Keep showing the last good heatmap when this poll didn't rebuild it.
                published.history = result.history ? result.history : snapshot_.history;
                if (result.ok && build_history && result.history) {
                    history_loaded_ = true;
                    history_built_ = std::chrono::steady_clock::now();
                    history_rebuild_pending_ = false;
                }
                // A fresh clear bumps today's cell; rebuild on the next poll.
                if (clear_detected) {
                    history_rebuild_pending_ = true;
                }
                snapshot_ = published;
            }
            if (notify_window_) {
                PostMessageW(notify_window_, kClearTrackerUpdatedMessage, 0, 0);
            }

            const auto now = std::chrono::steady_clock::now();
            std::chrono::steady_clock::time_point next;
            {
                std::lock_guard lock(mutex_);
                // Once the awaited clear is seen, leave the fast-poll window.
                if (clear_detected) {
                    watch_until_ = {};
                }
                const bool watching = now < watch_until_;
                if (!result.ok) {
                    next = now + kRetryInterval;
                } else if (watching) {
                    next = now + kWatchInterval;
                } else {
                    next = now + kPollInterval;
                }
            }
            next_refresh = next;
        }

        for (int i = 0; i < 10; ++i) {
            {
                std::lock_guard lock(mutex_);
                if (stopping_ || refresh_requested_) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }
}

void ClearTracker::copy_settings_from_config() {
    settings_.bungie_id = trim(config_.bungie_id);
    settings_.notifications = config_.bungie_clear_notifications;
    snapshot_.configured = !settings_.bungie_id.empty();
}

ClearTracker::LookupResult ClearTracker::refresh_now(const Settings& settings, bool build_history) {
    LookupResult result;
    std::string display_name;
    int display_code = 0;
    if (!parse_bungie_id(settings.bungie_id, display_name, display_code)) {
        result.error = "Use Name#1234";
        return result;
    }

    std::ostringstream body;
    body << "{\"displayName\":\"" << json_escape(display_name) << "\",\"displayNameCode\":" << display_code << "}";

    std::string response;
    std::string error;
    if (!http_request(L"https://www.bungie.net/Platform/Destiny2/SearchDestinyPlayerByBungieName/-1/",
                      L"POST",
                      body.str(),
                      response,
                      error)) {
        result.error = error;
        return result;
    }

    result.player = json_string(response, "bungieGlobalDisplayName");
    if (result.player.empty()) {
        result.player = display_name + "#" + std::to_string(display_code);
    }

    const auto candidates = parse_membership_candidates(response);
    if (candidates.empty()) {
        result.error = "Bungie ID not found";
        return result;
    }

    const auto [window_start, window_end] = current_reset_window();
    std::string last_error;
    for (const auto& candidate : candidates) {
        const auto profile_url = std::wstring(L"https://www.bungie.net/Platform/Destiny2/") + std::to_wstring(candidate.membership_type) +
                                 L"/Profile/" + widen(candidate.membership_id) + L"/?components=200";
        response.clear();
        if (!http_request(profile_url, L"GET", {}, response, error)) {
            last_error = error.empty() ? "Could not load characters" : error;
            continue;
        }

        const auto character_ids = parse_character_ids(response);
        if (character_ids.empty()) {
            last_error = "No characters found";
            continue;
        }

        std::chrono::system_clock::time_point latest_period{};
        std::chrono::system_clock::time_point latest_raid_period{};
        std::chrono::system_clock::time_point latest_dungeon_period{};
        int latest_duration = -1;
        int latest_raid_duration = -1;
        int latest_dungeon_duration = -1;
        const int raid_clears = fetch_recent_clears(candidate.membership_type, candidate.membership_id, character_ids, 4, window_start, window_end, latest_raid_period, latest_raid_duration, error);
        const int dungeon_clears = fetch_recent_clears(candidate.membership_type, candidate.membership_id, character_ids, 82, window_start, window_end, latest_dungeon_period, latest_dungeon_duration, error);
        if (raid_clears < 0 && dungeon_clears < 0) {
            last_error = error.empty() ? "Clears unavailable" : error;
            continue;
        }

        result.membership_id = candidate.membership_id;
        result.membership_type = candidate.membership_type;
        result.raid_clears = raid_clears;
        result.dungeon_clears = dungeon_clears;
        if (latest_dungeon_period > latest_raid_period) {
            latest_period = latest_dungeon_period;
            latest_duration = latest_dungeon_duration;
            result.latest_clear_type = "Dungeon";
        } else {
            latest_period = latest_raid_period;
            latest_duration = latest_raid_duration;
            result.latest_clear_type = "Raid";
        }
        (void)latest_period;
        result.latest_clear_time = format_duration(latest_duration);
        if (build_history) {
            auto map = build_history_map(candidate.membership_type, candidate.membership_id,
                                         character_ids, history_earliest_day(2));
            result.history = std::make_shared<ClearHistory>(std::move(map));
        }
        result.ok = true;
        return result;
    }

    result.error = last_error.empty() ? "No characters found" : last_error;
    return result;
}

} // namespace vermillion::bungie
