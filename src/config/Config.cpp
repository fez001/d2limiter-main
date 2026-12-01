#include "config/Config.h"
#include "config/ConfigBlob.h"
#include "system/AtomicFile.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace vermillion::config {

namespace {

// Where the value of "name" starts (after the colon and any spaces), or npos.
// Only a real key counts: the quoted name followed by a colon. A string value
// can't fake one, since json_escape writes its quotes as \".
std::size_t find_value(const std::string& text, const std::string& name) {
    const auto key = "\"" + name + "\"";
    for (auto pos = text.find(key); pos != std::string::npos; pos = text.find(key, pos + 1)) {
        auto cursor = pos + key.size();
        while (cursor < text.size() && std::isspace(static_cast<unsigned char>(text[cursor]))) {
            ++cursor;
        }
        if (cursor >= text.size() || text[cursor] != ':') {
            continue;
        }
        ++cursor;
        while (cursor < text.size() && std::isspace(static_cast<unsigned char>(text[cursor]))) {
            ++cursor;
        }
        return cursor;
    }
    return std::string::npos;
}

bool read_bool(const std::string& text, const std::string& name, bool fallback) {
    // The key's own value only. (This used to take the next "true"/"false"
    // anywhere after the key, so a non-bool value read a later key's.)
    auto cursor = find_value(text, name);
    if (cursor == std::string::npos) {
        return fallback;
    }
    if (text[cursor] == '"') {
        ++cursor;  // tolerate "true" / "false" written as strings
    }
    if (text.compare(cursor, 4, "true") == 0 || text.compare(cursor, 1, "1") == 0) {
        return true;
    }
    if (text.compare(cursor, 5, "false") == 0 || text.compare(cursor, 1, "0") == 0) {
        return false;
    }
    return fallback;
}

long long read_int64(const std::string& text, const std::string& name, long long fallback) {
    const auto cursor = find_value(text, name);
    if (cursor == std::string::npos) {
        return fallback;
    }

    std::size_t end = cursor;
    if (end < text.size() && text[end] == '-') {
        ++end;
    }
    while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end]))) {
        ++end;
    }

    try {
        return std::stoll(text.substr(cursor, end - cursor));
    } catch (...) {
        return fallback;
    }
}

std::string read_string(const std::string& text, const std::string& name, const std::string& fallback) {
    const auto begin = find_value(text, name);
    if (begin == std::string::npos || text[begin] != '"') {
        return fallback;
    }

    std::string result;
    bool escaped = false;
    for (std::size_t i = begin + 1; i < text.size(); ++i) {
        const char ch = text[i];
        if (escaped) {
            switch (ch) {
            case 'n': result.push_back('\n'); break;
            case 'r': result.push_back('\r'); break;
            case 't': result.push_back('\t'); break;
            case 'u': {
                // \u00XX, as json_escape writes other control characters.
                unsigned value = 0;
                std::size_t digits = 0;
                while (digits < 4 && i + 1 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1]))) {
                    const char hex = text[++i];
                    value = value * 16 + static_cast<unsigned>(std::isdigit(static_cast<unsigned char>(hex))
                                                                   ? hex - '0'
                                                                   : (std::tolower(static_cast<unsigned char>(hex)) - 'a' + 10));
                    ++digits;
                }
                if (digits == 4 && value < 0x80) {
                    result.push_back(static_cast<char>(value));
                }
                break;
            }
            default: result.push_back(ch); break;
            }
            escaped = false;
        } else if (ch == '\\') {
            escaped = true;
        } else if (ch == '"') {
            return result;
        } else {
            result.push_back(ch);
        }
    }

    return fallback;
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
        default:
            if (static_cast<unsigned char>(ch) < 0x20) {
                // Other control characters: \u00XX keeps the file valid JSON.
                static constexpr char kHex[] = "0123456789abcdef";
                result += "\\u00";
                result.push_back(kHex[(static_cast<unsigned char>(ch) >> 4) & 0x0F]);
                result.push_back(kHex[static_cast<unsigned char>(ch) & 0x0F]);
            } else {
                result.push_back(ch);
            }
            break;
        }
    }
    return result;
}

std::vector<SwapProfile> default_swap_profiles() {
    std::vector<SwapProfile> profiles;
    for (int i = 0; i < kSwapProfileCount; ++i) {
        // Every profile starts the same (used when there's no cfg). Only set
        // here: SwapProfile's own field defaults also fill in older saved
        // presets, so they stay as they are.
        SwapProfile profile;
        profile.vanilla_mode = true;
        profile.swap_count = 3000;          // Duration (ms)
        profile.swap_delay_ms = 75;         // Click delay
        profile.pause_delay_ms = 700;       // Inventory settle
        profile.loadout_delay_ms = 350;     // Loadout settle
        profile.per_click_delays = false;   // Per-loadout delays off
        profile.ul_3074 = true;
        profile.dl_3074 = true;
        profile.ul_27k = false;
        profile.dl_27k = false;
        profile.auto_disable_buffering = true;
        profile.untick_delay_ms = 500;      // UL untick delay
        profile.dl_untick_delay_ms = 500;   // DL untick delay
        if (i == kShipSkipSwapProfileIndex) {
            profile.name = "Skip Profile";
            apply_legacy_swap_ports(profile, true, false, true);
        } else {
            profile.name = "Swap " + std::to_string(i + 1);
        }
        profile.ending_loadout = 1;
        profiles.push_back(profile);
    }
    return profiles;
}

std::string profile_key(int profile, const std::string& name) {
    return "Swap" + std::to_string(profile) + name;
}

struct KeybindFieldRef {
    const char* key;
    std::vector<core::KeyCode> KeybindSettings::* field;
};

constexpr KeybindFieldRef kKeybindProfileFields[] = {
    {"PveInbound", &KeybindSettings::pve_inbound},
    {"PveOutbound", &KeybindSettings::pve_outbound},
    {"PveSlowOutbound", &KeybindSettings::pve_slow_outbound},
    {"PveSlowInbound", &KeybindSettings::pve_slow_inbound},
    {"PvpInbound", &KeybindSettings::pvp_inbound},
    {"PvpOutbound", &KeybindSettings::pvp_outbound},
    {"ApiBlock", &KeybindSettings::api_block},
    {"Instance30k", &KeybindSettings::instance_30k},
    {"InstanceSlow", &KeybindSettings::instance_slow},
    {"InstanceSuper", &KeybindSettings::instance_super},
    {"Reconnect", &KeybindSettings::reconnect},
    {"Reinject", &KeybindSettings::reinject},
    {"LoadManipulation", &KeybindSettings::load_manipulation},
    {"GamePause", &KeybindSettings::game_pause},
    {"FirstInputArm", &KeybindSettings::first_input_arm},
    {"FirstInputPause", &KeybindSettings::first_input_pause},
    {"FirstInputReset", &KeybindSettings::first_input_reset},
    {"Weasel", &KeybindSettings::weasel},
    {"WitnessButtons", &KeybindSettings::witness_buttons},
    {"Shot7500", &KeybindSettings::shot_7500},
    {"FpsCap", &KeybindSettings::fps_cap},
    {"CrosshairToggle", &KeybindSettings::crosshair_toggle},
};

}  // namespace

const char* keybind_name(std::vector<core::KeyCode> KeybindSettings::* field) {
    for (const auto& ref : kKeybindProfileFields) {
        if (ref.field == field) {
            return ref.key;
        }
    }
    return nullptr;
}

bool Config::is_double_press(const char* bind) const {
    return bind != nullptr &&
           std::find(double_press_binds.begin(), double_press_binds.end(), bind) != double_press_binds.end();
}

void Config::set_double_press(const char* bind, bool on) {
    if (bind == nullptr) {
        return;
    }
    const auto found = std::find(double_press_binds.begin(), double_press_binds.end(), bind);
    if (on && found == double_press_binds.end()) {
        double_press_binds.emplace_back(bind);
    } else if (!on && found != double_press_binds.end()) {
        double_press_binds.erase(found);
    }
}

