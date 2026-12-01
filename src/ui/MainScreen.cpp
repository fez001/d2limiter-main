#include "ui/MainScreen.h"

#include "bungie/ClearTracker.h"
#include "input/ControllerInput.h"
#include "log/PacketLog.h"
#include "ui/Binds.h"
#include "ui/OverlayUi.h"
#include "ui/Widgets.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

namespace vermillion::ui {

// ---- layout ------------------------------------------------------------------

namespace layout {
namespace {

constexpr int kNavSize = theme::kNavItem;
constexpr int kNavGap = 4;
constexpr int kBarButtonWidth = 32;
constexpr int kBarButtonHeight = 30;

constexpr int kStatusHeight = 56;
constexpr int kShortcutHeight = 68;
constexpr int kShortcutGap = 8;
constexpr int kSectionGap = 16;
constexpr int kPanelPad = 16;
constexpr int kCalendarHead = 50;  // title row + weekday letters above the grid
constexpr int kCalendarGap = 5;

int nav_index(int view) {
    for (int i = 0; i < kViewCount; ++i) {
        if (kNavOrder[i] == view) {
            return i;
        }
    }
    return 0;
}

// Monday-first column for a day index (days since 1970-01-01, a Thursday).
int monday_column(int days) {
    return ((days + 3) % 7 + 7) % 7;
}

int days_in_month(int year, int month) {
    static const int table[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) {
        return 29;
    }
    return table[(month - 1) % 12];
}

// Square cell size that fits six week rows into the calendar's height.
int calendar_cell_size(int area_top, int area_bottom) {
    const int grid = (area_bottom - (area_top + kCalendarHead)) - 5 * kCalendarGap;
    return std::clamp(grid / 6, 22, 48);
}

}  // namespace

RECT view_area(const RECT& client) {
    return RECT{8, kHeader + 2, client.right - 8, client.bottom - 8};
}

RECT content_area(const RECT& client) {
    return RECT{22, kHeader + 10, client.right - 22, client.bottom - 18};
}

RECT nav_item(const RECT& client, int view) {
    const int total = kViewCount * kNavSize + (kViewCount - 1) * kNavGap;
    const int left = (static_cast<int>(client.right - client.left) - total) / 2 + nav_index(view) * (kNavSize + kNavGap);
    const int top = (kHeader - kNavSize) / 2;
    return RECT{left, top, left + kNavSize, top + kNavSize};
}

RECT window_button(const RECT& client, int slot) {
    const int right = client.right - 10 - slot * (kBarButtonWidth + 4);
    const int top = (kHeader - kBarButtonHeight) / 2;
    return RECT{right - kBarButtonWidth, top, right, top + kBarButtonHeight};
}

RECT tool_button(const RECT& client, int slot) {
    // A short divider separates the tools from the window buttons.
    const RECT minimize = window_button(client, 1);
    const int right = minimize.left - 17 - slot * (kBarButtonWidth + 4);
    const int top = (kHeader - kBarButtonHeight) / 2;
    return RECT{right - kBarButtonWidth, top, right, top + kBarButtonHeight};
}

Dashboard dashboard(const RECT& client) {
    const RECT a = content_area(client);
    Dashboard d;
    d.status = RECT{a.left, a.top, a.right, a.top + kStatusHeight};
    // The box sits level with the title line; the status line runs under both.
    d.checkbox = RECT{a.left + 2, a.top + 8, a.left + 24, a.top + 30};
    d.limiter_toggle = RECT{a.left - 4, a.top + 2, a.left + 34 + 170, a.top + 34};
    d.shortcuts = RECT{a.left, d.status.bottom + kSectionGap, a.right, d.status.bottom + kSectionGap + kShortcutHeight};
    d.panel = RECT{a.left, d.shortcuts.bottom + kSectionGap, a.right, std::max<int>(a.bottom, d.shortcuts.bottom + 260)};

    // The calendar is exactly as wide as its grid; the info column takes the rest.
    const int top = d.panel.top + 14;
    const int bottom = d.panel.bottom - 14;
    const int cell = calendar_cell_size(top, bottom);
    const int width = 7 * cell + 6 * kCalendarGap;
    d.calendar = RECT{d.panel.left + kPanelPad, top, d.panel.left + kPanelPad + width, bottom};
    d.info = RECT{d.calendar.right + 2 * kPanelPad + 1, top, d.panel.right - kPanelPad - 4, bottom};
    return d;
}

RECT shortcut_rect(const Dashboard& d, int index) {
    const int span = d.shortcuts.right - d.shortcuts.left;
    const int width = (span - kShortcutGap * (kShortcutCount - 1)) / kShortcutCount;
    const int left = d.shortcuts.left + index * (width + kShortcutGap);
    // The last tile absorbs the rounding so the row ends flush.
    const int right = index == kShortcutCount - 1 ? d.shortcuts.right : left + width;
    return RECT{left, d.shortcuts.top, right, d.shortcuts.bottom};
}

RECT bungie_button(const Dashboard& d) {
    return RECT{d.info.left, d.info.top + 92, d.info.left + 132, d.info.top + 92 + 28};
}

Calendar calendar(const Dashboard& d, int month_offset) {
    Calendar c;
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    int year = local.tm_year + 1900;
    int month = local.tm_mon + 1 + month_offset;
    while (month < 1) {
        month += 12;
        --year;
    }
    while (month > 12) {
        month -= 12;
        ++year;
    }
    c.year = year;
    c.month = month;
    c.first_column = monday_column(bungie::days_from_civil(year, static_cast<unsigned>(month), 1));
    c.days = days_in_month(year, month);

    const RECT& a = d.calendar;
    c.gap = kCalendarGap;
    c.cell = calendar_cell_size(a.top, a.bottom);
    c.left = a.left;
    c.top = a.top + kCalendarHead;
    const int grid_right = c.left + 7 * c.cell + 6 * c.gap;
    c.next = RECT{grid_right - 26, a.top - 2, grid_right, a.top + 24};
    c.prev = RECT{c.next.left - 30, c.next.top, c.next.left - 4, c.next.bottom};
    c.title = RECT{a.left, a.top, c.prev.left - 8, a.top + 22};
    return c;
}

RECT calendar_cell(const Calendar& c, int day) {
    const int index = c.first_column + day - 1;
    const int x = c.left + (index % 7) * (c.cell + c.gap);
    const int y = c.top + (index / 7) * (c.cell + c.gap);
    return RECT{x, y, x + c.cell, y + c.cell};
}

int calendar_day_at(const Calendar& c, int x, int y) {
    for (int day = 1; day <= c.days; ++day) {
        const RECT cell = calendar_cell(c, day);
        if (x >= cell.left && x < cell.right && y >= cell.top && y < cell.bottom) {
            return day;
        }
    }
    return 0;
}

}  // namespace layout

// ---- painting --------------------------------------------------------------

namespace {

using widgets::Icon;

struct Page {
    Icon icon;
    const wchar_t* title;
    const wchar_t* hint;
};

// Indexed by view id (layout::kView*).
constexpr std::array<Page, layout::kViewCount> kPages{{
    {Icon::Home, L"Dashboard", L"Dashboard: the limiter switch, your clears calendar and shortcuts to every page."},
    {Icon::Sliders, L"Modules", L"Modules: buffering, auto untick, load manipulation, Witness Buttons, FPS Cap, dialogue "
                               L"skip and reinject."},
    {Icon::Keyboard, L"Binds", L"Binds: the keys and controller combos that tick each module."},
    {Icon::Swap, L"Swaps", L"Swaps: swap profiles and the Skip profile."},
    {Icon::Layers, L"Overlay", L"Overlay: what the in-game overlay shows and how it looks."},
    {Icon::Crosshair, L"Crosshair", L"Crosshair: an on-screen crosshair."},
    {Icon::Gear, L"Settings", L"Settings: Bungie ID, timers, bind behaviour and the packet log."},
    {Icon::Terminal, L"Scripts", L"Scripts: start and stop AutoHotkey scripts."},
}};

const wchar_t* const kMonthNames[12] = {L"January", L"February", L"March",     L"April",   L"May",      L"June",
                                        L"July",    L"August",   L"September", L"October", L"November", L"December"};
const wchar_t* const kMonthShort[12] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
                                        L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
const wchar_t* const kWeekdayShort[7] = {L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat", L"Sun"};

// Hover target ids (see MainWindow::hover_target).
enum Target : int {
    kTargetNone = -1,
    kTargetNav = 100,       // + view
    kTargetShortcut = 200,  // + view
    kTargetClose = 300,
    kTargetMinimize,
    kTargetOverlay,
    kTargetLaunch,
    kTargetSwitch,
    kTargetBungie,
    kTargetPrevMonth,
    kTargetNextMonth,
    kTargetDay = 400,  // + day of month
};

// Animation ids (per MainWindow).
constexpr std::uint64_t kAnimNavX = 1;
constexpr std::uint64_t kAnimLimiter = 2;
constexpr std::uint64_t kAnimReveal = 4;  // dashboard entrance
constexpr std::uint64_t kAnimRipple = 5;  // outline spreading from the tick box
constexpr std::uint64_t kAnimMonth = 6;   // calendar month change
constexpr std::uint64_t kAnimBoxHover = 7;
constexpr std::uint64_t kAnimNavHover = 0x100;       // + view
constexpr std::uint64_t kAnimShortcutHover = 0x200;  // + view
constexpr std::uint64_t kAnimDayHover = 0x300;       // + day
constexpr std::uint64_t kAnimToolHover = 0x400;      // + slot
constexpr std::uint64_t kAnimNavLit = 0x600;         // + view
constexpr std::uint64_t kAnimChip = 0x500;           // + bind action

bool hit(const RECT& r, int x, int y) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

bool hit(const RECT& r, POINT p) {
    return hit(r, p.x, p.y);
}

RECT shifted(const RECT& r, int dy) {
    return RECT{r.left, r.top + dy, r.right, r.bottom + dy};
}

RECT grown(const RECT& r, int by) {
    return RECT{r.left - by, r.top - by, r.right + by, r.bottom + by};
}

// Ease-out cubic.
float ease(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    const float u = 1.0f - t;
    return 1.0f - u * u * u;
}

// One section's slice of a shared 0..1 progress: starts at `delay`, takes `span`.
float stage(float progress, float delay, float span) {
    return ease((progress - delay) / std::max(0.01f, span));
}

// Pixels a section still has to rise while it fades in.
int rise(float p) {
    return static_cast<int>(std::lround((1.0f - p) * 10.0f));
}

std::wstring widen_utf8(const std::string& value) {
    if (value.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(std::max(0, size)), L'\0');
    if (size > 0) {
        MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), size);
    }
    return out;
}

// "1:15:02" / "12:40" style clock.
std::wstring clock_text(long long ms) {
    if (ms < 0) {
        ms = 0;
    }
    const long long total_s = ms / 1000;
    const long long h = total_s / 3600;
    const long long m = (total_s / 60) % 60;
    const long long s = total_s % 60;
    wchar_t buffer[32];
    if (h > 0) {
        std::swprintf(buffer, 32, L"%lld:%02lld:%02lld", h, m, s);
    } else {
        std::swprintf(buffer, 32, L"%lld:%02lld", m, s);
    }
    return buffer;
}

void center_icon(dx::Canvas& canvas, const RECT& box, Icon which, int size, COLORREF color, float width = 1.6f,
                 int dy = 0) {
    const int cx = (box.left + box.right) / 2;
    const int cy = (box.top + box.bottom) / 2 + dy;
    widgets::icon(canvas, RECT{cx - size / 2, cy - size / 2, cx - size / 2 + size, cy - size / 2 + size}, which, color,
                  width);
}

int today_index() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    return bungie::days_from_civil(local.tm_year + 1900, static_cast<unsigned>(local.tm_mon + 1),
                                   static_cast<unsigned>(local.tm_mday));
}

