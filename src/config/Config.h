#pragma once

#include "core/Types.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace vermillion::config {

// Bumped (on the UI thread) whenever the swap profiles are saved, so code that
// keeps its own copy of them for another thread knows to refresh it.
inline std::atomic<unsigned> g_swap_profiles_revision{0};
inline void note_swap_profiles_changed() {
    g_swap_profiles_revision.fetch_add(1, std::memory_order_relaxed);
}

inline constexpr core::KeyCode kLoadoutInventoryKey = core::KeyCode::F1;
inline constexpr core::KeyCode kLoadoutOpenKey = core::KeyCode::Left;
inline constexpr int kRegularSwapProfileCount = 5;
inline constexpr int kShipSkipSwapProfileIndex = 5;
// Per-loadout delays: one per click position in the order (1-20), then one
// for the ending loadout.
inline constexpr int kSwapClickPositions = 20;
inline constexpr int kSwapEndingDelayIndex = kSwapClickPositions;
// Ending loadout clicks: up to this many, each with its own wait.
inline constexpr int kMaxEndingClicks = 20;
// The built-in ending: 8 clicks, waiting this long before each.
inline constexpr std::array<int, 8> kDefaultEndingWaits = {200, 50, 50, 10, 10, 10, 10, 10};
inline constexpr int kSwapProfileCount = 6;

struct SwapProfile {
    std::string name = "Swap 1";
    std::vector<core::KeyCode> keybind;
    // K3 mode: target number of pixel-confirmed swaps to perform (watch_x/
    // watch_y is polled for color changes during the click cycle); the cycle
    // also bails out after swap_count * 500ms regardless, as a safety
    // timeout. Vanilla mode: this same value is instead read directly as the
    // blind click-cycle duration in milliseconds (see vanilla_mode below).
    int swap_count = 20;
    int swap_delay_ms = 25;
    int pause_delay_ms = 100;
    // Hold time after the sequence before the upload (UL) ports are released.
    int untick_delay_ms = 500;
    // Extra hold time for the download (DL) ports after the UL ports are
    // released (reference UntickDelay3074DL).
    int dl_untick_delay_ms = 0;
    // 0 = no ending loadout.
    int ending_loadout = 1;
    std::array<bool, 20> loadout_enabled{};
    std::array<int, 20> loadout_x{};
    std::array<int, 20> loadout_y{};
    // Ports held for the duration of the sequence, in any combination. These
    // replace the old exclusive 3074/27K/None cycle (Port3074/NoPorts/
    // Packet3074DL), which is still read once to migrate older configs.
    bool ul_3074 = true;
    bool ul_27k = false;
    bool dl_3074 = false;
    bool dl_27k = false;
    bool auto_disable_buffering = false;
    bool close_inventory = false;
    // Custom click order: loadout numbers separated by commas/spaces, repeats
    // allowed (e.g. "3,1,2,1"). Only used when custom_order is on; otherwise
    // the enabled loadouts are cycled in slot order.
    bool custom_order = false;
    std::string order;
    // K3 mode only: stop clicking the ending loadout during the last cycles so
    // the dedicated ending clicks land on a fresh swap.
    bool weird_ending = true;
    int loadout_delay_ms = 150;
    // Pixel click checks around each loadout slot. hover_check waits for the
    // slot border to light up before clicking; blink_check re-clicks a slot
    // until it flashes. Both are capped so a missed detection only costs time.
    bool hover_check = false;
    bool blink_check = false;
    // Per-loadout delays (Timing > Click confirms): when on, the cursor sits on
    // each loadout for its own time before clicking it. Entries go by position
    // in the click order, not loadout number: with order 19,16,15 the first
    // entry is for 19. The last entry is the ending loadout (replaces the
    // 200 ms wait before its clicks). 0 = use Click delay (ending: 200 ms).
    // This takes over click timing, so Advanced delay is skipped while on.
    bool per_click_delays = false;
    // Click delay tuner (Timing > Click delay tuner): while on, each vanilla
    // swap traces Destiny's frames and measures how long every click takes
    // to register (until fps_tune_frames frames after it are presented), and
    // the Timing page suggests a Click delay / per-loadout delays from that.
    bool fps_tune = false;
    int fps_tune_frames = 2;
    std::array<int, kSwapClickPositions + 1> click_delays{};
    // Custom ending (Timing > Ending clicks): when on, the ending loadout is
    // clicked ending_click_count times, waiting ending_waits[i] ms before
    // click i (the first wait starts once the cursor is on the slot). Off =
    // the built-in 8 clicks (kDefaultEndingWaits).
    bool custom_ending = false;
    int ending_click_count = static_cast<int>(kDefaultEndingWaits.size());
    std::array<int, kMaxEndingClicks> ending_waits = [] {
        std::array<int, kMaxEndingClicks> waits{};
        for (std::size_t i = 0; i < waits.size(); ++i) {
            waits[i] = i < kDefaultEndingWaits.size() ? kDefaultEndingWaits[i] : 10;
        }
        return waits;
    }();
    // Selects the swap engine. false (K3): the pixel-confirmed, swap-count
    // driven engine, with Advanced Loadout Delay and the Swap Counter HUD
    // available. true (Vanilla): the original blind click cycle — clicks
    // through the enabled loadouts on a fixed timer (swap_count read as
    // milliseconds) with no pixel watching, no counter, and no advanced
    // delay. Menu-opening navigation (pixel-detected wait, pause delay, 5x
    // key) is shared by both modes.
    bool vanilla_mode = false;
    // K3 mode only: when true, each loadout click waits for watch_x/watch_y
    // to visibly change (capped at 50ms) instead of a fixed delay before
    // clicking.
    bool advanced_delay = true;
    // K3 mode only: when true, the overlay shows a live "current/target,
    // elapsed" readout while this profile's swap sequence is running.
    bool swap_counter_enabled = true;
    // User-captured pixel watched for color changes to confirm/count swaps,
    // captured the same way as loadout_x/loadout_y (hover + F2).
    int watch_x = 0;
    int watch_y = 0;

