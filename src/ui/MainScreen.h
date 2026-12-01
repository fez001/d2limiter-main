#pragma once

// Layout geometry for the main window: one slim top bar (page title, the
// icon-only navigation and the window buttons) over the content area, which
// holds either the dashboard (painted by the main window) or a page's child
// window. Paint and hit-testing both read these, so a control can never be
// drawn somewhere a click will not find it.

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include "ui/Theme.h"

namespace vermillion::ui::layout {

inline constexpr int kWindowWidth = 880;
inline constexpr int kWindowHeight = 600;
inline constexpr int kHeader = theme::kTitlebarHeight;

// Pages. These ids are stable (other code opens pages by them); the order the
// top bar shows them in is kNavOrder.
inline constexpr int kViewHome = 0;  // dashboard, painted by the main window
inline constexpr int kViewModules = 1;
inline constexpr int kViewBinds = 2;
inline constexpr int kViewSwaps = 3;
inline constexpr int kViewOverlay = 4;
inline constexpr int kViewCrosshair = 5;
inline constexpr int kViewSettings = 6;
inline constexpr int kViewScripts = 7;
inline constexpr int kViewCount = 8;

inline constexpr int kNavOrder[kViewCount] = {kViewHome,  kViewModules, kViewBinds,     kViewSettings,
                                              kViewSwaps, kViewOverlay, kViewCrosshair, kViewScripts};
// The dashboard's shortcut icons: every page but the dashboard, in nav order.
inline constexpr int kShortcutCount = kViewCount - 1;

// Where a page's child window goes.
[[nodiscard]] RECT view_area(const RECT& client);
// The dashboard's content region.
[[nodiscard]] RECT content_area(const RECT& client);
// Top-bar icon for a page.
[[nodiscard]] RECT nav_item(const RECT& client, int view);
// Top-bar tools left of the window buttons: 0 = overlay on/off, 1 = launch.
[[nodiscard]] RECT tool_button(const RECT& client, int slot);
// slot 0 = close, 1 = minimize (right to left).
[[nodiscard]] RECT window_button(const RECT& client, int slot);

struct Dashboard {
    RECT status{};          // limiter strip
    RECT checkbox{};        // the limiter tick box
    RECT limiter_toggle{};  // tick box plus its title: the whole thing clicks
    RECT shortcuts{};     // row of page shortcuts
    RECT panel{};         // Destiny 2 card: calendar + info
    RECT calendar{};      // left part of the panel
    RECT info{};          // right part of the panel
};
[[nodiscard]] Dashboard dashboard(const RECT& client);
[[nodiscard]] RECT shortcut_rect(const Dashboard& d, int index);
// "Add Bungie ID" button shown in the info column without a Bungie ID.
[[nodiscard]] RECT bungie_button(const Dashboard& d);

// Calendar geometry for one month. Weekdays run Monday first.
struct Calendar {
    int year = 0;
    int month = 0;          // 1..12
    int first_column = 0;   // column of the 1st (0 = Monday)
    int days = 0;
    int left = 0;
    int top = 0;
    int cell = 0;
    int gap = 5;
    RECT title{};           // "November 2026"
    RECT prev{};
    RECT next{};
};
// `month_offset`: 0 = this month, -1 = last month, ...
[[nodiscard]] Calendar calendar(const Dashboard& d, int month_offset);
[[nodiscard]] RECT calendar_cell(const Calendar& c, int day);
// 1..days under the point, else 0.
[[nodiscard]] int calendar_day_at(const Calendar& c, int x, int y);
// The calendar can step back this many months (the clear history covers them).
inline constexpr int kCalendarMonthsBack = 2;

}  // namespace vermillion::ui::layout