bungie::DayClears clears_on(const bungie::ClearSnapshot& snapshot, int year, int month, int day) {
    if (!snapshot.history) {
        return {};
    }
    const auto it = snapshot.history->find(
        bungie::days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)));
    return it == snapshot.history->end() ? bungie::DayClears{} : it->second;
}

// Calendar ramp: empty, then four accent steps so a heavy day stands out.
COLORREF day_fill(int count) {
    if (count <= 0) {
        return theme::kRailOn;
    }
    if (count == 1) {
        return theme::accent_dim();
    }
    if (count <= 3) {
        return theme::mix(theme::kWindow, theme::accent(), 0.58f);
    }
    if (count <= 5) {
        return theme::accent();
    }
    return theme::accent_bright();
}

}  // namespace

void MainWindow::paint_shell(dx::Canvas& canvas, const RECT& client) {
    // The accent is user-configurable and the overlay may not have applied
    // its settings yet, so take it straight from config.
    const std::uint32_t rgb = config_.overlay_ui.accent_rgb;
    theme::set_accent(RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF));

    if (active_view_ != layout::kViewHome && view_hwnd(active_view_) == nullptr) {
        active_view_ = layout::kViewHome;
    }

    canvas.clear(theme::kWindow);
    if (active_view_ == layout::kViewHome) {
        draw_dashboard(canvas, client);
    }
    draw_topbar(canvas, client);
    painted_view_ = active_view_;

    // A faint outline around the whole window keeps its edge on dark desktops.
    canvas.stroke_round(RECT{client.left, client.top, client.right - 1, client.bottom - 1}, theme::kBorder,
                        theme::kRadiusWindow, 1.0f);
    widgets::anim::schedule(hwnd_, this);
}