    [[nodiscard]] bool any_ports() const { return ul_3074 || ul_27k || dl_3074 || dl_27k; }
};

// Maps the pre-preset port selection (one of 3074/27K/None, plus a DL switch
// that applied to whichever port was picked) onto the independent port flags.
inline void apply_legacy_swap_ports(SwapProfile& profile, bool port_3074, bool dl, bool none) {
    profile.ul_3074 = !none && port_3074;
    profile.ul_27k = !none && !port_3074;
    profile.dl_3074 = !none && port_3074 && dl;
    profile.dl_27k = !none && !port_3074 && dl;
}

inline constexpr int kMaxSwapPresets = 6;

// One page of the five regular swap profiles, switched with the ‹ › buttons in
// the Swaps window. Only the active page's profiles are live (they sit in
// Config::swap_profiles[0..4] and are the only ones whose binds fire); the
// others are stored here until switched to. The Skip profile is shared by
// every page.
struct SwapPreset {
    std::array<SwapProfile, kRegularSwapProfileCount> profiles{};
};

struct PveSettings {
    bool buffer = true;
    bool auto_resync = true;
};

struct PvpSettings {
    bool buffer = true;
    bool auto_resync = true;
};

struct InstanceSettings {
    bool buffer = true;
};

struct AppSettings {
    bool alt_tab_suppress_keybinds = true;
};

struct OverlayUiSettings {
    bool show_app_icon = true;
    bool show_timer = true;
    bool show_modules = true;
    bool show_module_icons = true;  // false = port-number labels instead of icons
    bool show_badge_directions = true;
    bool show_badge_seconds = true;
    std::uint32_t accent_rgb = 0x4CA6FF;
    int icon_mode = 1;
    // Module badge look: 0 = legacy pill badges, 1 = icon bar (one strip of
    // icon chips with per-module timers).
    int module_style = 0;
    int module_badge_scale = 100;  // module badge size, percent (50..200)
    int app_icon_scale = 100;      // app-icon badge size, percent (50..200)
    int panel_opacity = 100;       // overlay box opacity, percent (0 = no box)
    // Compact overlay: labels are dropped and the value carries itself, so the
    // widgets sit at roughly half their previous footprint. Configs saved
    // before the redesign keep whatever sizes the user already had.
    int timer_x = 6;
    int timer_y = 8;
    int timer_width = 118;
    int timer_height = 32;
    int raid_clears_width = 92;
    int raid_clears_height = 28;
    int region_x = 0;
    int region_y = 520;
    int region_width = 140;
    int region_height = 360;
    bool show_net_monitor = false;
    int net_monitor_x = 6;
    int net_monitor_y = 88;
    int net_monitor_width = 104;
    int net_monitor_height = 46;
    // Second overlay timer: armed via a keybind, started by the user's first
    // input afterward. Same move/resize/show customization as the other widgets.
    bool show_first_input_timer = false;
    int first_input_timer_x = 6;
    int first_input_timer_y = 146;
    int first_input_timer_width = 118;
    int first_input_timer_height = 32;
    // NohBoard-style keycap cluster, drawn in its own layered window so its
    // capture visibility is independent of the rest of the overlay.
    bool show_key_display = false;
    // 0 = on screen and capturable, 1 = on screen but excluded from capture,
    // 2 = parked off-screen for a window-capture source only.
    int key_display_visibility = 0;
    int key_display_x = 40;
    int key_display_y = 40;
    int key_display_scale = 100;  // keycap size, percent (50..200)
    // Bitmask over KeyDisplay.cpp's kKeys array (bit i = the i-th key). Default
    // is a concrete 13-bit constant, not all-ones -- an all-ones 64-bit value
    // doesn't round-trip through the JSON long-long reader. Keep in sync with
    // kKeyCount in KeyDisplay.cpp if the key set ever changes.
    std::uint64_t key_display_visible_mask = 0x1FFFull;  // all 13 currently-defined keys
    // Automatic run timer: starts on activity entry, splits on each new load,
    // and compares against the stored best for that activity.
    bool show_run_timer = false;
    int run_timer_x = 6;
    int run_timer_y = 196;
    int run_timer_width = 168;
    int run_timer_height = 52;
};

