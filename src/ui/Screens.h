#pragma once

// Shared chrome for the popup screens (Settings, Preferences, Keybinds, Swaps,
// Sessions, AHK Manager). Each window keeps its own HWND; this only gives them
// the redesign's shell so they read as one system with the main window.

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <string>
#include <vector>

#include "ui/Dx.h"
#include "ui/Theme.h"

namespace vermillion::ui::popup {

// Height of the action strip at the top of a page (AHK scripts' buttons).
inline constexpr int kTitlebar = 40;
inline constexpr int kPad = 14;
inline constexpr float kWindowRadius = 12.0f;

// Window ground plus the titlebar: mark, title, and a close button.
// Window ground plus the titlebar. When the view is embedded in the main
// window the titlebar is skipped: the shell already provides it.
void shell(dx::Canvas& canvas, const RECT& client, const std::wstring& title, POINT hover,
           bool embedded_view = false);
// True when this window is hosted as a view inside the main window.
[[nodiscard]] bool embedded(HWND hwnd);

[[nodiscard]] RECT close_rect(const RECT& client);
// Action buttons run right to left from just left of the close button.
[[nodiscard]] RECT action_rect(const RECT& client, int slot, int width = 84);
// The content region of a page. Pages are embedded under the main window's
// header, so this starts near the top.
[[nodiscard]] RECT body(const RECT& client);
// The content region below a page's action strip (see action_rect).
[[nodiscard]] RECT body_below_actions(const RECT& client);

// A titled card. Returns the region inside it, below the label.
RECT card(dx::Canvas& canvas, const RECT& bounds, const std::wstring& label);

// The inner region a titled card hands back, without drawing anything. Click
// handling uses this so it matches what card() returned during paint.
[[nodiscard]] RECT card_body_for_hit(const RECT& bounds);

// Stacked groups of rows: a tiny label, then a card holding N rows separated by
// hairlines. Paint and hit-testing both derive geometry from these so a control
// is always clickable exactly where it was drawn.
struct ListMetrics {
    int label_h = 16;
    int row_h = 32;
    int gap = 8;
};

[[nodiscard]] RECT group_label_rect(const RECT& area, const std::vector<int>& counts, int group,
                                    ListMetrics metrics = {});
[[nodiscard]] RECT group_card_rect(const RECT& area, const std::vector<int>& counts, int group,
                                   ListMetrics metrics = {});
[[nodiscard]] RECT row_rect(const RECT& area, const std::vector<int>& counts, int group, int row,
                            ListMetrics metrics = {});
[[nodiscard]] int list_height(const std::vector<int>& counts, ListMetrics metrics = {});
// Draws every group card plus its label and row hairlines; callers then fill in
// each row's content.
void draw_group_cards(dx::Canvas& canvas, const RECT& area, const std::vector<int>& counts,
                      const std::vector<std::wstring>& labels, ListMetrics metrics = {});

// Footer status text (e.g. "Saved"), right-aligned.
void footer(dx::Canvas& canvas, const RECT& client, const std::wstring& text, COLORREF color);

}  // namespace vermillion::ui::popup