void MainWindow::draw_topbar(dx::Canvas& canvas, const RECT& client) {
    canvas.fill_rect(RECT{0, 0, client.right, layout::kHeader}, theme::kTopbar);
    canvas.line(0.0f, static_cast<float>(layout::kHeader) - 0.5f, static_cast<float>(client.right),
                static_cast<float>(layout::kHeader) - 0.5f, theme::kHairline, 1.0f, 0.8f);

    // Mark and the current page's name.
    const int mark_top = (layout::kHeader - 26) / 2;
    const RECT mark{14, mark_top, 40, mark_top + 26};
    center_icon(canvas, mark, Icon::Mark, 17, theme::accent(), 1.9f);
    const RECT first_nav = layout::nav_item(client, layout::kNavOrder[0]);
    const auto& page = kPages[static_cast<std::size_t>(std::clamp(active_view_, 0, layout::kViewCount - 1))];
    canvas.text(RECT{48, 0, first_nav.left - 12, layout::kHeader}, page.title,
                dx::TextStyle{dx::Face::UiSemi, theme::kSizePage, theme::kText});

    // Navigation: plain icons. The current page is lit in the accent with a
    // short underline that glides between icons.
    const RECT active = layout::nav_item(client, active_view_);
    const float bar_x = widgets::anim::value(this, kAnimNavX, static_cast<float>((active.left + active.right) / 2),
                                             220.0f);
    canvas.fill_round(RECT{static_cast<LONG>(std::lround(bar_x)) - 8, layout::kHeader - 5,
                           static_cast<LONG>(std::lround(bar_x)) + 8, layout::kHeader - 2},
                      theme::accent(), theme::kRadiusPill);
    for (const int view : layout::kNavOrder) {
        const RECT item = layout::nav_item(client, view);
        const bool is_active = view == active_view_;
        const float h = widgets::anim::value(this, kAnimNavHover + static_cast<std::uint64_t>(view),
                                             hit(item, hover_point_) && !is_active ? 1.0f : 0.0f, 120.0f);
        const float lit = widgets::anim::value(this, kAnimNavLit + static_cast<std::uint64_t>(view),
                                               is_active ? 1.0f : 0.0f, 200.0f);
        const COLORREF color =
            theme::mix(theme::mix(theme::kMuted, theme::kText, h), theme::accent_bright(), lit);
        center_icon(canvas, item, kPages[static_cast<std::size_t>(view)].icon, 19, color, 1.6f,
                    -static_cast<int>(std::lround(h * 1.5f)));
    }

    // Tools: overlay on/off and the game launcher, then the window buttons.
    for (int slot = 0; slot < 2; ++slot) {
        const RECT button = layout::tool_button(client, slot);
        const float h = widgets::anim::value(this, kAnimToolHover + static_cast<std::uint64_t>(slot),
                                             hit(button, hover_point_) ? 1.0f : 0.0f, 120.0f);
        if (slot == 0) {
            center_icon(canvas, button, overlay_visible_ ? Icon::Eye : Icon::EyeOff, 17,
                        overlay_visible_ ? theme::mix(theme::accent(), theme::accent_bright(), h)
                                         : theme::mix(theme::kMuted, theme::kText, h));
        } else {
            center_icon(canvas, button, Icon::Play, 15, theme::mix(theme::kText2, theme::kText, h));
        }
    }
    const RECT minimize = layout::window_button(client, 1);
    const float divider_x = static_cast<float>(minimize.left) - 8.5f;
    canvas.line(divider_x, 18.0f, divider_x, static_cast<float>(layout::kHeader - 18), theme::kBorder, 1.0f);

    for (int slot = 0; slot < 2; ++slot) {
        const RECT button = layout::window_button(client, slot);
        const float h = widgets::anim::value(this, kAnimToolHover + 2 + static_cast<std::uint64_t>(slot),
                                             hit(button, hover_point_) ? 1.0f : 0.0f, 120.0f);
        const COLORREF hot = slot == 0 ? theme::kDanger : theme::kText;
        center_icon(canvas, button, slot == 0 ? Icon::Close : Icon::Minimize, 13, theme::mix(theme::kText2, hot, h),
                    1.7f);
    }
}

