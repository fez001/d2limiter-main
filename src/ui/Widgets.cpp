#include "ui/Widgets.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <map>
#include <utility>

namespace vermillion::ui::widgets {
namespace {

// Icons are authored on a 24x24 grid and centred into whatever rect they are
// given, so a single set of coordinates serves every call site.
struct Grid {
    float ox;
    float oy;
    float scale;
};

Grid grid_for(const RECT& bounds) {
    const float w = static_cast<float>(bounds.right - bounds.left);
    const float h = static_cast<float>(bounds.bottom - bounds.top);
    const float scale = std::min(w, h) / 24.0f;
    return Grid{bounds.left + (w - 24.0f * scale) * 0.5f, bounds.top + (h - 24.0f * scale) * 0.5f,
                scale};
}

dx::Pt at(const Grid& g, float x, float y) {
    return dx::Pt{g.ox + x * g.scale, g.oy + y * g.scale};
}

RECT box(const Grid& g, float x, float y, float w, float h) {
    return RECT{static_cast<LONG>(std::lround(g.ox + x * g.scale)),
                static_cast<LONG>(std::lround(g.oy + y * g.scale)),
                static_cast<LONG>(std::lround(g.ox + (x + w) * g.scale)),
                static_cast<LONG>(std::lround(g.oy + (y + h) * g.scale))};
}

void stroke_path(dx::Canvas& canvas, std::initializer_list<dx::Pt> points, bool closed,
                 COLORREF color, float width) {
    canvas.polyline(points.begin(), points.size(), closed, color, width);
}

RECT inset(const RECT& r, int dx, int dy) {
    return RECT{r.left + dx, r.top + dy, r.right - dx, r.bottom - dy};
}

}  // namespace

void icon(dx::Canvas& canvas, const RECT& bounds, Icon which, COLORREF color, float width) {
    const Grid g = grid_for(bounds);

    switch (which) {
        case Icon::Mark:
            canvas.stroke_ellipse(box(g, 3.5f, 3.5f, 17.0f, 17.0f), color, width);
            canvas.fill_ellipse(box(g, 9.6f, 9.6f, 4.8f, 4.8f), color);
            break;

        case Icon::Home:
            stroke_path(canvas,
                        {at(g, 4, 11), at(g, 12, 5), at(g, 20, 11), at(g, 20, 20), at(g, 15, 20),
                         at(g, 15, 14), at(g, 9, 14), at(g, 9, 20), at(g, 4, 20)},
                        true, color, width);
            break;

        case Icon::Grid:
            canvas.stroke_round(box(g, 4, 4, 7, 7), color, 2.0f * g.scale, width);
            canvas.stroke_round(box(g, 13, 4, 7, 7), color, 2.0f * g.scale, width);
            canvas.stroke_round(box(g, 4, 13, 7, 7), color, 2.0f * g.scale, width);
            canvas.stroke_round(box(g, 13, 13, 7, 7), color, 2.0f * g.scale, width);
            break;

        case Icon::Sliders:
            // Three tracks, each broken around its knob so no fill colour is
            // needed (the icon sits on several different grounds).
            stroke_path(canvas, {at(g, 4, 7), at(g, 7, 7)}, false, color, width);
            stroke_path(canvas, {at(g, 11, 7), at(g, 20, 7)}, false, color, width);
            canvas.stroke_ellipse(box(g, 7, 5, 4, 4), color, width);
            stroke_path(canvas, {at(g, 4, 12), at(g, 13, 12)}, false, color, width);
            stroke_path(canvas, {at(g, 17, 12), at(g, 20, 12)}, false, color, width);
            canvas.stroke_ellipse(box(g, 13, 10, 4, 4), color, width);
            stroke_path(canvas, {at(g, 4, 17), at(g, 6, 17)}, false, color, width);
            stroke_path(canvas, {at(g, 10, 17), at(g, 20, 17)}, false, color, width);
            canvas.stroke_ellipse(box(g, 6, 15, 4, 4), color, width);
            break;

        case Icon::TogglePref:
            canvas.stroke_round(box(g, 3, 8, 18, 8), color, 4.0f * g.scale, width);
            canvas.fill_ellipse(box(g, 12.8f, 9.8f, 4.4f, 4.4f), color);
            break;

        case Icon::Keyboard:
            canvas.stroke_round(box(g, 2.5f, 6.5f, 19.0f, 11.0f), color, 2.5f * g.scale, width);
            for (float x : {6.5f, 10.0f, 13.5f, 17.0f}) {
                canvas.fill_ellipse(box(g, x - 0.5f, 9.5f, 1.2f, 1.2f), color);
            }
            stroke_path(canvas, {at(g, 8, 13.5f), at(g, 16, 13.5f)}, false, color, width);
            break;

        case Icon::Gamepad:
            stroke_path(canvas,
                        {at(g, 7, 7), at(g, 17, 7), at(g, 20.2f, 9.4f), at(g, 21.5f, 15.5f),
                         at(g, 20.4f, 18.2f), at(g, 17.8f, 18.4f), at(g, 15.4f, 15.5f), at(g, 8.6f, 15.5f),
                         at(g, 6.2f, 18.4f), at(g, 3.6f, 18.2f), at(g, 2.5f, 15.5f), at(g, 3.8f, 9.4f)},
                        true, color, width);
            stroke_path(canvas, {at(g, 6.5f, 11.2f), at(g, 9.5f, 11.2f)}, false, color, width);
            stroke_path(canvas, {at(g, 8, 9.7f), at(g, 8, 12.7f)}, false, color, width);
            canvas.fill_ellipse(box(g, 15.0f, 9.4f, 1.6f, 1.6f), color);
            canvas.fill_ellipse(box(g, 16.8f, 11.4f, 1.6f, 1.6f), color);
            break;

        case Icon::Swap:
            stroke_path(canvas, {at(g, 4, 8), at(g, 17, 8)}, false, color, width);
            stroke_path(canvas, {at(g, 14, 5), at(g, 17, 8), at(g, 14, 11)}, false, color, width);
            stroke_path(canvas, {at(g, 20, 16), at(g, 7, 16)}, false, color, width);
            stroke_path(canvas, {at(g, 10, 13), at(g, 7, 16), at(g, 10, 19)}, false, color, width);
            break;

        case Icon::Users:
            canvas.stroke_ellipse(box(g, 6, 6, 6, 6), color, width);
            stroke_path(canvas, {at(g, 3.5f, 19), at(g, 4.6f, 15.6f), at(g, 9, 14.5f),
                                 at(g, 13.4f, 15.6f), at(g, 14.5f, 19)},
                        false, color, width);
            canvas.stroke_ellipse(box(g, 14.6f, 7.6f, 4.8f, 4.8f), color, width);
            stroke_path(canvas, {at(g, 16, 15), at(g, 19, 16.4f), at(g, 20.5f, 19)}, false, color,
                        width);
            break;

        case Icon::Terminal:
            canvas.stroke_round(box(g, 3, 4, 18, 16), color, 3.0f * g.scale, width);
            stroke_path(canvas, {at(g, 7.5f, 10), at(g, 10, 12), at(g, 7.5f, 14)}, false, color,
                        width);
            stroke_path(canvas, {at(g, 13, 14), at(g, 16.5f, 14)}, false, color, width);
            break;

        case Icon::Crosshair:
            canvas.stroke_ellipse(box(g, 5.0f, 5.0f, 14.0f, 14.0f), color, width);
            stroke_path(canvas, {at(g, 12, 2.5f), at(g, 12, 8)}, false, color, width);
            stroke_path(canvas, {at(g, 12, 16), at(g, 12, 21.5f)}, false, color, width);
            stroke_path(canvas, {at(g, 2.5f, 12), at(g, 8, 12)}, false, color, width);
            stroke_path(canvas, {at(g, 16, 12), at(g, 21.5f, 12)}, false, color, width);
            break;

        case Icon::Layers:
            stroke_path(canvas, {at(g, 12, 4), at(g, 21, 8.5f), at(g, 12, 13), at(g, 3, 8.5f)}, true, color,
                        width);
            stroke_path(canvas, {at(g, 3, 12.5f), at(g, 12, 17), at(g, 21, 12.5f)}, false, color, width);
            stroke_path(canvas, {at(g, 3, 16.5f), at(g, 12, 21), at(g, 21, 16.5f)}, false, color, width);
            break;

        case Icon::Gear:
            // Ring with eight short teeth around a hub.
            canvas.stroke_ellipse(box(g, 6.5f, 6.5f, 11.0f, 11.0f), color, width);
            canvas.stroke_ellipse(box(g, 10.0f, 10.0f, 4.0f, 4.0f), color, width);
            for (int tooth = 0; tooth < 8; ++tooth) {
                const float angle = tooth * 0.785398f;
                const float cx = std::cos(angle);
                const float sy = std::sin(angle);
                stroke_path(canvas, {at(g, 12 + 5.5f * cx, 12 + 5.5f * sy), at(g, 12 + 8.5f * cx, 12 + 8.5f * sy)},
                            false, color, width);
            }
            break;

        case Icon::Power: {
            // Open ring with a bar through the gap.
            dx::Pt arc[13];
            for (int i = 0; i < 13; ++i) {
                const float a = -1.0472f + i * (5.2360f / 12.0f);  // from -60deg round to 240deg
                arc[i] = at(g, 12 + 8.0f * std::sin(a), 13 - 8.0f * std::cos(a));
            }
            canvas.polyline(arc, 13, false, color, width);
            stroke_path(canvas, {at(g, 12, 3.5f), at(g, 12, 12)}, false, color, width);
            break;
        }

        case Icon::Document:
            stroke_path(canvas, {at(g, 6, 3.5f), at(g, 14, 3.5f), at(g, 19, 8.5f), at(g, 19, 20.5f), at(g, 6, 20.5f)},
                        true, color, width);
            stroke_path(canvas, {at(g, 14, 3.5f), at(g, 14, 8.5f), at(g, 19, 8.5f)}, false, color, width);
            stroke_path(canvas, {at(g, 9, 13), at(g, 16, 13)}, false, color, width);
            stroke_path(canvas, {at(g, 9, 16.5f), at(g, 14, 16.5f)}, false, color, width);
            break;

        case Icon::Minimize:
            stroke_path(canvas, {at(g, 5, 12), at(g, 19, 12)}, false, color, width);
            break;

        case Icon::Close:
            stroke_path(canvas, {at(g, 6, 6), at(g, 18, 18)}, false, color, width);
            stroke_path(canvas, {at(g, 18, 6), at(g, 6, 18)}, false, color, width);
            break;

        case Icon::Copy:
            canvas.stroke_round(box(g, 9, 9, 11, 11), color, 2.0f * g.scale, width);
            stroke_path(canvas, {at(g, 5, 15), at(g, 5, 4), at(g, 15, 4)}, false, color, width);
            break;

        case Icon::Eye:
            stroke_path(canvas,
                        {at(g, 3, 12), at(g, 7, 7), at(g, 12, 6), at(g, 17, 7), at(g, 21, 12),
                         at(g, 17, 17), at(g, 12, 18), at(g, 7, 17)},
                        true, color, width);
            canvas.stroke_ellipse(box(g, 9.6f, 9.6f, 4.8f, 4.8f), color, width);
            break;

        case Icon::EyeOff:
            stroke_path(canvas,
                        {at(g, 3, 12), at(g, 7, 7), at(g, 12, 6), at(g, 17, 7), at(g, 21, 12),
                         at(g, 17, 17), at(g, 12, 18), at(g, 7, 17)},
                        true, color, width);
            stroke_path(canvas, {at(g, 4, 20), at(g, 20, 4)}, false, color, width);
            break;

        case Icon::Plus:
            stroke_path(canvas, {at(g, 12, 5), at(g, 12, 19)}, false, color, width);
            stroke_path(canvas, {at(g, 5, 12), at(g, 19, 12)}, false, color, width);
            break;

        case Icon::Minus:
            stroke_path(canvas, {at(g, 5, 12), at(g, 19, 12)}, false, color, width);
            break;

        case Icon::ArrowUp:
            stroke_path(canvas, {at(g, 12, 19), at(g, 12, 6)}, false, color, width);
            stroke_path(canvas, {at(g, 6, 11), at(g, 12, 5), at(g, 18, 11)}, false, color, width);
            break;

        case Icon::ArrowDown:
            stroke_path(canvas, {at(g, 12, 5), at(g, 12, 18)}, false, color, width);
            stroke_path(canvas, {at(g, 6, 13), at(g, 12, 19), at(g, 18, 13)}, false, color, width);
            break;

        case Icon::ChevronRight:
            stroke_path(canvas, {at(g, 9, 6), at(g, 15, 12), at(g, 9, 18)}, false, color, width);
            break;

        case Icon::ChevronLeft:
            stroke_path(canvas, {at(g, 15, 6), at(g, 9, 12), at(g, 15, 18)}, false, color, width);
            break;

        case Icon::Folder:
            stroke_path(canvas,
                        {at(g, 4, 19), at(g, 4, 6), at(g, 9, 6), at(g, 11, 8), at(g, 20, 8),
                         at(g, 20, 19)},
                        true, color, width);
            break;

        case Icon::Refresh:
            stroke_path(canvas,
                        {at(g, 20, 12), at(g, 19, 16), at(g, 15.5f, 18.6f), at(g, 11, 19),
                         at(g, 7, 17), at(g, 4.6f, 13.5f), at(g, 5, 9), at(g, 8, 6),
                         at(g, 12.5f, 5), at(g, 17, 6.6f), at(g, 19.5f, 10)},
                        false, color, width);
            stroke_path(canvas, {at(g, 15, 10), at(g, 20, 10), at(g, 20, 5)}, false, color, width);
            break;

        case Icon::Help:
            canvas.stroke_ellipse(box(g, 3.5f, 3.5f, 17.0f, 17.0f), color, width);
            stroke_path(canvas,
                        {at(g, 9.4f, 9.4f), at(g, 10.6f, 8.0f), at(g, 13.4f, 8.0f),
                         at(g, 14.6f, 9.6f), at(g, 13.4f, 11.6f), at(g, 12, 12.6f),
                         at(g, 12, 14.4f)},
                        false, color, width);
            canvas.fill_ellipse(box(g, 11.1f, 16.6f, 1.8f, 1.8f), color);
            break;

        case Icon::Play:
            stroke_path(canvas, {at(g, 7, 5), at(g, 19, 12), at(g, 7, 19)}, true, color, width);
            break;

        case Icon::Check:
            stroke_path(canvas, {at(g, 5, 12.5f), at(g, 10, 17.5f), at(g, 19, 7)}, false, color, width);
            break;

    }
}

void section_label(dx::Canvas& canvas, const RECT& bounds, const std::wstring& text) {
    canvas.text(bounds, text,
                dx::TextStyle{dx::Face::UiSemi, theme::kSizeSection, theme::kMuted,
                              theme::kTrackSection},
                dx::HAlign::Left, dx::VAlign::Middle);
}

void card(dx::Canvas& canvas, const RECT& bounds, float hover) {
    const COLORREF fill = theme::mix(theme::kSurface, theme::kSurfaceHi, hover);
    canvas.fill_round(bounds, fill, theme::kRadiusCard);
    // Only a faint outline, firming up under the cursor, so pages read as
    // soft surfaces rather than boxes. Drawn half a pixel in so it lands on
    // whole pixels.
    canvas.stroke_round(RECT{bounds.left, bounds.top, bounds.right - 1, bounds.bottom - 1},
                        theme::mix(theme::kBorder, theme::kRaisedHi, hover), theme::kRadiusCard, 1.0f,
                        0.45f + 0.55f * hover);
}

void toggle_at(dx::Canvas& canvas, const RECT& bounds, float t, bool hovered, bool disabled) {
    t = std::clamp(t, 0.0f, 1.0f);
    const float height = static_cast<float>(bounds.bottom - bounds.top);
    const float pad = std::max(2.0f, height * 0.14f);
    const float knob = height - pad * 2.0f;

    COLORREF track_off = hovered ? RGB(0x34, 0x39, 0x44) : theme::kTrackOff;
    COLORREF track_on = theme::accent();
    COLORREF knob_off = theme::kKnobOff;
    COLORREF knob_on = RGB(0xFF, 0xFF, 0xFF);
    if (disabled) {
        track_off = RGB(0x1E, 0x21, 0x28);
        track_on = theme::accent_dim();
        knob_off = theme::kDisabled;
        knob_on = theme::kMuted;
    }

    canvas.fill_round(bounds, theme::mix(track_off, track_on, t), theme::kRadiusPill);

    const float travel = static_cast<float>(bounds.right - bounds.left) - pad * 2.0f - knob;
    const float left = bounds.left + pad + travel * t;
    const RECT knob_rect{static_cast<LONG>(std::lround(left)),
                         static_cast<LONG>(std::lround(bounds.top + pad)),
                         static_cast<LONG>(std::lround(left + knob)),
                         static_cast<LONG>(std::lround(bounds.top + pad + knob))};
    canvas.fill_ellipse(knob_rect, theme::mix(knob_off, knob_on, t));
}

void toggle(dx::Canvas& canvas, const RECT& bounds, bool on, bool hovered, bool disabled) {
    toggle_at(canvas, bounds, on ? 1.0f : 0.0f, hovered, disabled);
}

namespace {

struct ButtonLook {
    COLORREF fill;
    float fill_alpha;
    COLORREF text;
    dx::Face face;
    bool outline;
};

ButtonLook button_look(ButtonKind kind, bool hovered) {
    switch (kind) {
        case ButtonKind::Primary:
            return {hovered ? theme::accent_bright() : theme::accent(), 1.0f, theme::on_accent(), dx::Face::UiSemi,
                    false};
        case ButtonKind::Disabled:
            return {theme::kSurface, 1.0f, theme::kFaint, dx::Face::UiMedium, true};
        case ButtonKind::Ghost:
            return {theme::kRaised, hovered ? 1.0f : 0.0f, hovered ? theme::kText : theme::kText2, dx::Face::UiMedium,
                    false};
        default:
            return {hovered ? theme::kRaisedHi : theme::kRaised, 1.0f, hovered ? theme::kText : RGB(0xC6, 0xCB, 0xD3),
                    dx::Face::UiMedium, true};
    }
}

}  // namespace

void button(dx::Canvas& canvas, const RECT& bounds, const std::wstring& label, ButtonKind kind,
            bool hovered) {
    const ButtonLook look = button_look(kind, hovered);
    if (look.fill_alpha > 0.0f) {
        canvas.fill_round(bounds, look.fill, theme::kRadiusButton, look.fill_alpha);
    }
    if (look.outline) {
        canvas.stroke_round(RECT{bounds.left, bounds.top, bounds.right - 1, bounds.bottom - 1},
                            hovered ? RGB(0x37, 0x3D, 0x49) : RGB(0x2C, 0x31, 0x3B), theme::kRadiusButton, 1.0f);
    }
    canvas.text(bounds, label, dx::TextStyle{look.face, theme::kSizeCaption + 0.5f, look.text},
                dx::HAlign::Center, dx::VAlign::Middle);
}

void icon_button(dx::Canvas& canvas, const RECT& bounds, Icon which, const std::wstring& label,
                 ButtonKind kind, bool hovered) {
    const ButtonLook look = button_look(kind, hovered);
    if (look.fill_alpha > 0.0f) {
        canvas.fill_round(bounds, look.fill, theme::kRadiusButton, look.fill_alpha);
    }
    if (look.outline) {
        canvas.stroke_round(RECT{bounds.left, bounds.top, bounds.right - 1, bounds.bottom - 1},
                            hovered ? RGB(0x37, 0x3D, 0x49) : RGB(0x2C, 0x31, 0x3B), theme::kRadiusButton, 1.0f);
    }
    const dx::TextStyle style{look.face, theme::kSizeCaption + 0.5f, look.text};
    const int text_w = label.empty() ? 0 : static_cast<int>(canvas.measure(label, style).cx);
    const int icon_size = 15;
    const int gap = label.empty() ? 0 : 7;
    const int total = icon_size + gap + text_w;
    const int left = bounds.left + ((bounds.right - bounds.left) - total) / 2;
    const int cy = (bounds.top + bounds.bottom) / 2;
    icon(canvas, RECT{left, cy - icon_size / 2, left + icon_size, cy - icon_size / 2 + icon_size}, which, look.text,
         1.6f);
    if (!label.empty()) {
        canvas.text(RECT{left + icon_size + gap, bounds.top, bounds.right, bounds.bottom}, label, style,
                    dx::HAlign::Left, dx::VAlign::Middle);
    }
}

void chip(dx::Canvas& canvas, const RECT& bounds, const std::wstring& label, bool accent) {
    if (accent) {
        canvas.fill_round(bounds, theme::accent(), theme::kRadiusChip, 0.16f);
        canvas.stroke_round(RECT{bounds.left, bounds.top, bounds.right - 1, bounds.bottom - 1}, theme::accent(),
                            theme::kRadiusChip, 1.0f, 0.7f);
    } else {
        canvas.fill_round(bounds, theme::kRaised, theme::kRadiusChip);
    }
    canvas.text(inset(bounds, 6, 0), label,
                dx::TextStyle{dx::Face::MonoMed, theme::kSizeCaption,
                              accent ? theme::accent_bright() : RGB(0xC6, 0xCB, 0xD3)},
                dx::HAlign::Center, dx::VAlign::Middle);
}

void segmented(dx::Canvas& canvas, const RECT& bounds, const std::vector<std::wstring>& options,
               int selected, int hovered) {
    canvas.fill_round(bounds, theme::kRaised, 9.0f);
    const int count = static_cast<int>(options.size());
    for (int i = 0; i < count; ++i) {
        const RECT cell = segment_rect(bounds, count, i);
        const bool is_selected = (i == selected);
        if (is_selected) {
            canvas.fill_round(cell, theme::kRaisedHi, theme::kRadiusChip);
            canvas.stroke_round(RECT{cell.left, cell.top, cell.right - 1, cell.bottom - 1}, theme::accent(),
                                theme::kRadiusChip, 1.0f, 0.55f);
        } else if (i == hovered) {
            canvas.fill_round(cell, theme::kRaisedHi, theme::kRadiusChip, 0.6f);
        }
        canvas.text(cell, options[static_cast<std::size_t>(i)],
                    dx::TextStyle{is_selected ? dx::Face::UiSemi : dx::Face::UiMedium, theme::kSizeCaption,
                                  is_selected ? theme::kText : theme::kText2},
                    dx::HAlign::Center, dx::VAlign::Middle);
    }
}

void slider(dx::Canvas& canvas, const RECT& bounds, double t, bool disabled) {
    const double clamped = std::clamp(t, 0.0, 1.0);
    const int cy = (bounds.top + bounds.bottom) / 2;
    const int knob = 14;
    const int track_left = bounds.left + knob / 2;
    const int track_right = bounds.right - knob / 2;
    const int span = std::max(1, track_right - track_left);
    const int filled = track_left + static_cast<int>(std::lround(clamped * span));

    const RECT track{track_left, cy - 2, track_right, cy + 2};
    canvas.fill_round(track, disabled ? RGB(0x1E, 0x21, 0x28) : theme::kTrackOff, theme::kRadiusPill);

    if (filled > track_left) {
        const RECT done{track_left, cy - 2, filled, cy + 2};
        canvas.fill_round(done, disabled ? theme::kDisabled : theme::accent(), theme::kRadiusPill);
    }

    const RECT knob_rect{filled - knob / 2, cy - knob / 2, filled + knob / 2, cy + knob / 2};
    if (!disabled) {
        canvas.fill_ellipse(RECT{knob_rect.left - 3, knob_rect.top - 3, knob_rect.right + 3, knob_rect.bottom + 3},
                            theme::accent(), 0.18f);
    }
    canvas.fill_ellipse(knob_rect, disabled ? theme::kFaint : RGB(0xFF, 0xFF, 0xFF));
}

void stepper(dx::Canvas& canvas, const RECT& bounds, const std::wstring& value,
             const std::wstring& unit) {
    canvas.fill_round(bounds, theme::kRaised, theme::kRadiusButton);

    const int cy = (bounds.top + bounds.bottom) / 2;
    const RECT minus{bounds.left + 6, cy - 6, bounds.left + 18, cy + 6};
    const RECT plus{bounds.right - 18, cy - 6, bounds.right - 6, cy + 6};
    icon(canvas, minus, Icon::Minus, theme::kText2, 2.0f);
    icon(canvas, plus, Icon::Plus, theme::kText2, 2.0f);

    const RECT text_area{bounds.left + 20, bounds.top, bounds.right - 20, bounds.bottom};
    const dx::TextStyle value_style{dx::Face::Mono, theme::kSizeCaption + 0.5f, theme::kText};
    if (unit.empty()) {
        canvas.text(text_area, value, value_style, dx::HAlign::Center, dx::VAlign::Middle);
        return;
    }

    // Value and unit are measured together so the pair stays optically centred
    // while the unit keeps its muted colour.
    const SIZE value_size = canvas.measure(value, value_style);
    const dx::TextStyle unit_style{dx::Face::Mono, theme::kSizeCaption + 0.5f, theme::kMuted};
    const SIZE unit_size = canvas.measure(unit, unit_style);
    const int total = value_size.cx + unit_size.cx;
    const int start = text_area.left + ((text_area.right - text_area.left) - total) / 2;

    canvas.text(RECT{start, text_area.top, start + value_size.cx, text_area.bottom}, value,
                value_style, dx::HAlign::Left, dx::VAlign::Middle);
    canvas.text(RECT{start + value_size.cx, text_area.top, text_area.right, text_area.bottom}, unit,
                unit_style, dx::HAlign::Left, dx::VAlign::Middle);
}

void status_dot(dx::Canvas& canvas, int cx, int cy, COLORREF color, float radius) {
    const auto r = static_cast<LONG>(std::lround(radius));
    canvas.fill_ellipse(RECT{cx - r, cy - r, cx + r, cy + r}, color);
}

void glow_dot(dx::Canvas& canvas, int cx, int cy, COLORREF color, float radius) {
    const auto r = static_cast<LONG>(std::lround(radius));
    canvas.fill_ellipse(RECT{cx - r * 2, cy - r * 2, cx + r * 2, cy + r * 2}, color, 0.16f);
    canvas.fill_ellipse(RECT{cx - r, cy - r, cx + r, cy + r}, color);
}

void avatar(dx::Canvas& canvas, const RECT& bounds, COLORREF fill) {
    canvas.fill_ellipse(bounds, fill);
}

RECT row_label(dx::Canvas& canvas, const RECT& row, const std::wstring& label,
               const std::wstring& caption) {
    const int left = row.left + theme::kCardPad;
    const dx::TextStyle label_style{dx::Face::UiMedium, theme::kSizeBody, theme::kText};
    const SIZE label_size = canvas.measure(label, label_style);
    canvas.text(RECT{left, row.top, left + label_size.cx, row.bottom}, label, label_style,
                dx::HAlign::Left, dx::VAlign::Middle);

    int cursor = left + label_size.cx;
    if (!caption.empty()) {
        cursor += theme::kSpace3;
        const dx::TextStyle caption_style{dx::Face::Ui, theme::kSizeCaption, theme::kMuted};
        const SIZE caption_size = canvas.measure(caption, caption_style);
        canvas.text(RECT{cursor, row.top, cursor + caption_size.cx, row.bottom}, caption,
                    caption_style, dx::HAlign::Left, dx::VAlign::Middle);
        cursor += caption_size.cx;
    }

    return RECT{cursor + theme::kSpace3, row.top, row.right - theme::kCardPad, row.bottom};
}

RECT segment_rect(const RECT& bounds, int count, int index) {
    if (count <= 0) {
        return bounds;
    }
    const int pad = 3;
    const int inner_left = bounds.left + pad;
    const int inner_right = bounds.right - pad;
    const int span = inner_right - inner_left;
    const int left = inner_left + (span * index) / count;
    const int right = inner_left + (span * (index + 1)) / count;
    return RECT{left, bounds.top + pad, right, bounds.bottom - pad};
}

int segment_hit(const RECT& bounds, int count, int x, int y) {
    if (y < bounds.top || y >= bounds.bottom) {
        return -1;
    }
    for (int i = 0; i < count; ++i) {
        const RECT cell = segment_rect(bounds, count, i);
        if (x >= cell.left && x < cell.right) {
            return i;
        }
    }
    return -1;
}

RECT toggle_rect(const RECT& row, int right_edge) {
    const int cy = (row.top + row.bottom) / 2;
    return RECT{right_edge - theme::kToggleWidth, cy - theme::kToggleHeight / 2, right_edge,
                cy + theme::kToggleHeight / 2};
}

double slider_value_at(const RECT& bounds, int x) {
    const int knob = 14;
    const int track_left = bounds.left + knob / 2;
    const int track_right = bounds.right - knob / 2;
    const int span = std::max(1, track_right - track_left);
    return std::clamp(static_cast<double>(x - track_left) / span, 0.0, 1.0);
}

// ---- motion ----------------------------------------------------------------

namespace anim {
namespace {

struct Track {
    float value = 0.0f;
    float target = 0.0f;
    std::chrono::steady_clock::time_point last{};
};

using Key = std::pair<const void*, std::uint64_t>;

std::map<Key, Track>& tracks() {
    static std::map<Key, Track> all;
    return all;
}

}  // namespace

float value(const void* owner, std::uint64_t id, float target, float ms) {
    const auto now = std::chrono::steady_clock::now();
    auto& all = tracks();
    auto [it, inserted] = all.try_emplace(Key{owner, id});
    Track& track = it->second;
    if (inserted) {
        track.value = target;
        track.target = target;
        track.last = now;
        return target;
    }
    track.target = target;
    const float dt = std::chrono::duration<float, std::milli>(now - track.last).count();
    track.last = now;
    if (track.value != target) {
        // Exponential approach: ~95% of the way there after `ms`.
        const float k = 1.0f - std::exp(-3.0f * std::max(0.0f, dt) / std::max(1.0f, ms));
        track.value += (target - track.value) * k;
        if (std::fabs(target - track.value) < 0.004f) {
            track.value = target;
        }
    }
    return track.value;
}

void set(const void* owner, std::uint64_t id, float current) {
    Track& track = tracks()[Key{owner, id}];
    track.value = current;
    track.target = current;
    track.last = std::chrono::steady_clock::now();
}

bool busy(const void* owner) {
    const auto& all = tracks();
    for (auto it = all.lower_bound(Key{owner, 0}); it != all.end() && it->first.first == owner; ++it) {
        if (it->second.value != it->second.target) {
            return true;
        }
    }
    return false;
}

void schedule(HWND hwnd, const void* owner) {
    if (hwnd != nullptr && busy(owner)) {
        SetTimer(hwnd, kTimerId, 15, nullptr);
    }
}

void tick(HWND hwnd) {
    KillTimer(hwnd, kTimerId);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void forget(const void* owner) {
    auto& all = tracks();
    auto it = all.lower_bound(Key{owner, 0});
    while (it != all.end() && it->first.first == owner) {
        it = all.erase(it);
    }
}

}  // namespace anim

}  // namespace vermillion::ui::widgets

namespace vermillion::ui::widgets {

namespace {

constexpr UINT_PTR kTipDelayTimer = 1;
constexpr int kTipMaxWidth = 320;
constexpr int kTipPadX = 12;
constexpr int kTipPadY = 9;
const wchar_t* const kTipClass = L"BobLimtHoverTip";

dx::TextStyle tip_style() {
    return dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kText};
}

}  // namespace

HoverTip::~HoverTip() {
    if (hwnd_ != nullptr && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
    }
}

void HoverTip::track(HWND owner, const std::wstring& text) {
    if (text == text_) {
        if (visible_) {
            place();  // follow the cursor
        }
        return;
    }
    text_ = text;
    if (hwnd_ != nullptr && !IsWindow(hwnd_)) {
        hwnd_ = nullptr;  // destroyed along with its owner
    }
    if (visible_) {
        visible_ = false;
        ShowWindow(hwnd_, SW_HIDE);
    }
    if (text_.empty()) {
        if (hwnd_ != nullptr) {
            KillTimer(hwnd_, kTipDelayTimer);
        }
        return;
    }
    if (hwnd_ == nullptr) {
        static bool registered = false;
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        if (!registered) {
            WNDCLASSW wc{};
            wc.lpfnWndProc = window_proc;
            wc.hInstance = instance;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kTipClass;
            registered = RegisterClassW(&wc) != 0;
        }
        // Layered + transparent: the tip never takes the mouse, so the window
        // underneath keeps its hover state.
        hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED |
                                    WS_EX_TRANSPARENT,
                                kTipClass, L"", WS_POPUP, 0, 0, 1, 1, GetAncestor(owner, GA_ROOT), nullptr,
                                instance, nullptr);
        if (hwnd_ == nullptr) {
            return;
        }
        SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA);
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }
    SetTimer(hwnd_, kTipDelayTimer, 450, nullptr);
}

