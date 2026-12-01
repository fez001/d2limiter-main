#pragma once

#include "bungie/ClearTracker.h"
#include "bungie/Presence.h"
#include "config/Config.h"
#include "interception/InterceptionManager.h"
#include "ui/Binds.h"
#include "ui/Crosshair.h"
#include "ui/Dx.h"
#include "ui/KeyDisplay.h"
#include "run/FirstInputTimer.h"
#include "run/RunTimer.h"
#include "ui/SettingsList.h"
#include "ui/Widgets.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <chrono>
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace vermillion::ui {

// Modules the overlay never shows (no badge, no bar chip): the swap runner,
// and FPS Cap / 7500 Shot / Witness Buttons, which have nothing useful to
// show there.
inline bool hidden_from_overlay(const modules::PacketModuleBase& module) {
    return module.display_name() == "Swap" || module.name() == "FpsCap" || module.name() == "Shot7500" ||
           module.name() == "WitnessButtons";
}

enum class IconMode {
    AlwaysShowGlowActive = 0,
    PopupWhenActive = 1,
    ConfinedRegion = 2
};

// How the module badges look. Legacy is the pill badge column/row; Bar is one
// strip of square icon chips (UL/DL arrows in the corner, a mm:ss timer under
// the icon while active) on a dim star-field backing.
enum class ModuleStyle {
    Legacy = 0,
    Bar = 1
};

struct OverlaySettings {
    bool show_app_icon = true;
    bool show_timer = true;
    bool show_modules = true;
    bool show_module_icons = true;  // false = draw port labels (3074/27K/...) instead of icons
    bool show_badge_directions = true;
    bool show_badge_seconds = true;
    bool show_raid_clears = false;
    bool show_dungeon_clears = false;
    bool transparent_backgrounds = false;
    COLORREF accent_color = RGB(76, 166, 255);
    double icon_scale = 1.0;  // module-badge size multiplier (0.5 .. 2.0)
    double app_icon_scale = 1.0;  // app-icon badge size multiplier (0.5 .. 2.0)
    int panel_opacity = 100;  // shared window box opacity, percent (35..100)
    IconMode icon_mode = IconMode::PopupWhenActive;
    ModuleStyle module_style = ModuleStyle::Legacy;
    bool show_net_monitor = false;
    bool show_first_input_timer = false;
    // Key display. Drawn in its own window (see KeyDisplayWindow), but carried
    // here so it travels the same settings path as every other overlay widget.
    bool show_key_display = false;
    KeyDisplayVisibility key_display_visibility = KeyDisplayVisibility::Normal;
    POINT key_display_position{40, 40};
    int key_display_scale = 100;
    // Bit i selects key_display_cells()[i] — same indexing the live down-state
    // mask uses. Defaults to "every currently-known key on."
    std::uint64_t key_display_visible_mask = ~0ull;
    // Automatic run timer widget (state lives in run::RunTimer).
    bool show_run_timer = false;
    POINT run_timer_position{6, 196};
    SIZE run_timer_size{168, 52};
    // Compact overlay: labels are dropped and the value carries itself, so the
    // widgets land at roughly half their previous footprint. Existing configs
    // keep whatever the user already saved.
    POINT timer_position{6, 8};
    SIZE timer_size{118, 32};
    POINT raid_clears_position{6, 46};
    SIZE raid_clears_size{92, 28};
    POINT net_monitor_position{6, 88};
    SIZE net_monitor_size{104, 46};
    POINT first_input_timer_position{6, 146};
    SIZE first_input_timer_size{118, 32};
    RECT active_region{0, 520, 140, 880};
};

// Port label for a module badge ("3074", "27K", ...), shared with the overlay painter.
std::wstring overlay_module_label(const modules::PacketModuleBase& module);

// "Ctrl + F5" style name for a keyboard bind; empty when unbound.
std::wstring bind_label(const std::vector<core::KeyCode>& keys);

OverlaySettings from_config(const config::OverlayUiSettings& config);
void to_config(const OverlaySettings& settings, config::OverlayUiSettings& config);

class OverlayWindow {
public:
    OverlayWindow(interception::InterceptionManager& manager, bungie::ClearTracker& clear_tracker,
                  run::RunTimer& run_timer, const run::FirstInputTimer& first_input, const config::KeybindSettings& keybinds);

    bool create(HINSTANCE instance);
    void destroy();
    void set_enabled(bool enabled);
    void set_settings(const OverlaySettings& settings);
    [[nodiscard]] bool enabled() const;
    [[nodiscard]] const OverlaySettings& settings() const;
    [[nodiscard]] HWND hwnd() const;
    // Recompute window bounds and repaint immediately (e.g. after a module
    // toggle) so new badges appear without waiting for the next timer tick.
    void refresh_now();
    // Cheap watchdog driven by the main UI timer. This keeps the overlay from
    // getting stuck hidden if its own hidden-window timer is delayed while the
    // user is tabbed out.
    void maintain_visibility();

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    // Render all widgets into the back buffer and push them to the layered
    // window via UpdateLayeredWindow (atomic move + resize + pixels).
    void present();
    // Redesigned compact overlay, drawn with real per-pixel alpha.
    void paint_overlay(dx::Canvas& canvas, const RECT& screen);
    void draw_app_badge(HDC dc, const RECT& client);
    RECT app_badge_box() const;
    void draw_timer(HDC dc, const RECT& client);
    void draw_raid_clears(HDC dc, const RECT& client);
    void draw_raid_clear_notification(HDC dc, const RECT& client);
    void draw_modules(HDC dc, const RECT& client);
    [[nodiscard]] bool swap_counter_visible() const;
    [[nodiscard]] RECT swap_counter_rect() const;
    void draw_swap_counter(HDC dc);
    void draw_net_monitor(HDC dc, const RECT& client);
    [[nodiscard]] RECT net_monitor_rect() const;
    void draw_first_input_timer(HDC dc, const RECT& client);
    [[nodiscard]] RECT run_timer_rect() const;
    [[nodiscard]] RECT first_input_timer_rect() const;
    [[nodiscard]] std::wstring first_input_timer_text(const run::FirstInputSnapshot& snapshot) const;
    // Drawn only when the timer is switched on (FirstInputTimer) AND the widget
    // is shown (settings_.show_first_input_timer); the same rule sizes the window.
    [[nodiscard]] bool first_input_widget_visible() const;
    [[nodiscard]] bool run_timer_widget_visible() const;
    // Sample each monitored provider's byte counters and update the cached
    // UL/DL rates. Called on the overlay timer tick (cheap).
    void update_net_rates();
    void draw_icon(HDC dc, const RECT& rect, const std::string& module_name, const std::wstring& label, const std::wstring& meta, bool active);
    void sync_visibility();
    void sync_visibility(bool should_show);
    void schedule_overlay_timer();
    void update_window_bounds();
    [[nodiscard]] RECT compute_widget_bounds() const;
    [[nodiscard]] RECT modules_bounds(const RECT& client, int item_count) const;
    // Bar-style module strip: one compact horizontal row of icons and timer
    // with clipped extras when space runs out. modules_bounds and the painter
    // both read this, so the layered window always fits what is drawn.
    struct ModuleBarItem {
        std::wstring label;
        std::wstring meta;
        bool active = false;
        bool pulse = false;
        std::string name;
        bool upload = false;
        bool download = false;
        long long active_ms = 0;
    };
    [[nodiscard]] std::vector<ModuleBarItem> module_bar_items() const;
    struct ModuleBarGeometry {
        double scale = 1.0;
        RECT bar{};
        int chip = 0;     // fixed module cell width
        int icon_height = 0; // shared icon row height
        int gap = 0;      // space between chips
        int lead = 0;     // left inset
        int pad = 0;      // top/bottom inset
        int tail = 0;     // inline instance timer width and right padding
        int timer_height = 0; // optional per-module elapsed time row
        int columns = 1;
        int visible = 0;  // chips that fit; extras are dropped
    };
    [[nodiscard]] ModuleBarGeometry module_bar_geometry(const RECT& client, int item_count) const;
    [[nodiscard]] bool module_bar_active() const;
    [[nodiscard]] int visible_module_badge_count() const;
    [[nodiscard]] bool notification_active() const;
    [[nodiscard]] std::wstring timer_text() const;
    // Whether the key display should be up right now. CaptureOnly ignores the
    // foreground rule: it is off-screen anyway, and a capture source needs the
    // window to stay visible or the recording blanks every time the user tabs
    // out. It still honours the overlay master switch.
    [[nodiscard]] bool key_display_active() const;
    // Push the current key-display settings into its window.
    void sync_key_display();

    interception::InterceptionManager& manager_;
    bungie::ClearTracker& clear_tracker_;
    run::RunTimer& run_timer_;
    const config::KeybindSettings& keybinds_;
    OverlaySettings settings_;
    HWND hwnd_ = nullptr;
    HINSTANCE instance_ = nullptr;
    HICON app_badge_icon_ = nullptr;
    bool enabled_ = true;
    bool had_active_instance_ = false;
    UINT overlay_timer_interval_ms_ = 0;
    UINT overlay_content_interval_ms_ = 1000;
    std::chrono::steady_clock::time_point last_overlay_present_{};
    RECT window_bounds_{};
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();

    // Live network-monitor rates (bytes/sec), one entry per monitored port
    // (3074, 27k, 30k). Sampled by differencing the providers' byte counters.
    struct NetRate {
        std::uint64_t last_in = 0;
        std::uint64_t last_out = 0;
        double in_rate = 0.0;
        double out_rate = 0.0;
    };
    std::array<NetRate, 3> net_rates_{};
    std::chrono::steady_clock::time_point net_last_sample_{};
    bool net_sampled_ = false;

    // Read-only view of the first-input timer; MainWindow owns and drives it.
    const run::FirstInputTimer& first_input_;

    // Reused full-screen back buffer for paint(); recreated only when the size changes.
    HDC back_dc_ = nullptr;
    HBITMAP back_bitmap_ = nullptr;
    void* back_bits_ = nullptr;  // DIB pixels, for the per-pixel-alpha copy
    HGDIOBJ back_old_bitmap_ = nullptr;
    int back_width_ = 0;
    int back_height_ = 0;

    // The key display keeps its own window (capture affinity is per-window, and
    // a keyboard graphic is too wide to add to this one), but the overlay owns
    // its lifetime and drives it from the same timer.
    KeyDisplayWindow key_display_;
};

class RegionEditorWindow {
public:
    RegionEditorWindow(OverlayWindow& overlay, OverlaySettings& editing, config::Config& config, std::filesystem::path config_path);

    bool create(HINSTANCE instance, HWND owner);
    void show();
    [[nodiscard]] HWND hwnd() const;

private:
    enum class DragTarget {
        None,
        Timer,
        Clears,
        Modules,
        NetMonitor,
        FirstInput,
        KeyDisplay,
        RunTimer
    };

    enum class DragMode {
        Move,
        Resize
    };

    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    void paint();
    void begin_drag(int x, int y);
    void drag_to(int x, int y);
    void end_drag();
    void save();
    [[nodiscard]] RECT timer_rect() const;
    [[nodiscard]] RECT clears_rect() const;
    [[nodiscard]] RECT net_monitor_rect() const;
    [[nodiscard]] RECT first_input_timer_rect() const;
    [[nodiscard]] RECT key_display_rect() const;
    [[nodiscard]] RECT run_timer_rect() const;
    [[nodiscard]] RECT hide_button_rect(DragTarget target) const;
    [[nodiscard]] RECT resize_handle_rect(DragTarget target) const;
    [[nodiscard]] RECT target_rect(DragTarget target) const;
    [[nodiscard]] DragTarget target_at(int x, int y) const;
    void toggle_target_visibility(DragTarget target);
    void set_target_size(DragTarget target, int width, int height);

    OverlayWindow& overlay_;
    OverlaySettings& editing_;
    config::Config& config_;
    std::filesystem::path config_path_;
    HWND hwnd_ = nullptr;
    HINSTANCE instance_ = nullptr;
    DragTarget dragging_ = DragTarget::None;
    DragMode drag_mode_ = DragMode::Move;
    POINT drag_offset_{};
};

// Shared plumbing for the list-style pages (Modules, Overlay, General): an
// embedded child window that rebuilds its rows from Config on every paint and
// click, scrolls, edits one value inline and drags sliders. Every change is
// written to Config and saved straight away; there is no Save button.
class ListPage {
public:
    explicit ListPage(const wchar_t* class_name);
    virtual ~ListPage() = default;
    ListPage(const ListPage&) = delete;
    ListPage& operator=(const ListPage&) = delete;

    bool create(HINSTANCE instance, HWND owner);
    void show();
    [[nodiscard]] HWND hwnd() const;

protected:
    using Row = settings_list::Row;
    using Kind = settings_list::Kind;

    [[nodiscard]] virtual std::vector<Row> rows() = 0;
    // A click on the row with this id; part is the Segmented / Buttons option.
    virtual void activate(int id, int part) = 0;
    // A Slider row moved to `fraction` (0..1).
    virtual void slide(int /*id*/, double /*fraction*/) {}
    // The inline edit started by begin_edit(id, ...) finished with this text.
    virtual void commit_edit(int /*id*/, const std::wstring& /*text*/) {}
    virtual void paint_custom(dx::Canvas& /*canvas*/, const Row& /*row*/, const RECT& /*rect*/, POINT /*cursor*/) {}
    virtual void click_custom(const Row& /*row*/, const RECT& /*rect*/, int /*x*/, int /*y*/) {}

    void begin_edit(int id, const std::wstring& text, bool digits_only, std::size_t limit);
    [[nodiscard]] bool editing(int id) const;
    // `shown`, or the live edit buffer with a caret while row `id` is edited.
    [[nodiscard]] std::wstring edit_text(int id, const std::wstring& shown) const;
    // Hex colour edits accept 0-9, A-F and '#'.
    void set_edit_hex(bool hex);
    // Decimal edits accept 0-9 and one '.' (',' is taken as '.').
    void set_edit_decimal(bool decimal);

    HWND hwnd_ = nullptr;
    HINSTANCE instance_ = nullptr;

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    void paint();
    void on_click(int x, int y);
    void on_drag(int x);
    void on_char(WPARAM key);
    void paste();
    void finish_edit(bool commit);
    [[nodiscard]] RECT area() const;
    [[nodiscard]] std::wstring hint_at(int x, int y);

    const wchar_t* class_name_;
    int scroll_ = 0;
    int dragging_ = -1;  // id of the Slider row being dragged
    int edit_id_ = -1;
    std::wstring edit_buffer_;
    bool edit_digits_ = true;
    bool edit_hex_ = false;
    bool edit_decimal_ = false;
    bool edit_replace_ = false;
    std::size_t edit_limit_ = 6;
    POINT cursor_{-1000, -1000};
    widgets::HoverTip tip_;
    bool tracking_ = false;
};

// Modules: one card per module with everything that changes how it behaves.
class ModulesPage final : public ListPage {
public:
    ModulesPage(interception::InterceptionManager& manager, config::Config& config, std::filesystem::path config_path);

private:
    [[nodiscard]] std::vector<Row> rows() override;
    void activate(int id, int part) override;
    void slide(int id, double fraction) override;
    void commit_edit(int id, const std::wstring& text) override;
    void save();

    interception::InterceptionManager& manager_;
    config::Config& config_;
    std::filesystem::path config_path_;
    bool reinject_ports_open_ = false;  // Reinject's Ports dropdown
};

// Overlay: which widgets are drawn, how the module badges look, and the
// overlay's colours. Display only; the features themselves are switched on
// elsewhere.
class OverlayPage final : public ListPage {
public:
    OverlayPage(OverlayWindow& overlay, config::Config& config, std::filesystem::path config_path);

private:
    [[nodiscard]] std::vector<Row> rows() override;
    void activate(int id, int part) override;
    void slide(int id, double fraction) override;
    void commit_edit(int id, const std::wstring& text) override;
    void paint_custom(dx::Canvas& canvas, const Row& row, const RECT& rect, POINT cursor) override;
    void click_custom(const Row& row, const RECT& rect, int x, int y) override;
    // Push config into the live overlay and save.
    void apply();
    void open_region_editor();
    void choose_color();

    OverlayWindow& overlay_;
    config::Config& config_;
    std::filesystem::path config_path_;
    // The region editor drags a copy of the overlay settings; it is rebuilt
    // from config whenever this page changes something.
    OverlaySettings editing_;
    RegionEditorWindow* region_editor_ = nullptr;
};

// Settings: Bungie ID, timers, bind behaviour, packet log and scripts.
class GeneralPage final : public ListPage {
public:
    GeneralPage(OverlayWindow& overlay, bungie::ClearTracker& clear_tracker, config::Config& config,
                std::filesystem::path config_path);

private:
    [[nodiscard]] std::vector<Row> rows() override;
    void activate(int id, int part) override;
    void commit_edit(int id, const std::wstring& text) override;
    void save();

    OverlayWindow& overlay_;
    bungie::ClearTracker& clear_tracker_;
    config::Config& config_;
    std::filesystem::path config_path_;
};

// Binds: every module's keyboard and controller bind, plus keyboard profiles.
class KeybindsWindow {
public:
    KeybindsWindow(config::Config& config, std::filesystem::path config_path);
    ~KeybindsWindow();
    KeybindsWindow(const KeybindsWindow&) = delete;
    KeybindsWindow& operator=(const KeybindsWindow&) = delete;

    bool create(HINSTANCE instance, HWND owner);
    void show();
    [[nodiscard]] HWND hwnd() const;
    // True while a controller combo is being recorded; controller binds pause
    // so recording one doesn't also fire it.
    [[nodiscard]] bool capturing_pad() const;

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    void paint();
    void on_click(int x, int y);
    void on_right_click(int x, int y);
    void on_char(WPARAM key);
    void on_mouse_wheel(short delta);
    void capture_key(WPARAM key);
    void finalize_capture(const std::vector<core::KeyCode>& combo);
    void begin_pad_capture(int index);
    void poll_pad_capture();
    void finish_pad_capture(std::uint32_t mask);
    void cancel_captures();
    void switch_profile(int index);
    void add_profile();
    void delete_profile(int index);
    void start_profile_rename(int index);
    void commit_profile_rename();
    void cancel_profile_rename();
    void save();
    [[nodiscard]] int list_top() const;
    [[nodiscard]] int list_bottom() const;
    [[nodiscard]] int content_height() const;
    [[nodiscard]] int max_scroll() const;
    [[nodiscard]] RECT row_rect(int index) const;
    [[nodiscard]] RECT key_chip(const RECT& row) const;
    // The 2x (double press) switch, left of the keyboard box.
    [[nodiscard]] RECT double_chip(const RECT& row) const;
    [[nodiscard]] RECT pad_chip(const RECT& row) const;
    [[nodiscard]] RECT banner() const;
    [[nodiscard]] RECT controller_toggle() const;
    [[nodiscard]] RECT profile_add() const;
    [[nodiscard]] int profiles_left() const;
    [[nodiscard]] std::wstring hint_at(int x, int y) const;

    config::Config& config_;
    std::filesystem::path config_path_;
    HWND hwnd_ = nullptr;
    HINSTANCE instance_ = nullptr;
    int scroll_y_ = 0;
    POINT cursor_{-1000, -1000};
    unsigned status_ticks_ = 0;
    // Keyboard bind being recorded (index into binds), and the combo so far.
    int capture_index_ = -1;
    std::vector<core::KeyCode> pending_combo_;
    std::chrono::steady_clock::time_point pending_combo_until_{};
    // Controller bind being recorded: the buttons held together so far, and
    // buttons that were already down when recording started.
    int pad_capture_index_ = -1;
    std::uint32_t pad_capture_mask_ = 0;
    std::uint32_t pad_capture_ignore_ = 0;
    bool tip_tracking_ = false;
    widgets::HoverTip tip_;
    // Renaming a saved keyboard profile's tab.
    int renaming_profile_index_ = -1;
    bool profile_name_replace_on_next_char_ = false;
    std::wstring profile_name_buffer_;
};

class SwapsWindow {
public:
    SwapsWindow(config::Config& config, std::filesystem::path config_path);

    bool create(HINSTANCE instance, HWND owner);
    void show();
    [[nodiscard]] HWND hwnd() const;

private:
    // Pages of a profile's settings, picked with the segmented control under
    // the tabs.
    enum class Page {
        Sequence,
        Ports,
        Detection
    };

    enum class Kind {
        Card,
        Label,
        Caption,
        Button,
        Chip,
        Toggle,
        Segmented,
        Cell
    };

    enum class Action {
        None,
        ProfileTab,
        Page,
        SwapBind,
        Number,
        Flag,
        EndMode,
        OrderMode,
        OrderText,
        BulkEdit,
        LoadoutToggle,
        LoadoutCapture,
        WatchCapture,
        TunerApply,
        TunerClear,
        TunerOpenLog
    };

    // One drawn element of the profile view. paint, hover and click handling
    // all read the same list from layout(), so a control can never be drawn
    // somewhere its click doesn't land. Rects are in content coordinates;
    // `scrolls` ones are offset by the scroll position and clipped to the
    // viewport below the fixed header.
    struct Control {
        Kind kind = Kind::Label;
        RECT rect{};
        std::wstring text;
        bool on = false;       // toggle state / primary styling / enabled cell
        bool accent = false;   // live capture or edit
        bool scrolls = true;
        std::vector<std::wstring> options;
        int selected = -1;
        Action action = Action::None;
        int arg = 0;
        int* number = nullptr;
        int number_min = 0;
        int number_max = 0;
        bool config::SwapProfile::*flag = nullptr;
        // Hover tooltip explaining the setting (shared by a row's label and
        // its control).
        std::wstring hint;
    };

    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    void paint();
    void paint_controls(dx::Canvas& canvas, const RECT& client, const std::vector<Control>& controls);
    void paint_controls_gdi(HDC dc, const RECT& client, const std::vector<Control>& controls);
    [[nodiscard]] std::vector<Control> layout(const RECT& client) const;
    [[nodiscard]] int hit_control(const std::vector<Control>& controls, const RECT& client, int x, int y) const;
    [[nodiscard]] int hint_control(const std::vector<Control>& controls, const RECT& client, int x, int y) const;
    void paint_hint(dx::Canvas* canvas, HDC dc, const RECT& client, const std::vector<Control>& controls);
    [[nodiscard]] RECT screen_rect(const Control& control) const;
    void activate(const Control& control, int x, int y);
    void on_click(int x, int y);
    void on_mouse_move(int x, int y);
    void on_mouse_wheel(short delta);
    void on_char(WPARAM key);
    void capture_key(WPARAM key);
    void finalize_swap_capture(const std::vector<core::KeyCode>& combo);
    void reset_edits();
    void save();
    void start_number_edit(int* target, int min_value, int max_value);
    void commit_number_edit();
    void start_text_edit(std::string* target, bool order_text);
    void commit_text_edit();
    void cancel_edits();
    [[nodiscard]] std::wstring number_text(const int* value, const wchar_t* suffix = L"") const;
    void sync_editing_topmost();
    [[nodiscard]] config::SwapProfile& active_profile();
    [[nodiscard]] const config::SwapProfile& active_profile() const;
    [[nodiscard]] bool skip_profile_active() const;
    [[nodiscard]] int viewport_top() const;
    [[nodiscard]] int max_scroll(const std::vector<Control>& controls, const RECT& client) const;

    config::Config& config_;
    std::filesystem::path config_path_;
    HWND hwnd_ = nullptr;
    HINSTANCE instance_ = nullptr;
    Page page_ = Page::Sequence;
    int active_profile_index_ = 0;
    int scroll_y_ = 0;
    int capture_loadout_ = -1;
    bool capture_watch_point_ = false;
    int bulk_capture_index_ = 0;
    bool bulk_capture_armed_ = false;
    bool bulk_capture_active_ = false;
    bool bulk_capture_wait_for_mouse_release_ = false;
    // Combo being bound (a profile's swap bind);
    // points into config_, which is never resized while a capture is live.
    std::vector<core::KeyCode>* capture_target_ = nullptr;
    std::vector<core::KeyCode> pending_swap_combo_;
    std::chrono::steady_clock::time_point pending_swap_combo_until_{};
    // Inline number / text editing, pointing into config_ like capture_target_.
    int* editing_number_ = nullptr;
    int editing_number_min_ = 0;
    int editing_number_max_ = 0;
    std::string* editing_text_ = nullptr;
    bool editing_order_text_ = false;
    bool edit_replace_on_next_char_ = false;
    std::wstring edit_buffer_;
    POINT last_mouse_{-1000, -1000};
    int hover_control_ = -1;
    // Tooltip: which control's hint the mouse rests on, since when, and
    // whether the delay has passed so it is drawn.
    int hint_control_ = -1;
    std::chrono::steady_clock::time_point hint_since_{};
    bool hint_visible_ = false;
    bool tracking_mouse_ = false;
    // Click delay tuner results seen (run::swap_frame_history().revision()),
    // so the Timing page repaints when a swap adds one.
    unsigned tuner_revision_ = 0;
};

class AhkManagerWindow {
public:
    struct Script {
        std::wstring name;
        DWORD pid = 0;
    };

    AhkManagerWindow();

    bool create(HINSTANCE instance, HWND owner);
    void show();
    [[nodiscard]] HWND hwnd() const;

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    void refresh();
    void paint();
    void on_click(int x, int y);
    void on_mouse_wheel(short delta);
    void open_folder();
    void toggle_script(std::size_t index);
    void clamp_scroll();
    [[nodiscard]] int max_scroll() const;

    HWND hwnd_ = nullptr;
    HINSTANCE instance_ = nullptr;
    std::vector<Script> scripts_;
    int scroll_y_ = 0;
    std::wstring feedback_;
    std::chrono::steady_clock::time_point feedback_until_{};
};

// Crosshair page: switch, look (dot / plus / custom image), sizes, opacity and
// a live preview. Edits Config directly; MainWindow pushes it into the
// crosshair overlay every tick. Images can be dropped onto the page.
class CrosshairPage {
public:
    CrosshairPage(config::Config& config, std::filesystem::path config_path);

    bool create(HINSTANCE instance, HWND owner);
    void show();
    [[nodiscard]] HWND hwnd() const;

private:
    enum class Slider { None, Size, Thickness, Gap, Opacity };
    struct Layout {
        RECT list{};
        RECT enabled_row{}, enabled_toggle{}, menus_row{}, menus_toggle{}, bind_row{};
        RECT style_row{}, style_segment{};
        RECT color_row{}, color_pick{};
        std::array<RECT, 6> swatches{};
        RECT outline_row{}, outline_toggle{};
        RECT size_row{}, size_slider{};
        RECT thickness_row{}, thickness_slider{};
        RECT gap_row{}, gap_slider{};
        RECT opacity_row{}, opacity_slider{};
        RECT preview{}, preview_stage{};
        RECT image_card{}, drop_zone{}, browse{}, remove{};
    };

    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    [[nodiscard]] Layout layout(const RECT& client) const;
    void paint();
    void paint_preview(HDC dc, const RECT& stage) const;
    void on_click(int x, int y);
    void drag_slider(int x);
    void pick_color();
    void set_color(std::uint32_t rgb);
    void browse_image();
    void import_image(const std::filesystem::path& path);
    void remove_image();
    void save();
    void flash(const std::wstring& text);
    // Ends inline capture of the crosshair toggle bind (empty clears it).
    void finish_bind_capture(const std::vector<core::KeyCode>& combo);
    [[nodiscard]] std::wstring hint_at(int x, int y) const;

    config::Config& config_;
    std::filesystem::path config_path_;
    HWND hwnd_ = nullptr;
    HINSTANCE instance_ = nullptr;
    Slider dragging_ = Slider::None;
    bool capturing_bind_ = false;
    std::vector<core::KeyCode> pending_bind_;
    std::chrono::steady_clock::time_point pending_bind_until_{};
    widgets::HoverTip tip_;
    std::wstring feedback_;
    std::chrono::steady_clock::time_point feedback_until_{};
};

namespace layout {
struct Dashboard;
}  // namespace layout

class MainWindow {
public:
    MainWindow(interception::InterceptionManager& manager, OverlayWindow& overlay, bungie::ClearTracker& clear_tracker,
               bungie::PresenceTracker& presence_tracker, run::RunTimer& run_timer, run::FirstInputTimer& first_input,
               config::Config& config, std::filesystem::path config_path);

    bool create(HINSTANCE instance);
    [[nodiscard]] HWND hwnd() const;

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam);
    void paint();
    void on_tick();
    void handle_hotkeys();
    void handle_controller_binds(bool& changed);
    bool trigger_combo(const std::vector<core::KeyCode>& keys, int slot);
    // Double press gate for a bind that just triggered (keyboard or
    // controller): true if it should run now. Binds without double press
    // always pass; with it, the first press only arms and the second within
    // the window runs it.
    bool passes_double_press(int index);
    // Runs one bind action (from a keyboard bind, a controller bind or a
    // dashboard tile). Returns true when something changed.
    bool run_action(binds::Action action);
    [[nodiscard]] bool action_active(binds::Action action) const;
    [[nodiscard]] modules::PacketModuleBase* action_module(binds::Action action) const;
    // The master switch: off forces every port off and locks port binds.
    void set_limiter_active(bool active);
    void apply_runtime_config_if_changed();
    // Feed the first-input timer the current input/focus state, run a fast
    // poll timer only while it is armed, and repaint the overlay when it starts.
    void tick_first_input();
    void minimize_to_tray();
    void restore_from_tray();
    void remove_tray_icon();
    // Runs steamfix.bat next to the exe if present, else launches through Steam.
    void launch_destiny() const;
    void toggle_overlay_visible();
    // Shows a page in the content area, creating its window on first use.
    void open_view(int view);
    void ensure_view(int view);
    [[nodiscard]] HWND view_hwnd(int view) const;
    // Places the active page's window in the content area and hides the rest.
    HWND layout_active_view();

    // ---- Shell and dashboard (MainScreen.cpp) ----
    void paint_shell(dx::Canvas& canvas, const RECT& client);
    void draw_topbar(dx::Canvas& canvas, const RECT& client);
    void draw_dashboard(dx::Canvas& canvas, const RECT& client);
    // `reveal` is the dashboard's entrance progress (0..1); each section
    // takes its own staggered slice of it.
    void draw_status(dx::Canvas& canvas, const layout::Dashboard& d, float reveal);
    void draw_shortcuts(dx::Canvas& canvas, const layout::Dashboard& d, float reveal);
    void draw_panel(dx::Canvas& canvas, const layout::Dashboard& d, float reveal);
    void draw_calendar(dx::Canvas& canvas, const layout::Dashboard& d);
    void draw_destiny_info(dx::Canvas& canvas, const layout::Dashboard& d);
    // Returns true when the click hit something.
    bool on_click_shell(int x, int y);
    [[nodiscard]] bool is_drag_area(const RECT& client, int x, int y) const;
    // An id for whatever is under the cursor, so hover only repaints on change.
    [[nodiscard]] int hover_target(int x, int y) const;
    [[nodiscard]] std::wstring hint_at(int x, int y) const;

    interception::InterceptionManager& manager_;
    OverlayWindow& overlay_;
    bungie::ClearTracker& clear_tracker_;
    bungie::PresenceTracker& presence_tracker_;
    run::RunTimer& run_timer_;
    run::FirstInputTimer& first_input_;
    config::Config& config_;
    std::filesystem::path config_path_;
    HWND hwnd_ = nullptr;
    HINSTANCE instance_ = nullptr;
    bool overlay_visible_ = true;
    bool tray_icon_added_ = false;
    // Last 30k instance generation the auto load manipulation check consumed.
    // Fires once per generation bump (one per new load).
    std::uint64_t auto_load_manipulation_generation_ = 0;
    POINT hover_point_{-1000, -1000};
    int hover_target_ = -1;
    bool tracking_mouse_ = false;
    widgets::HoverTip tip_;
    unsigned main_tick_ = 0;
    // Which page is showing (layout::kView*). The dashboard is painted by this
    // window; every other page is a child window filling the content area.
    int active_view_ = 0;
    // Dashboard animation bookkeeping: the page last painted (re-entering the
    // dashboard replays its entrance), the limiter state last painted (a change
    // fires the power ripple) and the calendar month last painted.
    int painted_view_ = -1;
    bool painted_limiter_on_ = false;
    int painted_month_offset_ = 0;
    // Calendar month shown: 0 = this month, negative = earlier months.
    int month_offset_ = 0;
    std::string applied_runtime_config_sig_;
    bool first_input_fast_poll_ = false;
    // Edge state per keyboard bind slot: every bind action and the 6 swap
    // profiles.
    std::array<bool, 96> hotkey_down_{};
    // When each double-press bind was first pressed ({} = not armed).
    std::array<std::chrono::steady_clock::time_point, binds::kActionCount> first_press_{};
    // Edge state per controller bind.
    ModulesPage* modules_page_ = nullptr;
    OverlayPage* overlay_page_ = nullptr;
    GeneralPage* general_page_ = nullptr;
    KeybindsWindow* keybinds_window_ = nullptr;
    SwapsWindow* swaps_window_ = nullptr;
    AhkManagerWindow* ahk_window_ = nullptr;
    CrosshairPage* crosshair_page_ = nullptr;
    // The on-screen crosshair. Config::crosshair_enabled decides whether it
    // shows; it is pushed in from config on every main tick.
    crosshair::Overlay crosshair_;
};

} // namespace vermillion::ui