void MainWindow::draw_dashboard(dx::Canvas& canvas, const RECT& client) {
    // Coming back to the dashboard replays its entrance.
    if (painted_view_ != layout::kViewHome) {
        widgets::anim::set(this, kAnimReveal, 0.0f);
    }
    if (month_offset_ != painted_month_offset_) {
        widgets::anim::set(this, kAnimMonth, 0.0f);
        painted_month_offset_ = month_offset_;
    }
    if (config_.interception_active != painted_limiter_on_) {
        // A change seen on the dashboard fires the ripple; a change made on
        // another page (or the very first paint) just records the state.
        if (painted_view_ == layout::kViewHome) {
            widgets::anim::set(this, kAnimRipple, 0.0f);
        }
        painted_limiter_on_ = config_.interception_active;
    }

    const float reveal = widgets::anim::value(this, kAnimReveal, 1.0f, 520.0f);
    const layout::Dashboard d = layout::dashboard(client);
    draw_status(canvas, d, reveal);
    draw_shortcuts(canvas, d, reveal);
    draw_panel(canvas, d, reveal);
}

void MainWindow::draw_status(dx::Canvas& canvas, const layout::Dashboard& base, float reveal) {
    const float p = stage(reveal, 0.0f, 0.5f);
    const int dy = rise(p);
    const RECT strip = shifted(base.status, dy);
    const RECT box = shifted(base.checkbox, dy);

    const bool on = config_.interception_active;
    const bool backend = manager_.live_backend_running();
    const float t = widgets::anim::value(this, kAnimLimiter, on ? 1.0f : 0.0f, 220.0f);
    const float ripple = widgets::anim::value(this, kAnimRipple, 1.0f, 650.0f);
    const float hover = widgets::anim::value(this, kAnimBoxHover,
                                             backend && hit(base.limiter_toggle, hover_point_) ? 1.0f : 0.0f, 120.0f);

    // Tick box: fills with the accent and draws its tick in when switched
    // on; a soft outline spreads from it after every change.
    if (ripple < 0.995f) {
        const int spread = 2 + static_cast<int>(std::lround(ripple * 12.0f));
        canvas.stroke_round(grown(box, spread), on ? theme::accent() : theme::kMuted, 6.0f + spread * 0.5f, 1.5f,
                            0.55f * (1.0f - ripple) * p);
    }
    if (t > 0.01f) {
        canvas.fill_round(grown(box, 4), theme::accent(), 9.0f, 0.10f * t * p);
    }
    const COLORREF empty = theme::mix(theme::kRaised, theme::kRaisedHi, hover);
    canvas.fill_round(box, theme::mix(empty, theme::accent(), t), 6.0f, p);
    if (t < 0.99f) {
        canvas.stroke_round(RECT{box.left, box.top, box.right - 1, box.bottom - 1},
                            !backend ? theme::kDisabled : theme::mix(theme::kFaint, theme::kText2, hover), 6.0f, 1.5f,
                            (1.0f - t) * p);
    }
    if (t > 0.01f) {
        // The tick draws itself along its two strokes as t runs 0..1.
        const float w = static_cast<float>(box.right - box.left);
        const float ox = static_cast<float>(box.left);
        const float oy = static_cast<float>(box.top);
        const dx::Pt a{ox + w * 0.25f, oy + w * 0.52f};
        const dx::Pt b{ox + w * 0.43f, oy + w * 0.70f};
        const dx::Pt c{ox + w * 0.76f, oy + w * 0.31f};
        const float first = std::hypot(b.x - a.x, b.y - a.y);
        const float second = std::hypot(c.x - b.x, c.y - b.y);
        const float drawn = ease(t) * (first + second);
        dx::Pt points[3] = {a, b, c};
        std::size_t count = 3;
        if (drawn <= first) {
            const float f = drawn / first;
            points[1] = dx::Pt{a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f};
            count = 2;
        } else {
            const float f = (drawn - first) / second;
            points[2] = dx::Pt{b.x + (c.x - b.x) * f, b.y + (c.y - b.y) * f};
        }
        canvas.polyline(points, count, false, theme::on_accent(), 2.2f, p);
    }

    // Title and one status line.
    const int text_left = box.right + 12;
    const std::wstring title = !backend ? L"WinDivert stopped" : on ? L"Limiter on" : L"Limiter off";
    dx::TextStyle title_style{dx::Face::UiSemi, theme::kSizeTitle + 2.0f, theme::kText};
    title_style.alpha = p;
    canvas.text(RECT{text_left, strip.top + 8, strip.right, strip.top + 30}, title, title_style);

    struct Status {
        std::wstring label;
        COLORREF color;
    };
    std::vector<Status> statuses;
    auto& pad = pad::input();
    if (!backend) {
        statuses.push_back({L"Restart BobLimt as administrator", theme::kDanger});
    } else {
        if (!on) {
            statuses.push_back({L"Ports and Game Pause locked", theme::kWarning});
        }
        statuses.push_back({L"WinDivert running", theme::kSuccess});
    }
    statuses.push_back({!config_.controller_binds_enabled ? L"Controller off"
                        : pad.connected()                 ? L"Controller connected"
                                                          : L"No controller",
                        !config_.controller_binds_enabled ? theme::kFaint
                        : pad.connected()                 ? theme::kSuccess
                                                          : theme::kWarning});
    statuses.push_back({config_.packet_log_enabled ? L"Packet log on" : L"Packet log off",
                        config_.packet_log_enabled ? theme::accent() : theme::kFaint});

    dx::TextStyle status_style{dx::Face::UiMedium, theme::kSizeCaption, theme::kMuted};
    status_style.alpha = p;
    int x = text_left;
    const int status_y = strip.top + 31;
    int status_right = text_left;
    for (const auto& status : statuses) {
        const int width = static_cast<int>(canvas.measure(status.label, status_style).cx);
        if (x + 12 + width > strip.right - 160) {
            break;
        }
        canvas.fill_ellipse(RECT{x, status_y + 6, x + 6, status_y + 12}, status.color, p);
        canvas.text(RECT{x + 11, status_y, x + 12 + width + 2, status_y + 18}, status.label, status_style);
        x += 12 + width + 16;
        status_right = x;
    }

    // Ticked modules as small pills, right to left before the switch. A pill
    // fades in when its module ticks and out when it unticks.
    struct Pill {
        std::wstring label;
        float alpha;
    };
    std::vector<Pill> pills;
    for (int i = 0; i < binds::kActionCount; ++i) {
        const auto& entry = binds::info(i);
        if (!entry.port) {
            continue;
        }
        const float a = widgets::anim::value(this, kAnimChip + static_cast<std::uint64_t>(i),
                                             action_active(entry.action) ? 1.0f : 0.0f, 180.0f);
        if (a > 0.02f) {
            pills.push_back({binds::short_name(entry.action), a});
        }
    }
    const dx::TextStyle pill_text{dx::Face::MonoMed, theme::kSizeCaption - 0.5f, theme::accent_bright()};
    const int title_right = text_left + static_cast<int>(canvas.measure(title, title_style).cx);
    const int min_left = std::max(title_right, status_right) + 12;
    int right = strip.right;
    const int cy = (strip.top + strip.bottom) / 2;
    int hidden = 0;
    for (auto it = pills.rbegin(); it != pills.rend(); ++it) {
        const int width = static_cast<int>(canvas.measure(it->label, pill_text).cx) + 18;
        if (right - width < min_left + 40) {
            ++hidden;
            continue;
        }
        const RECT box{right - width, cy - 11, right, cy + 11};
        canvas.fill_round(box, theme::accent(), theme::kRadiusPill, 0.15f * it->alpha * p);
        dx::TextStyle style = pill_text;
        style.alpha = it->alpha * p;
        canvas.text(box, it->label, style, dx::HAlign::Center);
        right = box.left - 6;
    }
    if (hidden > 0) {
        dx::TextStyle more{dx::Face::MonoMed, theme::kSizeCaption - 0.5f, theme::kMuted};
        more.alpha = p;
        canvas.text(RECT{right - 30, cy - 11, right, cy + 11}, L"+" + std::to_wstring(hidden), more,
                    dx::HAlign::Right);
    } else if (pills.empty() && on && backend) {
        dx::TextStyle none{dx::Face::Ui, theme::kSizeCaption, theme::kFaint};
        none.alpha = p;
        canvas.text(RECT{min_left, cy - 10, right, cy + 10}, L"Nothing ticked", none, dx::HAlign::Right);
    }

    if (p < 0.999f) {
        canvas.fill_rect(grown(strip, 12), theme::kWindow, 1.0f - p);
    }
}