void HoverTip::dismiss() {
    if (hwnd_ == nullptr || !IsWindow(hwnd_)) {
        return;
    }
    KillTimer(hwnd_, kTipDelayTimer);
    if (visible_) {
        visible_ = false;
        ShowWindow(hwnd_, SW_HIDE);
    }
}

void HoverTip::reset() {
    dismiss();
    text_.clear();
}

void HoverTip::show() {
    if (text_.empty() || !dx::init()) {
        return;
    }
    // Measure the wrapped text on a scratch DC.
    HDC screen = GetDC(nullptr);
    HDC scratch = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateCompatibleBitmap(screen, 1, 1);
    HGDIOBJ old = SelectObject(scratch, bitmap);
    int text_height = 0;
    int text_width = kTipMaxWidth - kTipPadX * 2;
    {
        dx::Canvas canvas(scratch, RECT{0, 0, 1, 1});
        if (canvas) {
            const int single = static_cast<int>(canvas.measure(text_, tip_style()).cx);
            text_width = std::min(text_width, single + 2);
            text_height = canvas.wrapped_height(text_, tip_style(), text_width);
        }
    }
    SelectObject(scratch, old);
    DeleteObject(bitmap);
    DeleteDC(scratch);
    ReleaseDC(nullptr, screen);
    if (text_height <= 0) {
        return;
    }
    size_ = SIZE{text_width + kTipPadX * 2, text_height + kTipPadY * 2};
    visible_ = true;
    place();
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void HoverTip::place() {
    POINT cursor{};
    GetCursorPos(&cursor);
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT& work = monitor.rcWork;
    int left = std::clamp(static_cast<int>(cursor.x) + 14, static_cast<int>(work.left) + 4,
                          std::max(static_cast<int>(work.left) + 4, static_cast<int>(work.right - 4 - size_.cx)));
    int top = cursor.y + 22;
    if (top + static_cast<int>(size_.cy) > static_cast<int>(work.bottom) - 4) {
        top = std::max(static_cast<int>(work.top) + 4, static_cast<int>(cursor.y - 12 - size_.cy));
    }
    SetWindowPos(hwnd_, HWND_TOPMOST, left, top, size_.cx, size_.cy, SWP_NOACTIVATE);
}

void HoverTip::paint() {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd_, &ps);
    RECT client{};
    GetClientRect(hwnd_, &client);
    if (dx::init()) {
        dx::Canvas canvas(dc, client);
        if (canvas) {
            canvas.clear(theme::kRaised);
            canvas.stroke_round(RECT{client.left, client.top, client.right - 1, client.bottom - 1},
                                RGB(0x34, 0x3A, 0x46), 0.0f);
            canvas.text_wrapped(RECT{kTipPadX, kTipPadY, client.right - kTipPadX, client.bottom - kTipPadY}, text_,
                                tip_style());
        }
    }
    EndPaint(hwnd_, &ps);
}

LRESULT CALLBACK HoverTip::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<HoverTip*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (message) {
    case WM_TIMER:
        KillTimer(hwnd, wparam);
        if (self != nullptr && !self->visible_) {
            self->show();
        }
        return 0;
    case WM_PAINT:
        if (self != nullptr) {
            self->paint();
            return 0;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCDESTROY:
        if (self != nullptr && self->hwnd_ == hwnd) {
            self->hwnd_ = nullptr;
            self->visible_ = false;
        }
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

}  // namespace vermillion::ui::widgets