namespace {

struct PadBindFieldRef {
    const char* key;
    std::uint32_t PadBindSettings::* field;
};

constexpr PadBindFieldRef kPadBindFields[] = {
    {"PveInbound", &PadBindSettings::pve_inbound},
    {"PveOutbound", &PadBindSettings::pve_outbound},
    {"PveSlowOutbound", &PadBindSettings::pve_slow_outbound},
    {"PveSlowInbound", &PadBindSettings::pve_slow_inbound},
    {"Reinject", &PadBindSettings::reinject},
    {"PvpInbound", &PadBindSettings::pvp_inbound},
    {"PvpOutbound", &PadBindSettings::pvp_outbound},
    {"ApiBlock", &PadBindSettings::api_block},
    {"Weasel", &PadBindSettings::weasel},
    {"Instance30k", &PadBindSettings::instance_30k},
    {"InstanceSlow", &PadBindSettings::instance_slow},
    {"InstanceSuper", &PadBindSettings::instance_super},
    {"Reconnect", &PadBindSettings::reconnect},
    {"LoadManipulation", &PadBindSettings::load_manipulation},
    {"WitnessButtons", &PadBindSettings::witness_buttons},
    {"Shot7500", &PadBindSettings::shot_7500},
    {"FpsCap", &PadBindSettings::fps_cap},
    {"GamePause", &PadBindSettings::game_pause},
    {"FirstInputArm", &PadBindSettings::first_input_arm},
    {"FirstInputPause", &PadBindSettings::first_input_pause},
    {"FirstInputReset", &PadBindSettings::first_input_reset},
    {"CrosshairToggle", &PadBindSettings::crosshair_toggle},
};

std::string keybind_profile_key(int profile, const std::string& name) {
    return "KeybindProfile" + std::to_string(profile) + name;
}

std::vector<core::KeyCode> read_keybind(const std::string& text, const std::string& name, const std::vector<core::KeyCode>& fallback) {
    std::vector<core::KeyCode> result;
    for (std::size_t i = 0; i < 4; ++i) {
        const auto fallback_value = i < fallback.size() ? static_cast<int>(fallback[i]) : 0;
        const auto key_name = i == 0 ? name : name + std::to_string(i + 1);
        const auto value = read_int64(text, key_name, fallback_value);
        if (value == 0) {
            continue;
        }
        const auto key = static_cast<core::KeyCode>(static_cast<int>(value));
        if (std::find(result.begin(), result.end(), key) == result.end()) {
            result.push_back(key);
        }
    }
    return result;
}

int keybind_part(const std::vector<core::KeyCode>& keys, std::size_t index) {
    return index < keys.size() ? static_cast<int>(keys[index]) : 0;
}

void write_keybind_entries(std::ostream& output,
                           const std::string& name,
                           const std::vector<core::KeyCode>& keys,
                           bool trailing_comma) {
    for (std::size_t i = 0; i < 4; ++i) {
        output << "    \"" << name;
        if (i != 0) {
            output << (i + 1);
        }
        output << "\": " << keybind_part(keys, i);
        if (i < 3 || trailing_comma) {
            output << ",";
        }
        output << "\n";
    }
}

} // namespace