void MainWindow::draw_shortcuts(dx::Canvas& canvas, const layout::Dashboard& d, float reveal) {
    for (int i = 0; i < layout::kShortcutCount; ++i) {
        const int view = layout::kNavOrder[i + 1];
        const auto& page = kPages[static_cast<std::size_t>(view)];
        const float p = stage(reveal, 0.10f + 0.045f * static_cast<float>(i), 0.45f);
        const RECT base = layout::shortcut_rect(d, i);
        const RECT rect = shifted(base, rise(p));
        const float h = widgets::anim::value(this, kAnimShortcutHover + static_cast<std::uint64_t>(view),
                                             hit(base, hover_point_) ? 1.0f : 0.0f, 140.0f);

        // No box: the icon brightens to the accent and lifts, with a faint
        // round glow behind it, and the name lights up.
        const int lift = static_cast<int>(std::lround(h * 3.0f));
        const RECT glyph{rect.left, rect.top + 8 - lift, rect.right, rect.top + 38 - lift};
        if (h > 0.01f) {
            const int cx = (glyph.left + glyph.right) / 2;
            const int cy = (glyph.top + glyph.bottom) / 2;
            canvas.fill_ellipse(RECT{cx - 22, cy - 22, cx + 22, cy + 22}, theme::accent(), 0.08f * h * p);
        }
        center_icon(canvas, glyph, page.icon, 24, theme::mix(theme::kText2, theme::accent_bright(), h), 1.7f);
        dx::TextStyle name{dx::Face::UiMedium, theme::kSizeCaption, theme::mix(theme::kMuted, theme::kText, h)};
        name.alpha = p;
        canvas.text(RECT{rect.left + 4, rect.top + 44, rect.right - 4, rect.top + 62}, page.title, name,
                    dx::HAlign::Center);

        // A dot on pages whose feature is switched on.
        const bool lit = (view == layout::kViewOverlay && overlay_visible_) ||
                         (view == layout::kViewCrosshair && config_.crosshair_enabled) ||
                         (view == layout::kViewBinds && config_.controller_binds_enabled);
        if (lit) {
            const int cx = (rect.left + rect.right) / 2;
            widgets::glow_dot(canvas, cx + 18, rect.top + 10 - lift, theme::accent(), 2.5f);
        }
        if (p < 0.999f) {
            canvas.fill_rect(grown(rect, 4), theme::kWindow, 1.0f - p);
        }
    }
}

