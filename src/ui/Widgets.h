#pragma once

// The design system's primitives, drawn in Direct2D. Every screen is built
// from these so the whole app stays one vocabulary; hit-testing helpers live
// beside the draw calls so click handling can never drift from the geometry
// that was painted.

#include <cstdint>
#include <string>
#include <vector>

#include "ui/Dx.h"
#include "ui/Theme.h"

namespace vermillion::ui::widgets {

// Line icons on a 24-unit grid. Drawn as stroked geometry rather than glyphs
// so they recolour and scale cleanly.
enum class Icon {
    Mark,        // app mark: ring with a centre dot
    Home,
    Grid,        // dashboard
    Sliders,     // modules
    TogglePref,
    Keyboard,
    Gamepad,
    Swap,
    Users,
    Terminal,    // scripts
    Crosshair,
    Layers,      // overlay
    Gear,        // settings
    Power,
    Document,    // packet log
    Minimize,
    Close,
    Copy,
    Eye,
    EyeOff,
    Plus,
    Minus,
    ArrowUp,
    ArrowDown,
    ChevronRight,
    ChevronLeft,
    Folder,
    Refresh,
    Help,
    Play,
    Check
};

enum class ButtonKind { Normal, Primary, Disabled, Ghost };

void icon(dx::Canvas& canvas, const RECT& bounds, Icon which, COLORREF color, float width = 1.6f);

// Tiny letter-spaced uppercase group label.
void section_label(dx::Canvas& canvas, const RECT& bounds, const std::wstring& text);

// A card: lifted fill plus a faint outline. `hover` (0..1) lightens it.
void card(dx::Canvas& canvas, const RECT& bounds, float hover = 0.0f);

void toggle(dx::Canvas& canvas, const RECT& bounds, bool on, bool hovered = false,
            bool disabled = false);
// Same switch with the knob at `t` (0 = off, 1 = on) for a sliding animation.
void toggle_at(dx::Canvas& canvas, const RECT& bounds, float t, bool hovered = false,
               bool disabled = false);

void button(dx::Canvas& canvas, const RECT& bounds, const std::wstring& label,
            ButtonKind kind = ButtonKind::Normal, bool hovered = false);
// Button with a leading icon.
void icon_button(dx::Canvas& canvas, const RECT& bounds, Icon which, const std::wstring& label,
                 ButtonKind kind = ButtonKind::Normal, bool hovered = false);

// Monospaced key/value pill. `accent` marks the live capture state.
void chip(dx::Canvas& canvas, const RECT& bounds, const std::wstring& label, bool accent = false);

void segmented(dx::Canvas& canvas, const RECT& bounds, const std::vector<std::wstring>& options,
               int selected, int hovered = -1);

// `t` runs 0..1.
void slider(dx::Canvas& canvas, const RECT& bounds, double t, bool disabled = false);

void stepper(dx::Canvas& canvas, const RECT& bounds, const std::wstring& value,
             const std::wstring& unit);

void status_dot(dx::Canvas& canvas, int cx, int cy, COLORREF color, float radius = 2.5f);
// A dot with a soft halo, for live states.
void glow_dot(dx::Canvas& canvas, int cx, int cy, COLORREF color, float radius = 4.0f);

void avatar(dx::Canvas& canvas, const RECT& bounds, COLORREF fill);

// A standard list row: label on the left, optional caption after it. Returns
// the rect left over on the right for the row's control.
RECT row_label(dx::Canvas& canvas, const RECT& row, const std::wstring& label,
               const std::wstring& caption = std::wstring{});

// ---- geometry, shared with hit-testing -----------------------------------

[[nodiscard]] RECT segment_rect(const RECT& bounds, int count, int index);
[[nodiscard]] int segment_hit(const RECT& bounds, int count, int x, int y);
[[nodiscard]] RECT toggle_rect(const RECT& row, int right_edge);
[[nodiscard]] double slider_value_at(const RECT& bounds, int x);

// ---- motion ----------------------------------------------------------------

// Time-based easing for hover fades, sliding switches and the nav indicator.
// Each value is keyed by its owner (a window object) and an id. A value seen
// for the first time starts at its target, so nothing animates on first paint.
namespace anim {

inline constexpr UINT_PTR kTimerId = 0xA11A;

// Moves toward `target` and returns the current value. `ms` is roughly how
// long the move takes.
float value(const void* owner, std::uint64_t id, float target, float ms = 160.0f);
// Jumps a value to `current` without animating, so the next value() call
// eases from there (restarting an entrance, a ripple, ...).
void set(const void* owner, std::uint64_t id, float current);
// True while any of this owner's values is still moving.
[[nodiscard]] bool busy(const void* owner);
// Paints again in ~16ms while busy(owner). Call at the end of a paint; the
// window's WM_TIMER for kTimerId must call tick().
void schedule(HWND hwnd, const void* owner);
// WM_TIMER handler for kTimerId: one more frame.
void tick(HWND hwnd);
// Forget an owner's values (window destroyed).
void forget(const void* owner);

}  // namespace anim

// ---- hover tooltips -------------------------------------------------------

// Explains whatever the mouse rests on. A window reports the hint under the
// cursor on every mouse move; after a short rest the tip shows next to the
// cursor and follows it until it reaches something else. The tip is its own
// click-through popup, so it floats above child windows and window edges.
class HoverTip {
public:
    HoverTip() = default;
    ~HoverTip();
    HoverTip(const HoverTip&) = delete;
    HoverTip& operator=(const HoverTip&) = delete;

    // `text` is the hint under the cursor (empty for none).
    void track(HWND owner, const std::wstring& text);
    // Click or scroll: hide until the cursor reaches another hint.
    void dismiss();
    // Mouse left the window.
    void reset();

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    void show();
    void place();
    void paint();

    HWND hwnd_ = nullptr;
    std::wstring text_;
    SIZE size_{};
    bool visible_ = false;
};
}  // namespace vermillion::ui::widgets