Config Config::load_or_default(const std::filesystem::path& path) {
    Config config;
    config.swap_profiles = default_swap_profiles();

    std::ifstream input(path);
    if (!input) {
        return config;
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    const auto text = buffer.str();

    config.bungie_id = read_string(text, "BungieId", config.bungie_id);
    config.show_raid_clears = read_bool(text, "ShowRaidClears", config.show_raid_clears);
    config.show_dungeon_clears = read_bool(text, "ShowDungeonClears", config.show_dungeon_clears);
    config.bungie_clear_notifications = read_bool(text, "BungieClearNotifications", config.bungie_clear_notifications);
    config.interception_active = read_bool(text, "InterceptionActive", config.interception_active);
    config.app.alt_tab_suppress_keybinds = read_bool(text, "AltTabSuppressKeybinds", config.app.alt_tab_suppress_keybinds);
    config.controller_binds_enabled = read_bool(text, "ControllerBindsEnabled", config.controller_binds_enabled);
    config.packet_log_enabled = read_bool(text, "PacketLogEnabled", config.packet_log_enabled);
    for (const auto& field : kPadBindFields) {
        config.pad_binds.*field.field = static_cast<std::uint32_t>(
            std::max<long long>(0, read_int64(text, std::string("PadBind") + field.key, 0)));
    }

    config.pve.buffer = read_bool(text, "PveBuffer", config.pve.buffer);
    config.pve.auto_resync = read_bool(text, "PveAutoResync", config.pve.auto_resync);

    config.pvp.buffer = read_bool(text, "PvpBuffer", config.pvp.buffer);
    config.pvp.auto_resync = read_bool(text, "PvpAutoResync", config.pvp.auto_resync);


    config.instance.buffer = read_bool(text, "InstanceBuffer", config.instance.buffer);
    config.instance_long_auto_resync = read_bool(text, "InstanceLongAutoResync", config.instance_long_auto_resync);
    config.instance_slow_auto_resync = read_bool(text, "InstanceSlowAutoResync", config.instance_slow_auto_resync);
    config.load_manipulation_auto = read_bool(text, "LoadManipulationAuto", config.load_manipulation_auto);
    config.load_manipulation_duration_ms = static_cast<int>(read_int64(text, "LoadManipulationDurationMs", config.load_manipulation_duration_ms));
    config.ship_skip_enabled = read_bool(text, "ShipSkipEnabled", config.ship_skip_enabled);
    config.ship_skip_visual = read_bool(text, "ShipSkipVisual", config.ship_skip_visual);
    config.ship_skip_search_ms = std::clamp(static_cast<int>(read_int64(text, "ShipSkipSearchMs", config.ship_skip_search_ms)), 1000, 120000);
    config.ship_skip_force_focus = read_bool(text, "ShipSkipForceFocus", config.ship_skip_force_focus);
    // Old Shot Sync / Drip Flush keys (Damage*, UlSlowDamage*) are ignored.
    config.witness_use_7500 = read_bool(text, "WitnessUse7500", config.witness_use_7500);
    config.witness_ul_lead_ms = std::clamp(static_cast<int>(read_int64(text, "WitnessUlLeadMs", config.witness_ul_lead_ms)), 0, 60000);
    config.witness_7500_ms = std::clamp(static_cast<int>(read_int64(text, "Witness7500Ms", config.witness_7500_ms)), 0, 60000);
    config.witness_click1_ms = std::clamp(static_cast<int>(read_int64(text, "WitnessClick1Ms", config.witness_click1_ms)), 0, 60000);
    config.witness_click2_ms = std::clamp(static_cast<int>(read_int64(text, "WitnessClick2Ms", config.witness_click2_ms)), 0, 60000);
    config.witness_click3_ms = std::clamp(static_cast<int>(read_int64(text, "WitnessClick3Ms", config.witness_click3_ms)), 0, 60000);
    config.shot_7500_untick_ms = std::clamp(static_cast<int>(read_int64(text, "Shot7500UntickMs", config.shot_7500_untick_ms)), 0, 60000);
    config.double_press_ms = std::clamp(static_cast<int>(read_int64(text, "DoublePressMs", config.double_press_ms)), 100, 2000);
    {
        // "Reinject,Weasel": bind names; unknown ones are dropped.
        config.double_press_binds.clear();
        const std::string list = read_string(text, "DoublePressBinds", "");
        std::size_t start = 0;
        while (start <= list.size()) {
            const std::size_t comma = std::min(list.find(',', start), list.size());
            const std::string name = list.substr(start, comma - start);
            for (const auto& ref : kKeybindProfileFields) {
                if (name == ref.key) {
                    config.set_double_press(ref.key, true);
                }
            }
            start = comma + 1;
        }
    }
    config.reinject_ports = std::clamp(static_cast<int>(read_int64(text, "ReinjectPorts", config.reinject_ports)), 0, 15);
    config.reinject_duration_ms = std::clamp(static_cast<int>(read_int64(text, "ReinjectDurationMs", config.reinject_duration_ms)), 0, 2000);
    config.fps_cap = std::clamp(static_cast<int>(read_int64(text, "FpsCap", config.fps_cap)), 1, 1000);
    config.fps_cap_auto = read_bool(text, "FpsCapAuto", config.fps_cap_auto);
    config.fps_cap_game_fps = std::clamp(static_cast<int>(read_int64(text, "FpsCapGameFps", config.fps_cap_game_fps)), 1, 2000);
    config.shot_7500_hold_ms = std::clamp(static_cast<int>(read_int64(text, "Shot7500HoldMs", config.shot_7500_hold_ms)), 0, 60000);
    config.api_auto_disable_ms = std::max(0, static_cast<int>(read_int64(text, "ApiAutoDisableMs", config.api_auto_disable_ms)));
    config.instance_auto_disable_ms = std::max(0, static_cast<int>(read_int64(text, "InstanceAutoDisableMs", config.instance_auto_disable_ms)));
    config.instance_slow_auto_disable_ms = std::max(0, static_cast<int>(read_int64(text, "InstanceSlowAutoDisableMs", config.instance_slow_auto_disable_ms)));
    config.instance_super_auto_disable_ms = std::max(0, static_cast<int>(read_int64(text, "InstanceSuperAutoDisableMs", config.instance_super_auto_disable_ms)));
    config.instance_super_stall_ms = std::max(1000, static_cast<int>(read_int64(text, "InstanceSuperStallMs", config.instance_super_stall_ms)));
    config.raid_clears_x = static_cast<int>(read_int64(text, "RaidClearsX", config.raid_clears_x));
    config.raid_clears_y = static_cast<int>(read_int64(text, "RaidClearsY", config.raid_clears_y));

    config.overlay_ui.show_app_icon = read_bool(text, "OverlayShowAppIcon", config.overlay_ui.show_app_icon);
    config.overlay_ui.show_timer = read_bool(text, "OverlayShowTimer", config.overlay_ui.show_timer);
    config.overlay_ui.show_modules = read_bool(text, "OverlayShowModules", config.overlay_ui.show_modules);
    config.overlay_ui.show_module_icons = read_bool(text, "OverlayShowModuleIcons", config.overlay_ui.show_module_icons);
    config.overlay_ui.show_badge_directions = read_bool(text, "OverlayShowBadgeDirections", config.overlay_ui.show_badge_directions);
    config.overlay_ui.show_badge_seconds = read_bool(text, "OverlayShowBadgeSeconds", config.overlay_ui.show_badge_seconds);
    config.overlay_ui.accent_rgb = static_cast<std::uint32_t>(read_int64(text, "OverlayAccentRgb", config.overlay_ui.accent_rgb));
    config.overlay_ui.icon_mode = static_cast<int>(read_int64(text, "OverlayIconMode", config.overlay_ui.icon_mode));
    config.overlay_ui.module_style = std::clamp(static_cast<int>(read_int64(text, "OverlayModuleStyle", config.overlay_ui.module_style)), 0, 1);
    config.overlay_ui.module_badge_scale = static_cast<int>(read_int64(text, "OverlayModuleBadgeScale", config.overlay_ui.module_badge_scale));
    config.overlay_ui.app_icon_scale = static_cast<int>(read_int64(text, "OverlayAppIconScale", config.overlay_ui.app_icon_scale));
    config.overlay_ui.panel_opacity = static_cast<int>(read_int64(text, "OverlayPanelOpacity", config.overlay_ui.panel_opacity));
    config.overlay_ui.timer_x = static_cast<int>(read_int64(text, "OverlayTimerX", config.overlay_ui.timer_x));
    config.overlay_ui.timer_y = static_cast<int>(read_int64(text, "OverlayTimerY", config.overlay_ui.timer_y));
    config.overlay_ui.timer_width = static_cast<int>(read_int64(text, "OverlayTimerWidth", config.overlay_ui.timer_width));
    config.overlay_ui.timer_height = static_cast<int>(read_int64(text, "OverlayTimerHeight", config.overlay_ui.timer_height));
    config.overlay_ui.raid_clears_width = static_cast<int>(read_int64(text, "OverlayRaidClearsWidth", config.overlay_ui.raid_clears_width));
    config.overlay_ui.raid_clears_height = static_cast<int>(read_int64(text, "OverlayRaidClearsHeight", config.overlay_ui.raid_clears_height));
    // Older configs had a separate transparent switch; it is now opacity 0.
    if (read_bool(text, "OverlayTransparentBackgrounds", false)) {
        config.overlay_ui.panel_opacity = 0;
    }
    config.overlay_ui.region_x = static_cast<int>(read_int64(text, "OverlayRegionX", config.overlay_ui.region_x));
    config.overlay_ui.region_y = static_cast<int>(read_int64(text, "OverlayRegionY", config.overlay_ui.region_y));
    config.overlay_ui.region_width = static_cast<int>(read_int64(text, "OverlayRegionWidth", config.overlay_ui.region_width));
    config.overlay_ui.region_height = static_cast<int>(read_int64(text, "OverlayRegionHeight", config.overlay_ui.region_height));
    config.overlay_ui.show_net_monitor = read_bool(text, "OverlayShowNetMonitor", config.overlay_ui.show_net_monitor);
    config.overlay_ui.net_monitor_x = static_cast<int>(read_int64(text, "OverlayNetMonitorX", config.overlay_ui.net_monitor_x));
    config.overlay_ui.net_monitor_y = static_cast<int>(read_int64(text, "OverlayNetMonitorY", config.overlay_ui.net_monitor_y));
    config.overlay_ui.net_monitor_width = static_cast<int>(read_int64(text, "OverlayNetMonitorWidth", config.overlay_ui.net_monitor_width));
    config.overlay_ui.net_monitor_height = static_cast<int>(read_int64(text, "OverlayNetMonitorHeight", config.overlay_ui.net_monitor_height));
    config.overlay_ui.show_first_input_timer = read_bool(text, "OverlayShowFirstInputTimer", config.overlay_ui.show_first_input_timer);
    config.overlay_ui.first_input_timer_x = static_cast<int>(read_int64(text, "OverlayFirstInputTimerX", config.overlay_ui.first_input_timer_x));
    config.overlay_ui.first_input_timer_y = static_cast<int>(read_int64(text, "OverlayFirstInputTimerY", config.overlay_ui.first_input_timer_y));
    config.overlay_ui.first_input_timer_width = static_cast<int>(read_int64(text, "OverlayFirstInputTimerWidth", config.overlay_ui.first_input_timer_width));
    config.overlay_ui.first_input_timer_height = static_cast<int>(read_int64(text, "OverlayFirstInputTimerHeight", config.overlay_ui.first_input_timer_height));
    config.overlay_ui.show_key_display = read_bool(text, "OverlayShowKeyDisplay", config.overlay_ui.show_key_display);
    config.overlay_ui.key_display_visibility = static_cast<int>(read_int64(text, "OverlayKeyDisplayVisibility", config.overlay_ui.key_display_visibility));
    config.overlay_ui.key_display_x = static_cast<int>(read_int64(text, "OverlayKeyDisplayX", config.overlay_ui.key_display_x));
    config.overlay_ui.key_display_y = static_cast<int>(read_int64(text, "OverlayKeyDisplayY", config.overlay_ui.key_display_y));
    config.overlay_ui.key_display_scale = static_cast<int>(read_int64(text, "OverlayKeyDisplayScale", config.overlay_ui.key_display_scale));
    config.overlay_ui.key_display_visible_mask = static_cast<std::uint64_t>(read_int64(text, "OverlayKeyDisplayVisibleMask", static_cast<long long>(config.overlay_ui.key_display_visible_mask)));
    config.overlay_ui.show_run_timer = read_bool(text, "OverlayShowRunTimer", config.overlay_ui.show_run_timer);
    // Timer switches: older configs had only the overlay flags, which doubled
    // as the switch, so an absent key inherits them.
    config.first_input_timer_enabled =
        read_bool(text, "FirstInputTimerEnabled", config.overlay_ui.show_first_input_timer);
    config.run_timer_enabled = read_bool(text, "RunTimerEnabled", config.overlay_ui.show_run_timer);
    config.crosshair_enabled = read_bool(text, "CrosshairEnabled", config.crosshair_enabled);
    config.crosshair_hide_in_menus = read_bool(text, "CrosshairHideInMenus", config.crosshair_hide_in_menus);
    config.crosshair_style = std::clamp(static_cast<int>(read_int64(text, "CrosshairStyle", config.crosshair_style)), 0, 2);
    config.crosshair_rgb = static_cast<std::uint32_t>(read_int64(text, "CrosshairRgb", config.crosshair_rgb)) & 0xFFFFFFu;
    config.crosshair_size = std::clamp(static_cast<int>(read_int64(text, "CrosshairSize", config.crosshair_size)), 2, 40);
    config.crosshair_thickness = std::clamp(static_cast<int>(read_int64(text, "CrosshairThickness", config.crosshair_thickness)), 1, 10);
    config.crosshair_gap = std::clamp(static_cast<int>(read_int64(text, "CrosshairGap", config.crosshair_gap)), 0, 20);
    config.crosshair_opacity = std::clamp(static_cast<int>(read_int64(text, "CrosshairOpacity", config.crosshair_opacity)), 10, 100);
    config.crosshair_outline = read_bool(text, "CrosshairOutline", config.crosshair_outline);
    config.crosshair_image_scale = std::clamp(static_cast<int>(read_int64(text, "CrosshairImageScale", config.crosshair_image_scale)), 10, 300);
    config.crosshair_image_recolor = read_bool(text, "CrosshairImageRecolor", config.crosshair_image_recolor);
    config.crosshair_image_fill = std::clamp(static_cast<int>(read_int64(text, "CrosshairImageFill", config.crosshair_image_fill)), 0, 100);
    config.overlay_ui.run_timer_x = static_cast<int>(read_int64(text, "OverlayRunTimerX", config.overlay_ui.run_timer_x));
    config.overlay_ui.run_timer_y = static_cast<int>(read_int64(text, "OverlayRunTimerY", config.overlay_ui.run_timer_y));
    config.overlay_ui.run_timer_width = static_cast<int>(read_int64(text, "OverlayRunTimerWidth", config.overlay_ui.run_timer_width));
    config.overlay_ui.run_timer_height = static_cast<int>(read_int64(text, "OverlayRunTimerHeight", config.overlay_ui.run_timer_height));

    // One-time migration to the compact overlay. Only values still sitting at
    // the pre-redesign defaults are moved; anything the user resized themselves
    // is left exactly as they set it.
    {
        auto migrate = [](int& width, int& height, int legacy_w, int legacy_h, int next_w,
                          int next_h) {
            if (width == legacy_w && height == legacy_h) {
                width = next_w;
                height = next_h;
            }
        };
        migrate(config.overlay_ui.timer_width, config.overlay_ui.timer_height, 198, 54, 118, 32);
        migrate(config.overlay_ui.raid_clears_width, config.overlay_ui.raid_clears_height, 164, 54,
                92, 28);
        migrate(config.overlay_ui.net_monitor_width, config.overlay_ui.net_monitor_height, 182, 98,
                104, 46);
        migrate(config.overlay_ui.first_input_timer_width,
                config.overlay_ui.first_input_timer_height, 198, 54, 118, 32);

        // The stacked default positions only make sense with the old heights,
        // so move those too when they are untouched.
        if (config.raid_clears_y == 48) {
            config.raid_clears_y = 46;
        }
        if (config.overlay_ui.net_monitor_y == 108) {
            config.overlay_ui.net_monitor_y = 88;
        }
        if (config.overlay_ui.first_input_timer_y == 212) {
            config.overlay_ui.first_input_timer_y = 146;
        }
    }

    config.keybinds.pve_inbound = read_keybind(text, "KeybindPveInbound", config.keybinds.pve_inbound);
    config.keybinds.pve_outbound = read_keybind(text, "KeybindPveOutbound", config.keybinds.pve_outbound);
    config.keybinds.pve_slow_outbound = read_keybind(text, "KeybindPveSlowOutbound", config.keybinds.pve_slow_outbound);
    config.keybinds.pve_slow_inbound = read_keybind(text, "KeybindPveSlowInbound", config.keybinds.pve_slow_inbound);
    config.keybinds.pvp_inbound = read_keybind(text, "KeybindPvpInbound", config.keybinds.pvp_inbound);
    config.keybinds.pvp_outbound = read_keybind(text, "KeybindPvpOutbound", config.keybinds.pvp_outbound);
    config.keybinds.api_block = read_keybind(text, "KeybindApiBlock", config.keybinds.api_block);
    config.keybinds.instance_30k = read_keybind(text, "KeybindInstance30k", config.keybinds.instance_30k);
    config.keybinds.instance_slow = read_keybind(text, "KeybindInstanceSlow", config.keybinds.instance_slow);
    config.keybinds.instance_super = read_keybind(text, "KeybindInstanceSuper", config.keybinds.instance_super);
    config.keybinds.reconnect = read_keybind(text, "KeybindReconnect", config.keybinds.reconnect);
    config.keybinds.reinject = read_keybind(text, "KeybindReinject", config.keybinds.reinject);
    config.keybinds.load_manipulation = read_keybind(text, "KeybindLoadManipulation", config.keybinds.load_manipulation);
    config.keybinds.game_pause = read_keybind(text, "KeybindGamePause", config.keybinds.game_pause);
    config.keybinds.first_input_arm = read_keybind(text, "KeybindFirstInputArm", config.keybinds.first_input_arm);
    config.keybinds.first_input_pause = read_keybind(text, "KeybindFirstInputPause", config.keybinds.first_input_pause);
    config.keybinds.first_input_reset = read_keybind(text, "KeybindFirstInputReset", config.keybinds.first_input_reset);
    config.keybinds.weasel = read_keybind(text, "KeybindWeasel", config.keybinds.weasel);
    config.keybinds.witness_buttons = read_keybind(text, "KeybindWitnessButtons", config.keybinds.witness_buttons);
    config.keybinds.shot_7500 = read_keybind(text, "KeybindShot7500", config.keybinds.shot_7500);
    config.keybinds.fps_cap = read_keybind(text, "KeybindFpsCap", config.keybinds.fps_cap);
    config.keybinds.crosshair_toggle = read_keybind(text, "KeybindCrosshairToggle", config.keybinds.crosshair_toggle);

    {
        const auto profile_count = static_cast<int>(read_int64(text, "KeybindProfileCount", 0));
        config.active_keybind_profile = static_cast<int>(read_int64(text, "ActiveKeybindProfile", -1));
        config.keybind_profiles.clear();
        for (int i = 0; i < profile_count; ++i) {
            KeybindProfile profile;
            profile.name = read_string(text, keybind_profile_key(i, "Name"), "Profile " + std::to_string(i + 1));
            for (const auto& field : kKeybindProfileFields) {
                profile.binds.*field.field = read_keybind(text, keybind_profile_key(i, field.key), {});
            }
            config.keybind_profiles.push_back(std::move(profile));
        }
        if (config.active_keybind_profile < -1 ||
            config.active_keybind_profile >= static_cast<int>(config.keybind_profiles.size())) {
            config.active_keybind_profile = -1;
        }
    }

    for (int profile_index = 0; profile_index < static_cast<int>(config.swap_profiles.size()); ++profile_index) {
        auto& profile = config.swap_profiles[profile_index];
        // Clamp on load so a pre-existing millisecond-valued config (from
        // before this field became a swap count) settles into the new
        // 1-999 range instead of carrying over a nonsensical count. Read
        // vanilla_mode first since it decides which range swap_count clamps
        // to (Vanilla stores it as a millisecond duration, up to 60000).
        profile.vanilla_mode = read_bool(text, profile_key(profile_index, "VanillaMode"), profile.vanilla_mode);
        const auto raw_swap_count = read_int64(text, profile_key(profile_index, "SwapCountUI"), profile.swap_count);
        profile.swap_count = profile.vanilla_mode
            ? std::clamp(static_cast<int>(raw_swap_count), 1, 60000)
            : std::clamp(static_cast<int>(raw_swap_count), 1, 999);
        profile.swap_delay_ms = static_cast<int>(read_int64(text, profile_key(profile_index, "DelayMs"), profile.swap_delay_ms));
        profile.pause_delay_ms = static_cast<int>(read_int64(text, profile_key(profile_index, "PauseDelayMs"), profile.pause_delay_ms));
        profile.untick_delay_ms = static_cast<int>(read_int64(text, profile_key(profile_index, "UntickDelayMs"), profile.untick_delay_ms));
        profile.dl_untick_delay_ms = static_cast<int>(read_int64(text, profile_key(profile_index, "DlUntickDelayMs"), profile.dl_untick_delay_ms));
        profile.ending_loadout = std::clamp(static_cast<int>(read_int64(text, profile_key(profile_index, "EndingLoadout"), profile.ending_loadout)), 0, 20);
        if (text.find("\"" + profile_key(profile_index, "Ul3074") + "\"") != std::string::npos) {
            profile.ul_3074 = read_bool(text, profile_key(profile_index, "Ul3074"), profile.ul_3074);
            profile.ul_27k = read_bool(text, profile_key(profile_index, "Ul27k"), profile.ul_27k);
            profile.dl_3074 = read_bool(text, profile_key(profile_index, "Dl3074"), profile.dl_3074);
            profile.dl_27k = read_bool(text, profile_key(profile_index, "Dl27k"), profile.dl_27k);
        } else {
            const bool none = read_bool(text, profile_key(profile_index, "NoPorts"), !profile.any_ports());
            apply_legacy_swap_ports(profile,
                                    read_bool(text, profile_key(profile_index, "Port3074"), true),
                                    read_bool(text, profile_key(profile_index, "Packet3074DL"), false),
                                    none);
        }
        profile.custom_order = read_bool(text, profile_key(profile_index, "CustomOrder"), profile.custom_order);
        profile.order = read_string(text, profile_key(profile_index, "Order"), profile.order);
        profile.weird_ending = read_bool(text, profile_key(profile_index, "WeirdEnding"), profile.weird_ending);
        profile.loadout_delay_ms = static_cast<int>(read_int64(text, profile_key(profile_index, "LoadoutDelayMs"), profile.loadout_delay_ms));
        profile.hover_check = read_bool(text, profile_key(profile_index, "HoverCheck"), profile.hover_check);
        profile.blink_check = read_bool(text, profile_key(profile_index, "BlinkCheck"), profile.blink_check);
        profile.per_click_delays = read_bool(text, profile_key(profile_index, "PerClickDelays"), profile.per_click_delays);
        parse_click_delays(read_string(text, profile_key(profile_index, "ClickDelays"), format_click_delays(profile)), profile);
        profile.custom_ending = read_bool(text, profile_key(profile_index, "CustomEnding"), profile.custom_ending);
        parse_ending_waits(read_string(text, profile_key(profile_index, "EndingWaits"), ""), profile);
        profile.auto_disable_buffering = read_bool(text, profile_key(profile_index, "AutoDisableBuffering"), profile.auto_disable_buffering);
        profile.close_inventory = read_bool(text, profile_key(profile_index, "CloseInventory"), profile.close_inventory);
        profile.fps_tune = read_bool(text, profile_key(profile_index, "FpsTune"), profile.fps_tune);
        profile.fps_tune_frames = static_cast<int>(read_int64(text, profile_key(profile_index, "FpsTuneFrames"), profile.fps_tune_frames));
        profile.advanced_delay = read_bool(text, profile_key(profile_index, "AdvancedDelay"), profile.advanced_delay);
        profile.swap_counter_enabled = read_bool(text, profile_key(profile_index, "SwapCounterEnabled"), profile.swap_counter_enabled);
        profile.watch_x = static_cast<int>(read_int64(text, profile_key(profile_index, "WatchX"), profile.watch_x));
        profile.watch_y = static_cast<int>(read_int64(text, profile_key(profile_index, "WatchY"), profile.watch_y));
        profile.keybind = read_keybind(text, profile_key(profile_index, "Keybind"), profile.keybind);

        for (int slot = 0; slot < 20; ++slot) {
            const auto prefix = profile_key(profile_index, "Loadout" + std::to_string(slot + 1));
            profile.loadout_enabled[slot] = read_bool(text, prefix + "Enabled", profile.loadout_enabled[slot]);
            profile.loadout_x[slot] = static_cast<int>(read_int64(text, prefix + "X", profile.loadout_x[slot]));
            profile.loadout_y[slot] = static_cast<int>(read_int64(text, prefix + "Y", profile.loadout_y[slot]));
        }
        sanitize_swap_profile(profile);
    }

    if (config.swap_profiles.size() > static_cast<std::size_t>(kShipSkipSwapProfileIndex)) {
        apply_legacy_swap_ports(config.swap_profiles[kShipSkipSwapProfileIndex], true, false, true);
    }

    // Presets: the active one's profiles are the live Swap0..4 entries read
    // above; every preset's profiles are also stored as one encoded value each.
    const auto preset_count = std::clamp(static_cast<int>(read_int64(text, "SwapPresetCount", 0)), 0, kMaxSwapPresets);
    config.active_swap_preset = static_cast<int>(read_int64(text, "ActiveSwapPreset", 0));
    for (int i = 0; i < preset_count; ++i) {
        SwapPreset preset;
        const auto prefix = "SwapPreset" + std::to_string(i);
        for (int p = 0; p < kRegularSwapProfileCount; ++p) {
            auto& profile = preset.profiles[static_cast<std::size_t>(p)];
            if (static_cast<std::size_t>(p) < config.swap_profiles.size()) {
                profile = config.swap_profiles[static_cast<std::size_t>(p)];
            }
            apply_swap_profile_base64(read_string(text, prefix + "Profile" + std::to_string(p), ""), profile);
        }
        config.swap_presets.push_back(std::move(preset));
    }
    ensure_swap_presets(config);

    return config;
}

namespace {

// Splits on anything that isn't a digit; each number is clamped to 0-99999.
std::vector<int> parse_numbers(const std::string& text) {
    std::vector<int> out;
    int value = -1;
    const auto flush = [&] {
        if (value >= 0) {
            out.push_back(value);
        }
        value = -1;
    };
    for (const char ch : text) {
        if (ch >= '0' && ch <= '9') {
            value = std::min(99999, (value < 0 ? 0 : value) * 10 + (ch - '0'));
        } else {
            flush();
        }
    }
    flush();
    return out;
}

} // namespace

std::vector<int> swap_click_order(const SwapProfile& profile) {
    std::vector<int> out;
    if (profile.custom_order) {
        for (const int loadout : parse_numbers(profile.order)) {
            if (loadout >= 1 && loadout <= 20) {
                out.push_back(loadout);
            }
        }
    } else {
        for (std::size_t i = 0; i < profile.loadout_enabled.size(); ++i) {
            if (profile.loadout_enabled[i]) {
                out.push_back(static_cast<int>(i + 1));
            }
        }
    }
    return out;
}

VanillaPlan vanilla_click_plan(const SwapProfile& profile) {
    VanillaPlan plan;
    const auto order = swap_click_order(profile);
    if (order.empty()) {
        return plan;
    }
    const int duration = std::max(1, profile.swap_count);
    const int delay = std::max(1, profile.swap_delay_ms);
    int t = 0;
    for (int k = 0; k < 10000; ++k) {
        const std::size_t position = static_cast<std::size_t>(k) % order.size();
        int wait = 0;
        if (profile.per_click_delays) {
            const int own = position < static_cast<std::size_t>(kSwapClickPositions)
                ? std::max(0, profile.click_delays[position]) : 0;
            wait = own > 0 ? own : (k == 0 ? 50 : delay);
        } else {
            wait = k == 0 ? 50 : delay;
        }
        const int due = t + wait;
        if (k > 0 && due >= duration) {
            plan.next_loadout = order[position];
            plan.next_needs_ms = due + 1;
            break;
        }
        t = due;
        plan.loadouts.push_back(order[position]);
        plan.times_ms.push_back(t);
    }
    return plan;
}

std::string format_click_delays(const SwapProfile& profile) {
    std::size_t used = profile.click_delays.size();
    while (used > 0 && profile.click_delays[used - 1] == 0) {
        --used;
    }
    std::string out;
    for (std::size_t i = 0; i < used; ++i) {
        if (i > 0) {
            out += ',';
        }
        out += std::to_string(profile.click_delays[i]);
    }
    return out;
}

void sanitize_swap_profile(SwapProfile& profile) {
    // Same ranges as the Swaps page's number fields.
    profile.swap_count = profile.vanilla_mode ? std::clamp(profile.swap_count, 1, 60000)
                                              : std::clamp(profile.swap_count, 1, 999);
    profile.swap_delay_ms = std::clamp(profile.swap_delay_ms, 1, 5000);
    profile.pause_delay_ms = std::clamp(profile.pause_delay_ms, 0, 5000);
    profile.loadout_delay_ms = std::clamp(profile.loadout_delay_ms, 0, 5000);
    profile.untick_delay_ms = std::clamp(profile.untick_delay_ms, 0, 60000);
    profile.dl_untick_delay_ms = std::clamp(profile.dl_untick_delay_ms, 0, 60000);
    profile.ending_loadout = std::clamp(profile.ending_loadout, 0, 20);
    profile.fps_tune_frames = std::clamp(profile.fps_tune_frames, 1, 5);
}

void parse_click_delays(const std::string& text, SwapProfile& profile) {
    profile.click_delays.fill(0);
    const auto values = parse_numbers(text);
    for (std::size_t i = 0; i < values.size() && i < profile.click_delays.size(); ++i) {
        profile.click_delays[i] = std::min(values[i], 5000);
    }
}

std::vector<int> ending_click_waits(const SwapProfile& profile) {
    std::vector<int> waits;
    if (profile.custom_ending) {
        const int count = std::clamp(profile.ending_click_count, 1, kMaxEndingClicks);
        for (int i = 0; i < count; ++i) {
            waits.push_back(std::clamp(profile.ending_waits[static_cast<std::size_t>(i)], 0, 5000));
        }
        return waits;
    }
    waits.assign(kDefaultEndingWaits.begin(), kDefaultEndingWaits.end());
    if (profile.per_click_delays && profile.click_delays[kSwapEndingDelayIndex] > 0) {
        waits[0] = profile.click_delays[kSwapEndingDelayIndex];
    }
    return waits;
}

std::string format_ending_waits(const SwapProfile& profile) {
    const int count = std::clamp(profile.ending_click_count, 1, kMaxEndingClicks);
    std::string out;
    for (int i = 0; i < count; ++i) {
        if (i > 0) {
            out += ',';
        }
        out += std::to_string(profile.ending_waits[static_cast<std::size_t>(i)]);
    }
    return out;
}

void parse_ending_waits(const std::string& text, SwapProfile& profile) {
    const auto values = parse_numbers(text);
    if (values.empty()) {
        return;  // keep the defaults
    }
    profile.ending_click_count = std::min(static_cast<int>(values.size()), kMaxEndingClicks);
    for (std::size_t i = 0; i < values.size() && i < profile.ending_waits.size(); ++i) {
        profile.ending_waits[i] = std::min(values[i], 5000);
    }
}

void ensure_swap_presets(Config& config) {
    if (config.swap_presets.empty()) {
        SwapPreset preset;
        for (std::size_t p = 0; p < preset.profiles.size() && p < config.swap_profiles.size(); ++p) {
            preset.profiles[p] = config.swap_profiles[p];
        }
        config.swap_presets.push_back(std::move(preset));
    }
    if (config.swap_presets.size() > static_cast<std::size_t>(kMaxSwapPresets)) {
        config.swap_presets.resize(kMaxSwapPresets);
    }
    config.active_swap_preset =
        std::clamp(config.active_swap_preset, 0, static_cast<int>(config.swap_presets.size()) - 1);
}

void activate_swap_preset(Config& config, int index) {
    ensure_swap_presets(config);
    if (index < 0 || index >= static_cast<int>(config.swap_presets.size()) ||
        config.swap_profiles.size() < static_cast<std::size_t>(kRegularSwapProfileCount)) {
        return;
    }
    auto& current = config.swap_presets[static_cast<std::size_t>(config.active_swap_preset)];
    for (std::size_t p = 0; p < current.profiles.size(); ++p) {
        current.profiles[p] = config.swap_profiles[p];
    }
    const auto& next = config.swap_presets[static_cast<std::size_t>(index)];
    for (std::size_t p = 0; p < next.profiles.size(); ++p) {
        config.swap_profiles[p] = next.profiles[p];
    }
    config.active_swap_preset = index;
}

const std::array<SwapProfile, kRegularSwapProfileCount>& preset_profiles_for_save(
    const Config& config, std::size_t index, std::array<SwapProfile, kRegularSwapProfileCount>& scratch) {
    if (static_cast<int>(index) != config.active_swap_preset ||
        config.swap_profiles.size() < static_cast<std::size_t>(kRegularSwapProfileCount)) {
        return config.swap_presets[index].profiles;
    }
    for (std::size_t p = 0; p < scratch.size(); ++p) {
        scratch[p] = config.swap_profiles[p];
    }
    return scratch;
}

void Config::save(const std::filesystem::path& path) const {
    // Never truncated in place: a crash mid-save keeps the previous file.
    system::write_file_atomically(path, serialize());
}

std::string Config::serialize() const {
    std::ostringstream output;
    output << "{\n";
    output << "  \"Modules\": {\n";
    output << "    \"BungieId\": \"" << json_escape(bungie_id) << "\",\n";
    output << "    \"ShowRaidClears\": " << (show_raid_clears ? "true" : "false") << ",\n";
    output << "    \"ShowDungeonClears\": " << (show_dungeon_clears ? "true" : "false") << ",\n";
    output << "    \"BungieClearNotifications\": " << (bungie_clear_notifications ? "true" : "false") << ",\n";
    output << "    \"InterceptionActive\": " << (interception_active ? "true" : "false") << ",\n";
    output << "    \"AltTabSuppressKeybinds\": " << (app.alt_tab_suppress_keybinds ? "true" : "false") << ",\n";
    output << "    \"ControllerBindsEnabled\": " << (controller_binds_enabled ? "true" : "false") << ",\n";
    output << "    \"PacketLogEnabled\": " << (packet_log_enabled ? "true" : "false") << ",\n";
    for (const auto& field : kPadBindFields) {
        output << "    \"PadBind" << field.key << "\": " << (pad_binds.*field.field) << ",\n";
    }
    output << "    \"PveBuffer\": " << (pve.buffer ? "true" : "false") << ",\n";
    output << "    \"PveAutoResync\": " << (pve.auto_resync ? "true" : "false") << ",\n";
    output << "    \"PvpBuffer\": " << (pvp.buffer ? "true" : "false") << ",\n";
    output << "    \"PvpAutoResync\": " << (pvp.auto_resync ? "true" : "false") << ",\n";
    output << "    \"InstanceBuffer\": " << (instance.buffer ? "true" : "false") << ",\n";
    output << "    \"InstanceLongAutoResync\": " << (instance_long_auto_resync ? "true" : "false") << ",\n";
    output << "    \"InstanceSlowAutoResync\": " << (instance_slow_auto_resync ? "true" : "false") << ",\n";
    output << "    \"LoadManipulationAuto\": " << (load_manipulation_auto ? "true" : "false") << ",\n";
    output << "    \"LoadManipulationDurationMs\": " << load_manipulation_duration_ms << ",\n";
    output << "    \"ShipSkipEnabled\": " << (ship_skip_enabled ? "true" : "false") << ",\n";
    output << "    \"ShipSkipVisual\": " << (ship_skip_visual ? "true" : "false") << ",\n";
    output << "    \"ShipSkipSearchMs\": " << ship_skip_search_ms << ",\n";
    output << "    \"ShipSkipForceFocus\": " << (ship_skip_force_focus ? "true" : "false") << ",\n";
    output << "    \"WitnessUse7500\": " << (witness_use_7500 ? "true" : "false") << ",\n";
    output << "    \"Witness7500Ms\": " << witness_7500_ms << ",\n";
    output << "    \"WitnessUlLeadMs\": " << witness_ul_lead_ms << ",\n";
    output << "    \"WitnessClick1Ms\": " << witness_click1_ms << ",\n";
    output << "    \"WitnessClick2Ms\": " << witness_click2_ms << ",\n";
    output << "    \"WitnessClick3Ms\": " << witness_click3_ms << ",\n";
    output << "    \"Shot7500UntickMs\": " << shot_7500_untick_ms << ",\n";
    output << "    \"Shot7500HoldMs\": " << shot_7500_hold_ms << ",\n";
    output << "    \"ReinjectDurationMs\": " << reinject_duration_ms << ",\n";
    output << "    \"ReinjectPorts\": " << reinject_ports << ",\n";
    output << "    \"DoublePressMs\": " << double_press_ms << ",\n";
    {
        std::string list;
        for (const auto& name : double_press_binds) {
            list += (list.empty() ? "" : ",") + name;
        }
        output << "    \"DoublePressBinds\": \"" << json_escape(list) << "\",\n";
    }
    output << "    \"FpsCap\": " << fps_cap << ",\n";
    output << "    \"FpsCapGameFps\": " << fps_cap_game_fps << ",\n";
    output << "    \"FpsCapAuto\": " << (fps_cap_auto ? "true" : "false") << ",\n";
    output << "    \"ApiAutoDisableMs\": " << api_auto_disable_ms << ",\n";
    output << "    \"InstanceAutoDisableMs\": " << instance_auto_disable_ms << ",\n";
    output << "    \"InstanceSlowAutoDisableMs\": " << instance_slow_auto_disable_ms << ",\n";
    output << "    \"InstanceSuperAutoDisableMs\": " << instance_super_auto_disable_ms << ",\n";
    output << "    \"InstanceSuperStallMs\": " << instance_super_stall_ms << ",\n";
    output << "    \"FirstInputTimerEnabled\": " << (first_input_timer_enabled ? "true" : "false") << ",\n";
    output << "    \"RunTimerEnabled\": " << (run_timer_enabled ? "true" : "false") << ",\n";
    output << "    \"CrosshairEnabled\": " << (crosshair_enabled ? "true" : "false") << ",\n";
    output << "    \"CrosshairHideInMenus\": " << (crosshair_hide_in_menus ? "true" : "false") << ",\n";
    output << "    \"CrosshairStyle\": " << crosshair_style << ",\n";
    output << "    \"CrosshairRgb\": " << crosshair_rgb << ",\n";
    output << "    \"CrosshairSize\": " << crosshair_size << ",\n";
    output << "    \"CrosshairThickness\": " << crosshair_thickness << ",\n";
    output << "    \"CrosshairGap\": " << crosshair_gap << ",\n";
    output << "    \"CrosshairOpacity\": " << crosshair_opacity << ",\n";
    output << "    \"CrosshairOutline\": " << (crosshair_outline ? "true" : "false") << ",\n";
    output << "    \"CrosshairImageScale\": " << crosshair_image_scale << ",\n";
    output << "    \"CrosshairImageRecolor\": " << (crosshair_image_recolor ? "true" : "false") << ",\n";
    output << "    \"CrosshairImageFill\": " << crosshair_image_fill << ",\n";
    output << "    \"RaidClearsX\": " << raid_clears_x << ",\n";
    output << "    \"RaidClearsY\": " << raid_clears_y << ",\n";
    output << "    \"OverlayShowAppIcon\": " << (overlay_ui.show_app_icon ? "true" : "false") << ",\n";
    output << "    \"OverlayShowTimer\": " << (overlay_ui.show_timer ? "true" : "false") << ",\n";
    output << "    \"OverlayShowModules\": " << (overlay_ui.show_modules ? "true" : "false") << ",\n";
    output << "    \"OverlayShowModuleIcons\": " << (overlay_ui.show_module_icons ? "true" : "false") << ",\n";
    output << "    \"OverlayShowBadgeDirections\": " << (overlay_ui.show_badge_directions ? "true" : "false") << ",\n";
    output << "    \"OverlayShowBadgeSeconds\": " << (overlay_ui.show_badge_seconds ? "true" : "false") << ",\n";
    output << "    \"OverlayAccentRgb\": " << overlay_ui.accent_rgb << ",\n";
    output << "    \"OverlayIconMode\": " << overlay_ui.icon_mode << ",\n";
    output << "    \"OverlayModuleStyle\": " << overlay_ui.module_style << ",\n";
    output << "    \"OverlayModuleBadgeScale\": " << overlay_ui.module_badge_scale << ",\n";
    output << "    \"OverlayAppIconScale\": " << overlay_ui.app_icon_scale << ",\n";
    output << "    \"OverlayPanelOpacity\": " << overlay_ui.panel_opacity << ",\n";
    output << "    \"OverlayTimerX\": " << overlay_ui.timer_x << ",\n";
    output << "    \"OverlayTimerY\": " << overlay_ui.timer_y << ",\n";
    output << "    \"OverlayTimerWidth\": " << overlay_ui.timer_width << ",\n";
    output << "    \"OverlayTimerHeight\": " << overlay_ui.timer_height << ",\n";
    output << "    \"OverlayRaidClearsWidth\": " << overlay_ui.raid_clears_width << ",\n";
    output << "    \"OverlayRaidClearsHeight\": " << overlay_ui.raid_clears_height << ",\n";
    output << "    \"OverlayRegionX\": " << overlay_ui.region_x << ",\n";
    output << "    \"OverlayRegionY\": " << overlay_ui.region_y << ",\n";
    output << "    \"OverlayRegionWidth\": " << overlay_ui.region_width << ",\n";
    output << "    \"OverlayRegionHeight\": " << overlay_ui.region_height << ",\n";
    output << "    \"OverlayShowNetMonitor\": " << (overlay_ui.show_net_monitor ? "true" : "false") << ",\n";
    output << "    \"OverlayNetMonitorX\": " << overlay_ui.net_monitor_x << ",\n";
    output << "    \"OverlayNetMonitorY\": " << overlay_ui.net_monitor_y << ",\n";
    output << "    \"OverlayNetMonitorWidth\": " << overlay_ui.net_monitor_width << ",\n";
    output << "    \"OverlayNetMonitorHeight\": " << overlay_ui.net_monitor_height << ",\n";
    output << "    \"OverlayShowFirstInputTimer\": " << (overlay_ui.show_first_input_timer ? "true" : "false") << ",\n";
    output << "    \"OverlayFirstInputTimerX\": " << overlay_ui.first_input_timer_x << ",\n";
    output << "    \"OverlayFirstInputTimerY\": " << overlay_ui.first_input_timer_y << ",\n";
    output << "    \"OverlayFirstInputTimerWidth\": " << overlay_ui.first_input_timer_width << ",\n";
    output << "    \"OverlayFirstInputTimerHeight\": " << overlay_ui.first_input_timer_height << ",\n";
    output << "    \"OverlayShowKeyDisplay\": " << (overlay_ui.show_key_display ? "true" : "false") << ",\n";
    output << "    \"OverlayKeyDisplayVisibility\": " << overlay_ui.key_display_visibility << ",\n";
    output << "    \"OverlayKeyDisplayX\": " << overlay_ui.key_display_x << ",\n";
    output << "    \"OverlayKeyDisplayY\": " << overlay_ui.key_display_y << ",\n";
    output << "    \"OverlayKeyDisplayScale\": " << overlay_ui.key_display_scale << ",\n";
    output << "    \"OverlayKeyDisplayVisibleMask\": " << overlay_ui.key_display_visible_mask << ",\n";
    output << "    \"OverlayShowRunTimer\": " << (overlay_ui.show_run_timer ? "true" : "false") << ",\n";
    output << "    \"OverlayRunTimerX\": " << overlay_ui.run_timer_x << ",\n";
    output << "    \"OverlayRunTimerY\": " << overlay_ui.run_timer_y << ",\n";
    output << "    \"OverlayRunTimerWidth\": " << overlay_ui.run_timer_width << ",\n";
    output << "    \"OverlayRunTimerHeight\": " << overlay_ui.run_timer_height << ",\n";
    write_keybind_entries(output, "KeybindPveInbound", keybinds.pve_inbound, true);
    write_keybind_entries(output, "KeybindPveOutbound", keybinds.pve_outbound, true);
    write_keybind_entries(output, "KeybindPveSlowOutbound", keybinds.pve_slow_outbound, true);
    write_keybind_entries(output, "KeybindPveSlowInbound", keybinds.pve_slow_inbound, true);
    write_keybind_entries(output, "KeybindPvpInbound", keybinds.pvp_inbound, true);
    write_keybind_entries(output, "KeybindPvpOutbound", keybinds.pvp_outbound, true);
    write_keybind_entries(output, "KeybindApiBlock", keybinds.api_block, true);
    write_keybind_entries(output, "KeybindInstance30k", keybinds.instance_30k, true);
    write_keybind_entries(output, "KeybindInstanceSlow", keybinds.instance_slow, true);
    write_keybind_entries(output, "KeybindInstanceSuper", keybinds.instance_super, true);
    write_keybind_entries(output, "KeybindReconnect", keybinds.reconnect, true);
    write_keybind_entries(output, "KeybindReinject", keybinds.reinject, true);
    write_keybind_entries(output, "KeybindLoadManipulation", keybinds.load_manipulation, true);
    write_keybind_entries(output, "KeybindGamePause", keybinds.game_pause, true);
    write_keybind_entries(output, "KeybindFirstInputArm", keybinds.first_input_arm, true);
    write_keybind_entries(output, "KeybindFirstInputPause", keybinds.first_input_pause, true);
    write_keybind_entries(output, "KeybindFirstInputReset", keybinds.first_input_reset, true);
    write_keybind_entries(output, "KeybindWeasel", keybinds.weasel, true);
    write_keybind_entries(output, "KeybindWitnessButtons", keybinds.witness_buttons, true);
    write_keybind_entries(output, "KeybindShot7500", keybinds.shot_7500, true);
    write_keybind_entries(output, "KeybindFpsCap", keybinds.fps_cap, true);
    write_keybind_entries(output, "KeybindCrosshairToggle", keybinds.crosshair_toggle, true);
    output << "    \"KeybindProfileCount\": " << keybind_profiles.size() << ",\n";
    output << "    \"ActiveKeybindProfile\": " << active_keybind_profile;
    for (std::size_t i = 0; i < keybind_profiles.size(); ++i) {
        const auto& profile = keybind_profiles[i];
        output << ",\n";
        output << "    \"KeybindProfile" << i << "Name\": \"" << json_escape(profile.name) << "\"";
        for (const auto& field : kKeybindProfileFields) {
            output << ",\n";
            write_keybind_entries(output, "KeybindProfile" + std::to_string(i) + field.key,
                                  profile.binds.*field.field, false);
        }
    }

    for (std::size_t i = 0; i < swap_profiles.size(); ++i) {
        const auto& profile = swap_profiles[i];
        output << ",\n";
        write_keybind_entries(output, "Swap" + std::to_string(i) + "Keybind", profile.keybind, true);
        output << "    \"Swap" << i << "SwapCountUI\": " << profile.swap_count << ",\n";
        output << "    \"Swap" << i << "DelayMs\": " << profile.swap_delay_ms << ",\n";
        output << "    \"Swap" << i << "PauseDelayMs\": " << profile.pause_delay_ms << ",\n";
        output << "    \"Swap" << i << "UntickDelayMs\": " << profile.untick_delay_ms << ",\n";
        output << "    \"Swap" << i << "EndingLoadout\": " << profile.ending_loadout << ",\n";
        output << "    \"Swap" << i << "DlUntickDelayMs\": " << profile.dl_untick_delay_ms << ",\n";
        // Legacy exclusive port selection, derived, for older builds.
        output << "    \"Swap" << i << "Port3074\": " << ((profile.ul_3074 || !profile.ul_27k) ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "NoPorts\": " << (!profile.any_ports() ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "Packet3074DL\": " << ((profile.dl_3074 || profile.dl_27k) ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "Ul3074\": " << (profile.ul_3074 ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "Ul27k\": " << (profile.ul_27k ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "Dl3074\": " << (profile.dl_3074 ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "Dl27k\": " << (profile.dl_27k ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "CustomOrder\": " << (profile.custom_order ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "Order\": \"" << json_escape(profile.order) << "\",\n";
        output << "    \"Swap" << i << "WeirdEnding\": " << (profile.weird_ending ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "LoadoutDelayMs\": " << profile.loadout_delay_ms << ",\n";
        output << "    \"Swap" << i << "HoverCheck\": " << (profile.hover_check ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "BlinkCheck\": " << (profile.blink_check ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "PerClickDelays\": " << (profile.per_click_delays ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "ClickDelays\": \"" << format_click_delays(profile) << "\",\n";
        output << "    \"Swap" << i << "CustomEnding\": " << (profile.custom_ending ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "EndingWaits\": \"" << format_ending_waits(profile) << "\",\n";
        output << "    \"Swap" << i << "AutoDisableBuffering\": " << (profile.auto_disable_buffering ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "CloseInventory\": " << (profile.close_inventory ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "FpsTune\": " << (profile.fps_tune ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "FpsTuneFrames\": " << profile.fps_tune_frames << ",\n";
        output << "    \"Swap" << i << "VanillaMode\": " << (profile.vanilla_mode ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "AdvancedDelay\": " << (profile.advanced_delay ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "SwapCounterEnabled\": " << (profile.swap_counter_enabled ? "true" : "false") << ",\n";
        output << "    \"Swap" << i << "WatchX\": " << profile.watch_x << ",\n";
        output << "    \"Swap" << i << "WatchY\": " << profile.watch_y;
        for (std::size_t slot = 0; slot < profile.loadout_enabled.size(); ++slot) {
            output << ",\n";
            output << "    \"Swap" << i << "Loadout" << (slot + 1) << "Enabled\": " << (profile.loadout_enabled[slot] ? "true" : "false") << ",\n";
            output << "    \"Swap" << i << "Loadout" << (slot + 1) << "X\": " << profile.loadout_x[slot] << ",\n";
            output << "    \"Swap" << i << "Loadout" << (slot + 1) << "Y\": " << profile.loadout_y[slot];
        }
    }

    output << ",\n";
    output << "    \"SwapPresetCount\": " << swap_presets.size() << ",\n";
    output << "    \"ActiveSwapPreset\": " << active_swap_preset;
    std::array<SwapProfile, kRegularSwapProfileCount> preset_scratch{};
    for (std::size_t i = 0; i < swap_presets.size(); ++i) {
        const auto prefix = "SwapPreset" + std::to_string(i);
        const auto& profiles = preset_profiles_for_save(*this, i, preset_scratch);
        for (std::size_t p = 0; p < profiles.size(); ++p) {
            output << ",\n";
            output << "    \"" << prefix << "Profile" << p << "\": \"" << encode_swap_profile_base64(profiles[p]) << "\"";
        }
    }
    output << "\n";
    output << "  },\n";
    output << "  \"SwapProfiles\": [\n";
    for (std::size_t i = 0; i < swap_profiles.size(); ++i) {
        const auto& profile = swap_profiles[i];
        output << "    { \"Name\": \"" << profile.name << "\", \"SwapCount\": " << profile.swap_count
               << ", \"SwapDelay\": " << profile.swap_delay_ms
               << ", \"PauseDelay\": " << profile.pause_delay_ms
               << ", \"UntickDelay\": " << profile.untick_delay_ms
               << ", \"EndingLoadout\": " << profile.ending_loadout
               << ", \"Ul3074\": " << (profile.ul_3074 ? "true" : "false")
               << ", \"Ul27k\": " << (profile.ul_27k ? "true" : "false")
               << ", \"Dl3074\": " << (profile.dl_3074 ? "true" : "false")
               << ", \"Dl27k\": " << (profile.dl_27k ? "true" : "false")
               << ", \"AutoDisableBuffering\": " << (profile.auto_disable_buffering ? "true" : "false")
               << ", \"CloseInventory\": " << (profile.close_inventory ? "true" : "false")
               << ", \"VanillaMode\": " << (profile.vanilla_mode ? "true" : "false")
               << ", \"AdvancedDelay\": " << (profile.advanced_delay ? "true" : "false")
               << ", \"SwapCounterEnabled\": " << (profile.swap_counter_enabled ? "true" : "false")
               << ", \"WatchX\": " << profile.watch_x
               << ", \"WatchY\": " << profile.watch_y << " }";
        if (i + 1 < swap_profiles.size()) {
            output << ",";
        }
        output << "\n";
    }
    output << "  ]\n";
    output << "}\n";
    return output.str();
}

} // namespace vermillion::config