void MainWindow::draw_panel(dx::Canvas& canvas, const layout::Dashboard& base, float reveal) {
    const float p = stage(reveal, 0.28f, 0.6f);
    const int dy = rise(p);
    layout::Dashboard d = base;
    d.panel = shifted(base.panel, dy);
    d.calendar = shifted(base.calendar, dy);
    d.info = shifted(base.info, dy);

    widgets::card(canvas, d.panel);
    const float divider_x = static_cast<float>(d.calendar.right + 16) + 0.5f;
    canvas.line(divider_x, static_cast<float>(d.panel.top + 18), divider_x, static_cast<float>(d.panel.bottom - 18),
                theme::kHairline, 1.0f);
    draw_calendar(canvas, d);
    draw_destiny_info(canvas, d);

    if (p < 0.999f) {
        canvas.fill_rect(grown(d.panel, 4), theme::kWindow, 1.0f - p);
    }
}

void MainWindow::draw_calendar(dx::Canvas& canvas, const layout::Dashboard& d) {
    const layout::Calendar c = layout::calendar(d, month_offset_);
    const auto snapshot = clear_tracker_.snapshot();
    const bool has_id = !config_.bungie_id.empty();

    // Title: month and that month's total.
    int month_total = 0;
    for (int day = 1; day <= c.days; ++day) {
        const auto day_clears = clears_on(snapshot, c.year, c.month, day);
        month_total += day_clears.raid + day_clears.dungeon;
    }
    const std::wstring title = std::wstring(kMonthNames[(c.month - 1) % 12]) + L" " + std::to_wstring(c.year);
    const dx::TextStyle title_style{dx::Face::UiSemi, theme::kSizeHeading, theme::kText};
    canvas.text(c.title, title, title_style);
    std::wstring note;
    if (!has_id) {
        note = L"clears";
    } else if (!snapshot.history) {
        note = snapshot.loading || snapshot.configured ? L"loading\x2026" : L"";
    } else {
        note = std::to_wstring(month_total) + (month_total == 1 ? L" clear" : L" clears");
    }
    const int note_left = c.title.left + static_cast<int>(canvas.measure(title, title_style).cx) + 8;
    canvas.text(RECT{note_left, c.title.top, c.title.right, c.title.bottom}, note,
                dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted});

    // Month arrows.
    const bool can_prev = month_offset_ > -layout::kCalendarMonthsBack;
    const bool can_next = month_offset_ < 0;
    const auto arrow = [&](const RECT& r, bool enabled, Icon which) {
        const bool hovered = enabled && hit(r, hover_point_);
        if (hovered) {
            canvas.fill_round(r, theme::kRaised, theme::kRadiusButton);
        }
        center_icon(canvas, r, which, 14,
                    !enabled ? theme::kDisabled : hovered ? theme::kText : theme::kText2, 1.8f);
    };
    arrow(c.prev, can_prev, Icon::ChevronLeft);
    arrow(c.next, can_next, Icon::ChevronRight);

    // Weekday letters.
    const wchar_t* letters[7] = {L"M", L"T", L"W", L"T", L"F", L"S", L"S"};
    for (int i = 0; i < 7; ++i) {
        const int x = c.left + i * (c.cell + c.gap);
        canvas.text(RECT{x, c.top - 19, x + c.cell, c.top - 5}, letters[i],
                    dx::TextStyle{dx::Face::UiMedium, theme::kSizeTiny, theme::kFaint}, dx::HAlign::Center);
    }

    // Days. A month change cascades the cells in from the top-left.
    const float month_in = widgets::anim::value(this, kAnimMonth, 1.0f, 460.0f);
    const int today = today_index();
    for (int day = 1; day <= c.days; ++day) {
        const int index = c.first_column + day - 1;
        const float q = stage(month_in, 0.5f * static_cast<float>(index) / 41.0f, 0.5f);
        const RECT cell = shifted(layout::calendar_cell(c, day), static_cast<int>(std::lround((1.0f - q) * 6.0f)));
        const int key = bungie::days_from_civil(c.year, static_cast<unsigned>(c.month), static_cast<unsigned>(day));
        const auto day_clears = clears_on(snapshot, c.year, c.month, day);
        const int count = day_clears.raid + day_clears.dungeon;
        const bool future = key > today;
        const float h = widgets::anim::value(this, kAnimDayHover + static_cast<std::uint64_t>(day),
                                             hit(layout::calendar_cell(c, day), hover_point_) ? 1.0f : 0.0f, 110.0f);

        canvas.fill_round(cell, day_fill(count), 6.0f, (future ? 0.35f : 1.0f) * q);
        if (h > 0.01f) {
            canvas.stroke_round(RECT{cell.left, cell.top, cell.right - 1, cell.bottom - 1}, theme::kText2, 6.0f,
                                1.0f, 0.7f * h * q);
        }
        if (key == today) {
            canvas.stroke_round(RECT{cell.left, cell.top, cell.right - 1, cell.bottom - 1}, theme::accent_bright(),
                                6.0f, 1.5f, q);
        }
        const bool bright = count >= 4;
        dx::TextStyle number{dx::Face::MonoMed, theme::kSizeTiny,
                             bright ? theme::on_accent() : count > 0 ? theme::kText2 : theme::kFaint};
        number.alpha = q * (bright ? 0.85f : 1.0f) * (future ? 0.6f : 1.0f);
        canvas.text(RECT{cell.left + 5, cell.top + 3, cell.right - 3, cell.top + 16}, std::to_wstring(day), number,
                    dx::HAlign::Left, dx::VAlign::Top);
        if (count > 0 && c.cell >= 34) {
            dx::TextStyle tally{dx::Face::UiSemi, theme::kSizeCaption, bright ? theme::on_accent() : theme::kText};
            tally.alpha = q;
            canvas.text(RECT{cell.left, cell.bottom - 20, cell.right - 6, cell.bottom - 4}, std::to_wstring(count),
                        tally, dx::HAlign::Right);
        }
    }
}