struct KeybindSettings {
    std::vector<core::KeyCode> pve_inbound{core::KeyCode::F6};
    std::vector<core::KeyCode> pve_outbound{core::KeyCode::F7};
    std::vector<core::KeyCode> pve_slow_outbound{};
    std::vector<core::KeyCode> pve_slow_inbound{};  // 3074 DL Slow
    std::vector<core::KeyCode> pvp_inbound{core::KeyCode::F8};
    std::vector<core::KeyCode> pvp_outbound{core::KeyCode::F9};
    std::vector<core::KeyCode> api_block{core::KeyCode::F10};
    std::vector<core::KeyCode> instance_30k{core::KeyCode::F11};
    std::vector<core::KeyCode> instance_slow{};
    std::vector<core::KeyCode> instance_super{};
    std::vector<core::KeyCode> reconnect{core::KeyCode::F12};
    std::vector<core::KeyCode> reinject{};  // pulse: reinject buffered 3074 packets
    std::vector<core::KeyCode> load_manipulation{core::KeyCode::F5};
    std::vector<core::KeyCode> game_pause{core::KeyCode::Pause};
    // Arms the overlay first-input timer; the next user input starts it counting.
    std::vector<core::KeyCode> first_input_arm{};
    std::vector<core::KeyCode> first_input_pause{};  // pause / resume the running clock
    std::vector<core::KeyCode> first_input_reset{};  // stop and zero the clock
    // Weasel: pulse that forces a new 7500 connection.
    std::vector<core::KeyCode> weasel{};
    // Runs the Witness Buttons sequence once (press again to cancel it).
    std::vector<core::KeyCode> witness_buttons{};
    // 7500 Shot: with 7500 ticked, shoots, then unticks 7500 while the click is held.
    std::vector<core::KeyCode> shot_7500{};
    // FPS Cap: ticks / unticks the live FPS cap for Destiny.
    std::vector<core::KeyCode> fps_cap{};
    // Flips Config::crosshair_enabled.
    std::vector<core::KeyCode> crosshair_toggle{};
};

// Controller binds, one per bindable action (same names as KeybindSettings).
// Each value is a button mask: the XInput button bits (pad::Button), plus
// pad::kLeftTrigger / pad::kRightTrigger for the triggers. 0 = unbound. A bind
// fires when every button in its mask is held at once.
struct PadBindSettings {
    std::uint32_t pve_inbound = 0;
    std::uint32_t pve_outbound = 0;
    std::uint32_t pve_slow_outbound = 0;
    std::uint32_t pve_slow_inbound = 0;
    std::uint32_t reinject = 0;
    std::uint32_t pvp_inbound = 0;
    std::uint32_t pvp_outbound = 0;
    std::uint32_t api_block = 0;
    std::uint32_t weasel = 0;
    std::uint32_t instance_30k = 0;
    std::uint32_t instance_slow = 0;
    std::uint32_t instance_super = 0;
    std::uint32_t reconnect = 0;
    std::uint32_t load_manipulation = 0;
    std::uint32_t witness_buttons = 0;
    std::uint32_t shot_7500 = 0;
    std::uint32_t fps_cap = 0;
    std::uint32_t game_pause = 0;
    std::uint32_t first_input_arm = 0;
    std::uint32_t first_input_pause = 0;
    std::uint32_t first_input_reset = 0;
    std::uint32_t crosshair_toggle = 0;
};

