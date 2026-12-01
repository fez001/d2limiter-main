#pragma once

// A scrolling list of grouped setting rows, shared by the Modules, Overlay and
// Settings pages. A page rebuilds its rows from Config on every paint and click,
// then paint, hover and hit-testing all read the same placed rects, so a
// control is always clickable exactly where it was drawn.

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <string>
#include <vector>

#include "ui/Dx.h"

namespace vermillion::ui::settings_list {

enum class Kind {
    Group,      // section label; the rows after it share one card
    Toggle,     // on/off switch on the right
    Number,     // value chip on the right (click to type)
    Segmented,  // segmented picker on the right
    Buttons,    // one or more buttons on the right
    Slider,     // track on the right with `value` printed after it
    Caption,    // muted wrapped text across the whole row
    Custom      // the page paints inside the row itself
};

struct Row {
    Kind kind = Kind::Toggle;
    int id = 0;  // page-defined action id
    std::wstring label;
    std::wstring caption;  // muted text after the label
    bool on = false;       // Toggle state
    bool disabled = false;
    std::wstring value;  // Number chip text / Slider readout
    bool editing = false;  // Number: live text edit
    std::vector<std::wstring> options;  // Segmented / Buttons labels
    int selected = -1;                  // Segmented
    std::vector<bool> option_on;        // Buttons: primary styling per button
    double fraction = 0.0;              // Slider position, 0..1
    int height = 0;                     // 0 = the kind's default height
    int control_width = 0;              // Number chip width, 0 = default
    std::wstring hint;                  // hover tooltip for the whole row
};

struct Hit {
    int row = -1;   // index into the rows, -1 for none
    int part = -1;  // Segmented / Buttons option, -1 for the row itself
};

// Row rects in client coordinates, scrolled by `scroll`. `content_height` is
// the unscrolled height of the whole list.
[[nodiscard]] std::vector<RECT> place(const std::vector<Row>& rows, const RECT& area, int scroll,
                                      int* content_height = nullptr);

// The control inside a row (part = option index for Segmented / Buttons).
[[nodiscard]] RECT control_rect(const Row& row, const RECT& rect, int part = -1);

// `anim_owner` (usually the page) enables hover fades and sliding switches;
// the page then calls widgets::anim::schedule() after painting.
void paint(dx::Canvas& canvas, const std::vector<Row>& rows, const std::vector<RECT>& rects,
           const RECT& clip, POINT cursor, const void* anim_owner = nullptr);

// Rows outside `clip` (scrolled out of view) never hit.
[[nodiscard]] Hit hit(const std::vector<Row>& rows, const std::vector<RECT>& rects, const RECT& clip,
                      int x, int y);

// 0..1 along a Slider row's track.
[[nodiscard]] double slider_fraction(const Row& row, const RECT& rect, int x);

[[nodiscard]] int max_scroll(int content_height, const RECT& area);
void paint_scrollbar(dx::Canvas& canvas, const RECT& area, int scroll, int content_height);

}  // namespace vermillion::ui::settings_list