void MainWindow::draw_destiny_info(dx::Canvas& canvas, const layout::Dashboard& d) {
    const RECT& a = d.info;
    widgets::section_label(canvas, RECT{a.left, a.top, a.right, a.top + 16}, L"DESTINY 2");

    if (config_.bungie_id.empty()) {
        canvas.text_wrapped(RECT{a.left, a.top + 28, a.right, a.top + 84},
                            L"Add your Bungie ID to fill in the calendar, see today's clears and what you're playing. "
                            L"The limiter works without it.",
                            dx::TextStyle{dx::Face::Ui, theme::kSizeCaption + 0.5f, theme::kText2});
        const RECT button = layout::bungie_button(d);
        widgets::button(canvas, button, L"Add Bungie ID", widgets::ButtonKind::Primary,
                        hit(layout::bungie_button(d), hover_point_));
        return;
    }

    const auto clears = clear_tracker_.snapshot();
    const auto presence = presence_tracker_.snapshot();
    const layout::Calendar c = layout::calendar(d, month_offset_);

    std::wstring player = !clears.player.empty() ? clears.player : widen_utf8(config_.bungie_id);
    canvas.text(RECT{a.left, a.top + 20, a.right, a.top + 42}, player,
                dx::TextStyle{dx::Face::UiSemi, theme::kSizeTitle + 1.0f, theme::kText});

    // Three numbers: today's raids and dungeons, and the shown month's total.
    int month_total = 0;
    for (int day = 1; day <= c.days; ++day) {
        const auto day_clears = clears_on(clears, c.year, c.month, day);
        month_total += day_clears.raid + day_clears.dungeon;
    }
    const std::wstring month_label =
        month_offset_ == 0 ? std::wstring(L"this month") : L"in " + std::wstring(kMonthShort[(c.month - 1) % 12]);
    struct Stat {
        int value;
        bool known;
        std::wstring label;
    };
    const Stat stats[3] = {
        {clears.raid_clears, clears.ok && clears.raid_clears >= 0, L"raids today"},
        {clears.dungeon_clears, clears.ok && clears.dungeon_clears >= 0, L"dungeons today"},
        {month_total, clears.history != nullptr, month_label},
    };
    const int column = (a.right - a.left) / 3;
    for (int i = 0; i < 3; ++i) {
        const int left = a.left + i * column;
        canvas.text(RECT{left, a.top + 54, left + column, a.top + 84},
                    stats[i].known ? std::to_wstring(stats[i].value) : std::wstring(L"\x2013"),
                    dx::TextStyle{dx::Face::UiSemi, 24.0f, theme::kText});
        canvas.text(RECT{left, a.top + 84, left + column, a.top + 100}, stats[i].label,
                    dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted});
    }

    canvas.hairline(a.left, a.right, a.top + 116);

    // What you're doing now.
    widgets::section_label(canvas, RECT{a.left, a.top + 128, a.right, a.top + 144}, L"NOW");
    std::wstring activity;
    std::wstring elapsed;
    COLORREF dot = theme::kFaint;
    if (presence.in_activity && !presence.activity.empty()) {
        activity = presence.activity;
        elapsed = clock_text(std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now() - presence.activity_started)
                                 .count());
        dot = theme::kSuccess;
    } else if (clears.loading || presence.loading) {
        activity = L"Connecting to Bungie\x2026";
    } else if (!clears.ok && !clears.status.empty()) {
        activity = clears.status;
        dot = theme::kWarning;
    } else {
        activity = presence.status.empty() ? std::wstring(L"Not in an activity") : presence.status;
    }
    const int now_y = a.top + 150;
    if (dot == theme::kSuccess) {
        widgets::glow_dot(canvas, a.left + 4, now_y + 10, dot, 3.0f);
    } else {
        widgets::status_dot(canvas, a.left + 4, now_y + 10, dot, 3.0f);
    }
    const dx::TextStyle elapsed_style{dx::Face::MonoMed, theme::kSizeBody, theme::kText2};
    const int elapsed_width = elapsed.empty() ? 0 : static_cast<int>(canvas.measure(elapsed, elapsed_style).cx) + 12;
    canvas.text(RECT{a.left + 16, now_y, a.right - elapsed_width, now_y + 20}, activity,
                dx::TextStyle{dx::Face::UiMedium, theme::kSizeBody, theme::kText});
    if (!elapsed.empty()) {
        canvas.text(RECT{a.right - elapsed_width, now_y, a.right, now_y + 20}, elapsed, elapsed_style,
                    dx::HAlign::Right);
    }

    // Fireteam, one name per row while there is room.
    if (presence.members && !presence.members->empty() && presence.in_activity) {
        int y = now_y + 32;
        widgets::section_label(canvas, RECT{a.left, y, a.right, y + 16}, L"FIRETEAM");
        y += 22;
        const int count = static_cast<int>(presence.members->size());
        for (int i = 0; i < count; ++i) {
            if (y + 22 > a.bottom) {
                canvas.text(RECT{a.left + 22, y - 2, a.right, y + 16},
                            L"+" + std::to_wstring(count - i) + L" more",
                            dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted});
                break;
            }
            const std::wstring& name = (*presence.members)[static_cast<std::size_t>(i)].name;
            const auto hash = name.find(L'#');
            const std::wstring shown = hash == std::wstring::npos ? name : name.substr(0, hash);
            canvas.fill_ellipse(RECT{a.left, y + 2, a.left + 14, y + 16}, theme::mix(theme::kRaisedHi, theme::accent(), 0.25f));
            canvas.text(RECT{a.left + 22, y, a.right, y + 18}, shown,
                        dx::TextStyle{dx::Face::Ui, theme::kSizeBody, theme::kText2});
            y += 22;
        }
    }
}

// ---- input ----------------------------------------------------------------