// A named, saved snapshot of KeybindSettings. Lets a user keep several bind
// layouts around and switch the active one from the Keybinds window instead
// of re-binding everything by hand.
struct KeybindProfile {
    std::string name = "Profile 1";
    KeybindSettings binds;
};

// The cfg name of a bind ("Reinject", "PveInbound", ...), or nullptr.
const char* keybind_name(std::vector<core::KeyCode> KeybindSettings::* field);

// Reinject port bits (Config::reinject_ports).
constexpr int kReinject3074 = 1;
constexpr int kReinject27k = 2;
constexpr int kReinject30k = 4;
constexpr int kReinject7500 = 8;

struct Config {
    std::string bungie_id;
    bool show_raid_clears = false;
    bool show_dungeon_clears = false;
    bool bungie_clear_notifications = true;
    // Master switch for port ticking. When false the app still runs (overlay,
    // timers, crosshair) but module binds are ignored and all ports are forced
    // off.
    bool interception_active = true;
    AppSettings app;
    PveSettings pve;
    PvpSettings pvp;
    InstanceSettings instance;
    OverlayUiSettings overlay_ui;
    KeybindSettings keybinds;
    // Saved keybind layouts (see KeybindProfile). active_keybind_profile indexes
    // into keybind_profiles; -1 means the live `keybinds` above isn't tied to
    // any saved profile.
    std::vector<KeybindProfile> keybind_profiles;
    int active_keybind_profile = -1;
    // Controller binds (Binds page). They only fire while this is on.
    bool controller_binds_enabled = false;
    PadBindSettings pad_binds;
    // Local packet log (Settings > Packet log): writes every blocked packet to
    // PacketLogs/packets-<date>.csv next to the app.
    bool packet_log_enabled = false;
    bool instance_long_auto_resync = false;
    // "30k Slow" module: when true, control/keepalive packets (lengths 73/53/52)
    // bypass the delay so the instance can re-sync instead of fully stalling.
    bool instance_slow_auto_resync = true;
    bool load_manipulation_auto = false;
    int load_manipulation_duration_ms = 3000;
    bool ship_skip_enabled = false;
    // Dialogue skip trigger: false = the network marker packet, true = the
    // screen fading to black after the load starts.
    bool ship_skip_visual = false;
    // How long after a load starts the trigger is looked for.
    int ship_skip_search_ms = 20000;
    // Bring Destiny to the front when the skip fires (or, for the visual
    // trigger, when the search starts) instead of skipping while tabbed out.
    bool ship_skip_force_focus = false;
    // Witness Buttons (one press): tick 7500, click, Escape, tick 3074 UL; after
    // witness_7500_ms untick 7500; then three left clicks, each after its own
    // wait (counted from the step before); then untick 3074 UL.
    // Off: skip 7500 (tick 3074 UL, Escape, the clicks, untick 3074 UL).
    bool witness_use_7500 = true;
    // With 7500: 7500 unticks witness_7500_ms after Escape; 3074 UL ticks
    // witness_ul_lead_ms before that (right after Escape if lead >= hold).
    int witness_7500_ms = 1000;
    int witness_ul_lead_ms = 1000;
    int witness_click1_ms = 600;
    int witness_click2_ms = 600;
    int witness_click3_ms = 600;
    // 7500 Shot, both counted from the left button going down: untick 7500
    // after shot_7500_untick_ms, release the button after shot_7500_hold_ms.
    // (The old Shot7500DelayMs key meant something else and is ignored.)
    int shot_7500_untick_ms = 7;
    int shot_7500_hold_ms = 252;
    // FPS Cap: the cap (1-1000 FPS) while it's ticked, and the FPS Destiny
    // gets uncapped (how long it runs each cap period: one of its frames).
    // Double press: binds (by their cfg name, e.g. "Reinject") that only fire
    // when pressed twice within double_press_ms. Keyboard and controller.
    std::vector<std::string> double_press_binds{};
    int double_press_ms = 300;
    [[nodiscard]] bool is_double_press(const char* bind) const;
    void set_double_press(const char* bind, bool on);

