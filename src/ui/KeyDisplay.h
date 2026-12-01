#pragma once

// NohBoard-style key display: a small cluster of keycaps that light up while
// held, drawn in its own layered window rather than as another module inside
// the main overlay.
//
// Two reasons it gets its own HWND. First, capture visibility is a per-window
// property (SetWindowDisplayAffinity), so folding it into the overlay would
// force every other widget to share whatever choice was made here. Second, the
// overlay window is deliberately kept no larger than the union of its visible
// widgets, because a large layered window knocks Destiny out of independent
// flip and costs in-game FPS — a keyboard graphic is wide enough to matter.

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cstdint>
#include <span>

namespace vermillion::ui {

// One keycap. `col`/`row` are grid cells, `span` is width in cells, so the
// layout stays readable and a cap can be widened without hand-computed pixels.
// Public so the Settings picker can mirror the same cells it toggles.
struct KeyDisplayCell {
    int vk;
    const wchar_t* label;
    int col;
    int row;
    int span;
};

// Where the key display is allowed to be seen.
//
// CaptureOnly parks the window outside the visible desktop. A window-capture
// source (OBS / Streamlabs "Window Capture", which uses Windows Graphics
// Capture) still reads its pixels, so it lands in the recording without ever
// being on screen. Tools with no source list — ShadowPlay, Xbox Game Bar —
// record the game or the desktop, so they cannot see an off-screen window and
// this mode does nothing for them.
enum class KeyDisplayVisibility {
    Normal = 0,             // on screen, and in desktop-style capture
    HiddenFromCapture = 1,  // on screen, excluded from every capture
    CaptureOnly = 2         // off screen, visible only to a window-capture source
};

struct KeyDisplaySettings {
    bool enabled = false;
    KeyDisplayVisibility visibility = KeyDisplayVisibility::Normal;
    POINT position{40, 40};
    int scale = 100;    // keycap size, percent (50..200)
    int opacity = 100;  // panel opacity, percent (35..100)
    COLORREF accent = RGB(0x4C, 0xA6, 0xFF);
    // Bit i selects key_display_cells()[i], same indexing sample_keys()'s
    // down-state mask uses. Defaults to "every currently-known key on."
    std::uint64_t visible_mask = ~0ull;
};

// Footprint of the keycap cluster at a given scale percent, packed to the
// visible subset (see pack_visible_keys in the .cpp) — a hidden key leaves no
// gap, so the footprint shrinks as keys are hidden. Exposed so the region
// editor can draw and hit-test exactly the box the window will occupy without
// restating the grid metrics. `visible_mask` defaults to "every key" since
// only the low kKeyCount bits are ever consulted.
[[nodiscard]] SIZE key_display_size(int scale, unsigned long long visible_mask = ~0ull);
// Scale percent that produces the given width, for the editor's corner grip.
[[nodiscard]] int key_display_scale_for_width(int width, unsigned long long visible_mask = ~0ull);

// All keycaps in their static, unfiltered layout — used by the Settings
// picker, which always shows every key regardless of the current selection.
[[nodiscard]] std::span<const KeyDisplayCell> key_display_cells();
// Bounds of a single cap (index into key_display_cells()) in the static,
// unfiltered layout at the given scale. Settings-picker geometry only; the
// live overlay uses the packed layout inside present() instead.
[[nodiscard]] RECT key_display_cell_rect(int index, int scale);

// Live key state, implemented in OverlayUi.cpp on top of the low-level keyboard
// hook already running there. Declared here so this translation unit does not
// have to pull in the whole overlay header.
[[nodiscard]] bool key_display_key_down(int vk);

class KeyDisplayWindow {
public:
    KeyDisplayWindow() = default;
    ~KeyDisplayWindow();

    KeyDisplayWindow(const KeyDisplayWindow&) = delete;
    KeyDisplayWindow& operator=(const KeyDisplayWindow&) = delete;

    bool create(HINSTANCE instance);
    void destroy();
    void set_settings(const KeyDisplaySettings& settings);
    // Sample the tracked keys and repaint when anything changed. Driven by the
    // overlay's existing timer, so there is no second timer to keep in step.
    // `active` is the overlay's own show/hide decision, already accounting for
    // the master switch and for CaptureOnly not caring about foreground.
    void tick(bool active);

    [[nodiscard]] HWND hwnd() const;

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

    void present();
    void apply_placement();
    // Bitmask of the tracked keys currently held, so a repaint only happens on
    // a real state change.
    [[nodiscard]] unsigned long long sample_keys() const;
    [[nodiscard]] SIZE surface_size() const;
    // Top-left the window is placed at, which is off the visible desktop in
    // CaptureOnly mode.
    [[nodiscard]] POINT placement_origin() const;

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    KeyDisplaySettings settings_{};

    unsigned long long down_mask_ = 0;
    bool shown_ = false;
    bool placement_valid_ = false;
    RECT placed_{};

    HDC back_dc_ = nullptr;
    HBITMAP back_bitmap_ = nullptr;
    HGDIOBJ back_old_bitmap_ = nullptr;
    void* back_bits_ = nullptr;
    int back_width_ = 0;
    int back_height_ = 0;
};

}  // namespace vermillion::ui