bool MainWindow::is_drag_area(const RECT& client, int x, int y) const {
    if (y < 0 || y >= layout::kHeader) {
        return false;
    }
    for (int slot = 0; slot < 2; ++slot) {
        if (hit(layout::window_button(client, slot), x, y) || hit(layout::tool_button(client, slot), x, y)) {
            return false;
        }
    }
    for (const int view : layout::kNavOrder) {
        if (hit(layout::nav_item(client, view), x, y)) {
            return false;
        }
    }
    return true;
}

int MainWindow::hover_target(int x, int y) const {
    RECT client{};
    GetClientRect(hwnd_, &client);
    if (hit(layout::window_button(client, 0), x, y)) return kTargetClose;
    if (hit(layout::window_button(client, 1), x, y)) return kTargetMinimize;
    if (hit(layout::tool_button(client, 0), x, y)) return kTargetOverlay;
    if (hit(layout::tool_button(client, 1), x, y)) return kTargetLaunch;
    for (const int view : layout::kNavOrder) {
        if (hit(layout::nav_item(client, view), x, y)) return kTargetNav + view;
    }
    if (active_view_ != layout::kViewHome) {
        return kTargetNone;
    }
    const layout::Dashboard d = layout::dashboard(client);
    if (hit(d.limiter_toggle, x, y)) return kTargetSwitch;
    for (int i = 0; i < layout::kShortcutCount; ++i) {
        if (hit(layout::shortcut_rect(d, i), x, y)) return kTargetShortcut + layout::kNavOrder[i + 1];
    }
    if (config_.bungie_id.empty() && hit(layout::bungie_button(d), x, y)) return kTargetBungie;
    const layout::Calendar c = layout::calendar(d, month_offset_);
    if (hit(c.prev, x, y)) return kTargetPrevMonth;
    if (hit(c.next, x, y)) return kTargetNextMonth;
    if (const int day = layout::calendar_day_at(c, x, y)) return kTargetDay + day;
    return kTargetNone;
}

std::wstring MainWindow::hint_at(int x, int y) const {
    const int target = hover_target(x, y);
    switch (target) {
        case kTargetClose: return L"Close BobLimt.";
        case kTargetMinimize: return L"Minimize to the tray. Binds keep working.";
        case kTargetOverlay:
            return overlay_visible_ ? L"Overlay is showing. Click to hide it (modules keep working)."
                                    : L"Overlay is hidden. Click to show it.";
        case kTargetLaunch: return L"Launch Destiny 2.";
        case kTargetSwitch:
            return config_.interception_active
                       ? L"Turn the limiter off: every port unticks, Game Pause resumes the game, and their binds stop "
                         L"working."
                       : L"Turn the limiter on so binds can tick ports and Game Pause.";
        case kTargetPrevMonth:
            return month_offset_ > -layout::kCalendarMonthsBack ? L"Previous month." : L"Clears go back three months.";
        case kTargetNextMonth: return month_offset_ < 0 ? L"Next month." : std::wstring{};
        default: break;
    }
    if (target >= kTargetNav && target < kTargetNav + layout::kViewCount) {
        return kPages[static_cast<std::size_t>(target - kTargetNav)].hint;
    }
    if (target >= kTargetShortcut && target < kTargetShortcut + layout::kViewCount) {
        return kPages[static_cast<std::size_t>(target - kTargetShortcut)].hint;
    }
    if (target > kTargetDay && target <= kTargetDay + 31) {
        RECT client{};
        GetClientRect(hwnd_, &client);
        const layout::Calendar c = layout::calendar(layout::dashboard(client), month_offset_);
        const int day = target - kTargetDay;
        const int key = bungie::days_from_civil(c.year, static_cast<unsigned>(c.month), static_cast<unsigned>(day));
        std::wstring text = std::wstring(kWeekdayShort[(c.first_column + day - 1) % 7]) + L" " + std::to_wstring(day) +
                            L" " + kMonthShort[(c.month - 1) % 12] + L": ";
        if (config_.bungie_id.empty()) {
            return text + L"add your Bungie ID in Settings to see clears.";
        }
        if (key > today_index()) {
            return {};
        }
        const auto snapshot = clear_tracker_.snapshot();
        if (!snapshot.history) {
            return text + L"still loading.";
        }
        const auto day_clears = clears_on(snapshot, c.year, c.month, day);
        if (day_clears.raid + day_clears.dungeon == 0) {
            return text + L"no clears.";
        }
        text += std::to_wstring(day_clears.raid) + (day_clears.raid == 1 ? L" raid, " : L" raids, ");
        text += std::to_wstring(day_clears.dungeon) + (day_clears.dungeon == 1 ? L" dungeon." : L" dungeons.");
        return text;
    }
    return {};
}

bool MainWindow::on_click_shell(int x, int y) {
    const int target = hover_target(x, y);
    switch (target) {
        case kTargetClose:
            DestroyWindow(hwnd_);
            return true;
        case kTargetMinimize:
            minimize_to_tray();
            return true;
        case kTargetOverlay:
            toggle_overlay_visible();
            return true;
        case kTargetLaunch:
            launch_destiny();
            return true;
        case kTargetSwitch:
            if (manager_.live_backend_running()) {
                set_limiter_active(!config_.interception_active);
            }
            return true;
        case kTargetBungie:
            open_view(layout::kViewSettings);
            return true;
        case kTargetPrevMonth:
            if (month_offset_ > -layout::kCalendarMonthsBack) {
                --month_offset_;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case kTargetNextMonth:
            if (month_offset_ < 0) {
                ++month_offset_;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        default:
            break;
    }
    if (target >= kTargetNav && target < kTargetNav + layout::kViewCount) {
        open_view(target - kTargetNav);
        return true;
    }
    if (target >= kTargetShortcut && target < kTargetShortcut + layout::kViewCount) {
        open_view(target - kTargetShortcut);
        return true;
    }
    return false;
}

}  // namespace vermillion::ui