    // Reinject: keep releasing held packets for this long (0-2000 ms; 0 = once).
    int reinject_duration_ms = 0;
    // Reinject: which ports it releases (bits: 1 = 3074, 2 = 27K, 4 = 30K,
    // 8 = 7500). Default 3074 only.
    int reinject_ports = 1;
    int fps_cap = 30;
    int fps_cap_game_fps = 144;
    // Measure Destiny's FPS and tune the run time to hold the cap exactly.
    bool fps_cap_auto = true;
    // Auto-disable timers: the module turns itself off after this long unless
    // unticked first. 0 = off.
    int api_auto_disable_ms = 0;
    int instance_auto_disable_ms = 0;
    int instance_slow_auto_disable_ms = 0;
    int instance_super_auto_disable_ms = 0;
    // Super 30k: how long each outbound zero-window stall lasts before the
    // 3-packet release burst. Repeat stalls run 1s shorter (15s/14s default).
    int instance_super_stall_ms = 15000;
    // Timer on/off switches (Settings > Timers). These are the
    // source of truth for whether the timers run; the overlay's
    // show_first_input_timer / show_run_timer only decide whether they are drawn.
    // Configs from before these existed inherit the matching overlay flag.
    bool first_input_timer_enabled = false;
    bool run_timer_enabled = false;
    // On-screen crosshair (Crosshair page). crosshair_enabled is the switch the
    // page and the toggle bind flip; the rest is its look. Style: 0 = dot,
    // 1 = plus, 2 = the user's crosshair.png.
    bool crosshair_enabled = false;
    // Hide while Destiny shows its cursor (menus), show again in gameplay.
    bool crosshair_hide_in_menus = true;
    int crosshair_style = 1;
    std::uint32_t crosshair_rgb = 0x00FF7F;
    int crosshair_size = 8;
    int crosshair_thickness = 2;
    int crosshair_gap = 3;
    int crosshair_opacity = 100;
    bool crosshair_outline = true;
    int crosshair_image_scale = 100;
    // Custom image: draw its lines in crosshair_rgb, and fill its enclosed
    // inside with crosshair_rgb at this percent (0 = outline only).
    bool crosshair_image_recolor = true;
    int crosshair_image_fill = 0;
    int raid_clears_x = 6;
    int raid_clears_y = 46;
    std::vector<SwapProfile> swap_profiles;
    // Always at least one entry after load. The entry at active_swap_preset is
    // stale while active: swap_profiles[0..4] is the truth for it, and the
    // writers substitute the live profiles when saving.
    std::vector<SwapPreset> swap_presets;
    int active_swap_preset = 0;

    static Config load_or_default(const std::filesystem::path& path);
    void save(const std::filesystem::path& path) const;
    // The text save() writes. Also used to notice when a page changed config.
    [[nodiscard]] std::string serialize() const;
};

// Gives the config at least one preset and a valid active index, seeding the
// first preset from the live profiles.
void ensure_swap_presets(Config& config);

// Loadout numbers in the order a swap clicks them: the custom order as typed
// ("3,1,2 1", repeats allowed, 1-20 only) or the ticked slots low to high.
[[nodiscard]] std::vector<int> swap_click_order(const SwapProfile& profile);
// Time-mode (vanilla) click plan: which loadouts get clicked within the
// Duration, at what ms from the start of the click cycle, using the same
// rule as the swap (a click only happens while it is inside the Duration;
// per-loadout delays when on). next_* is the click that didn't fit and the
// Duration it would need (0 = no order).
struct VanillaPlan {
    std::vector<int> loadouts;
    std::vector<int> times_ms;
    int next_loadout = 0;
    int next_needs_ms = 0;
};
[[nodiscard]] VanillaPlan vanilla_click_plan(const SwapProfile& profile);
// "16,5,0" <-> click_delays (missing entries are 0).
[[nodiscard]] std::string format_click_delays(const SwapProfile& profile);
void parse_click_delays(const std::string& text, SwapProfile& profile);
// Brings every number of a loaded profile into the range the Swaps page
// allows. Run on everything read from the
// cfg and on profiles imported as shared blobs, which are untrusted.
void sanitize_swap_profile(SwapProfile& profile);
// The waits before each ending click, in order (custom or built-in, with a
// per-loadout ending delay replacing the first built-in wait).
[[nodiscard]] std::vector<int> ending_click_waits(const SwapProfile& profile);
// "200,50,50" <-> ending_waits / ending_click_count.
[[nodiscard]] std::string format_ending_waits(const SwapProfile& profile);
void parse_ending_waits(const std::string& text, SwapProfile& profile);
// Stores the live regular profiles into the current preset, then loads
// `index`'s profiles into swap_profiles[0..4]. Call on the UI thread only (the
// same thread that dispatches swap hotkeys).
void activate_swap_preset(Config& config, int index);
// The preset's profiles as they should be persisted (live ones if active).
[[nodiscard]] const std::array<SwapProfile, kRegularSwapProfileCount>& preset_profiles_for_save(
    const Config& config, std::size_t index, std::array<SwapProfile, kRegularSwapProfileCount>& scratch);

} // namespace vermillion::config
