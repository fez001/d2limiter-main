#include "ui/OverlayUi.h"
#include "app/Version.h"
#include "input/ControllerInput.h"
#include "core/Tuning.h"
#include "log/PacketLog.h"
#include "run/SwapFrameTiming.h"
#include "resource.h"
#include "ui/MainScreen.h"
#include "ui/Screens.h"
#include "system/Win32Automation.h"

#include <CommDlg.h>
#include <objbase.h>
#include <objidl.h>
#include <gdiplus.h>
#include <wincodec.h>
#include <Shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <cwchar>
#include <cwctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

namespace vermillion::ui {

namespace {

constexpr COLORREF kTransparentKey = RGB(1, 2, 3);
// Asks the main window to show a view (wparam = layout::kView*).
constexpr UINT kMainOpenViewMsg = WM_APP + 0x79;
// Posted by the keyboard hook and the controller reader when a key or button
// changes, so binds run at once instead of on the next 50ms timer tick.
constexpr UINT kHotkeyWakeMsg = WM_APP + 0x7A;
constexpr UINT_PTR kOverlayTimerId = 1;
constexpr UINT kOverlayFastTimerMs = 33;
constexpr UINT kOverlayActiveTimerMs = 250;
constexpr UINT kOverlayIdleTimerMs = 1000;
// While the network monitor is visible we refresh a bit faster so the UL/DL
// numbers stay lively even outside an instance.
constexpr UINT kOverlayNetTimerMs = 500;
constexpr int kNetMonitorMinWidth = 132;
constexpr int kNetMonitorMinHeight = 76;
constexpr int kFirstInputMinWidth = 88;
constexpr int kFirstInputMinHeight = 34;
constexpr wchar_t kUiFontFace[] = L"Maple Mono";
constexpr wchar_t kSoftFontFace[] = L"Segoe UI";
constexpr COLORREF kOverlayFill = RGB(5, 5, 7);
constexpr COLORREF kOverlayStroke = RGB(156, 158, 170);

// User-chosen shared UI styling from Settings. Refreshed by
// OverlayWindow::set_settings whenever settings change.
COLORREF g_ui_accent = RGB(80, 230, 135);
int g_panel_opacity = 100;

COLORREF scale_color(COLORREF color, double factor) {
    const auto channel = [factor](int value) {
        return static_cast<int>(std::clamp(value * factor, 0.0, 255.0));
    };
    return RGB(channel(GetRValue(color)), channel(GetGValue(color)), channel(GetBValue(color)));
}

// Linear blend from a toward b by t (0..1). Used for accent-tinted surfaces.
COLORREF blend(COLORREF a, COLORREF b, double t) {
    const auto mix = [t](int x, int y) {
        return static_cast<int>(std::clamp(x + (y - x) * t, 0.0, 255.0));
    };
    return RGB(mix(GetRValue(a), GetRValue(b)),
               mix(GetGValue(a), GetGValue(b)),
               mix(GetBValue(a), GetBValue(b)));
}
constexpr int kToastWidth = 248;
constexpr int kToastHeight = 62;
constexpr int kToastMargin = 18;

constexpr int kIdShowTimer = 1001;
constexpr int kIdColor = 1002;
constexpr int kIdModeAlways = 1003;
constexpr int kIdModePopup = 1004;
constexpr int kIdModeRegion = 1005;
constexpr int kIdRegionX = 1010;
constexpr int kIdRegionY = 1011;
constexpr int kIdRegionW = 1012;
constexpr int kIdRegionH = 1013;
constexpr int kIdApply = 1020;
constexpr int kIdSave = 1021;

RECT swap_profile_tab_rect(int index) {
    if (index == config::kShipSkipSwapProfileIndex) {
        return {252, 12, 310, 40};
    }
    return {16 + index * 46, 12, 56 + index * 46, 40};
}

COLORREF color_from_rgb(std::uint32_t rgb) {
    return RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
}

std::uint32_t rgb_from_color(COLORREF color) {
    return (static_cast<std::uint32_t>(GetRValue(color)) << 16) |
           (static_cast<std::uint32_t>(GetGValue(color)) << 8) |
           static_cast<std::uint32_t>(GetBValue(color));
}

std::wstring widen(const std::string& value) {
    if (value.empty()) {
        return {};
    }

    const int size = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
    if (size <= 0) {
        return L"?";
    }

    std::wstring result(static_cast<std::size_t>(size - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, result.data(), size);
    return result;
}

std::string narrow_utf8(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }

    const int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }

    std::string result(static_cast<std::size_t>(size - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, result.data(), size, nullptr, nullptr);
    return result;
}

std::filesystem::path executable_directory() {
    std::wstring buffer(MAX_PATH, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    while (length == buffer.size()) {
        buffer.resize(buffer.size() * 2);
        length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    }
    buffer.resize(length);
    return std::filesystem::path(buffer).parent_path();
}

void load_private_ui_font() {
    static bool loaded = false;
    if (loaded) {
        return;
    }
    loaded = true;

    const auto exe_dir = executable_directory();
    const std::array<std::filesystem::path, 4> candidates{
        exe_dir / L"MapleMono-Bold.ttf",
        exe_dir / L"assets" / L"MapleMono-Bold.ttf",
        std::filesystem::current_path() / L"assets" / L"MapleMono-Bold.ttf",
        std::filesystem::current_path() / L"MapleMono-Bold.ttf"
    };
    for (const auto& path : candidates) {
        if (std::filesystem::exists(path)) {
            AddFontResourceExW(path.c_str(), FR_PRIVATE, nullptr);
            return;
        }
    }
}

HFONT make_font_face(const wchar_t* face, int points, int weight) {
    load_private_ui_font();
    HDC dc = GetDC(nullptr);
    const int height = -MulDiv(points, GetDeviceCaps(dc, LOGPIXELSY), 72);
    ReleaseDC(nullptr, dc);
    return CreateFontW(height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       VARIABLE_PITCH, face);
}

// App windows use Segoe UI for a softer look; the in-game overlay keeps the
// Maple Mono brand font (see cached_font).
HFONT make_font(int points, int weight = FW_NORMAL) {
    return make_font_face(kSoftFontFace, points, weight);
}

// Returns a font owned by a process-lifetime cache. Intended for the overlay paint
// path, which previously created and destroyed GDI font objects on every frame.
// The returned handle is shared and must never be passed to DeleteObject.
HFONT cached_font(int points, int weight) {
    static std::unordered_map<int, HFONT> cache;
    const int key = (points << 16) | (weight & 0xFFFF);
    const auto found = cache.find(key);
    if (found != cache.end()) {
        return found->second;
    }
    HFONT font = make_font_face(kUiFontFace, points, weight);
    cache.emplace(key, font);
    return font;
}

class BufferedPaint {
public:
    explicit BufferedPaint(HWND hwnd) : hwnd_(hwnd), window_dc_(BeginPaint(hwnd_, &paint_)) {
        GetClientRect(hwnd_, &client_);
        const int width = std::max(1L, client_.right - client_.left);
        const int height = std::max(1L, client_.bottom - client_.top);
        memory_dc_ = CreateCompatibleDC(window_dc_);
        bitmap_ = CreateCompatibleBitmap(window_dc_, width, height);
        old_bitmap_ = SelectObject(memory_dc_, bitmap_);
        SetBkMode(memory_dc_, TRANSPARENT);
    }

    ~BufferedPaint() {
        const int width = std::max(1L, client_.right - client_.left);
        const int height = std::max(1L, client_.bottom - client_.top);
        BitBlt(window_dc_, 0, 0, width, height, memory_dc_, 0, 0, SRCCOPY);
        SelectObject(memory_dc_, old_bitmap_);
        DeleteObject(bitmap_);
        DeleteDC(memory_dc_);
        EndPaint(hwnd_, &paint_);
    }

    [[nodiscard]] HDC dc() const {
        return memory_dc_;
    }

    [[nodiscard]] RECT client() const {
        return client_;
    }

private:
    HWND hwnd_ = nullptr;
    PAINTSTRUCT paint_{};
    RECT client_{};
    HDC window_dc_ = nullptr;
    HDC memory_dc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HGDIOBJ old_bitmap_ = nullptr;
};

void set_int(HWND hwnd, int id, int value) {
    SetDlgItemInt(hwnd, id, static_cast<UINT>(value), TRUE);
}

int get_int(HWND hwnd, int id, int fallback) {
    BOOL translated = FALSE;
    const auto value = GetDlgItemInt(hwnd, id, &translated, TRUE);
    return translated ? static_cast<int>(value) : fallback;
}

void set_checked(HWND hwnd, int id, bool checked) {
    SendDlgItemMessageW(hwnd, id, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
}

bool checked(HWND hwnd, int id) {
    return SendDlgItemMessageW(hwnd, id, BM_GETCHECK, 0, 0) == BST_CHECKED;
}

HMENU menu_id(int id) {
    return reinterpret_cast<HMENU>(static_cast<INT_PTR>(id));
}

void ensure_gdiplus();

void overlay_fill_round(HDC dc, RECT rect, COLORREF color, int radius, int opacity_override = -1) {
    const int opacity = std::clamp(opacity_override >= 0 ? opacity_override : g_panel_opacity, 35, 100);
    if (color != kTransparentKey && opacity < 100) {
        ensure_gdiplus();
        Gdiplus::Graphics graphics(dc);
        graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

        const Gdiplus::REAL left = static_cast<Gdiplus::REAL>(rect.left);
        const Gdiplus::REAL top = static_cast<Gdiplus::REAL>(rect.top);
        const Gdiplus::REAL width = static_cast<Gdiplus::REAL>(rect.right - rect.left);
        const Gdiplus::REAL height = static_cast<Gdiplus::REAL>(rect.bottom - rect.top);
        const Gdiplus::REAL diameter = static_cast<Gdiplus::REAL>(std::max(0, radius * 2));

        Gdiplus::GraphicsPath path;
        if (diameter > 0.0f) {
            path.AddArc(left, top, diameter, diameter, 180.0f, 90.0f);
            path.AddArc(left + width - diameter, top, diameter, diameter, 270.0f, 90.0f);
            path.AddArc(left + width - diameter, top + height - diameter, diameter, diameter, 0.0f, 90.0f);
            path.AddArc(left, top + height - diameter, diameter, diameter, 90.0f, 90.0f);
            path.CloseFigure();
        } else {
            path.AddRectangle(Gdiplus::RectF(left, top, width, height));
        }

        const BYTE alpha = static_cast<BYTE>((opacity * 255 + 50) / 100);
        Gdiplus::SolidBrush brush(Gdiplus::Color(alpha, GetRValue(color), GetGValue(color), GetBValue(color)));
        graphics.FillPath(&brush, &path);
        return;
    }

    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    HGDIOBJ old_brush = SelectObject(dc, brush);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
    DeleteObject(pen);
    DeleteObject(brush);
}

void overlay_stroke_round(HDC dc, RECT rect, COLORREF color, int radius, int width = 1) {
    HPEN pen = CreatePen(PS_SOLID, width, color);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
}

SIZE overlay_text_size(HDC dc, const std::wstring& value) {
    SIZE size{};
    GetTextExtentPoint32W(dc, value.c_str(), static_cast<int>(value.size()), &size);
    return size;
}

void draw_polyline(HDC dc, std::initializer_list<POINT> points) {
    if (points.size() < 2) {
        return;
    }
    std::vector<POINT> copy(points.begin(), points.end());
    Polyline(dc, copy.data(), static_cast<int>(copy.size()));
}

void ensure_gdiplus() {
    static ULONG_PTR token = 0;
    if (token != 0) {
        return;
    }
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&token, &input, nullptr);
}

std::string xaml_icon_key(const std::string& key) {
    if (key.size() >= 4 && key.substr(key.size() - 4) == "Icon") return key;
    if (key == "Raid") return "RaidIcon";
    if (key == "Dungeon") return "DungeonIcon";
    if (key == "World") return "WorldIcon";
    if (key == "Player") return "PlayerIcon";
    if (key == "Api") return "ApiIcon";
    if (key == "Load") return "LoadIcon";
    if (key == "Reconnect") return "InstanceReconnectIcon";
    if (key == "Pause") return "GamePauserIcon";
    if (key == "Instance") return "DialogueIcon";
    if (key == "InstanceLong") return "InstanceLongIcon";
    return key + "Icon";
}

std::unordered_map<std::string, std::string> load_xaml_geometries() {
    const auto exe_dir = executable_directory();
    const std::array<std::filesystem::path, 4> candidates{
        exe_dir / L"qbtxr54.xaml",
        exe_dir / L"assets" / L"qbtxr54.xaml",
        std::filesystem::current_path() / L"qbtxr54.xaml",
        std::filesystem::current_path() / L"assets" / L"qbtxr54.xaml"
    };

    std::string text_value;
    for (const auto& path : candidates) {
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            continue;
        }
        std::ostringstream buffer;
        buffer << input.rdbuf();
        text_value = buffer.str();
        break;
    }

    std::unordered_map<std::string, std::string> geometries;
    if (text_value.empty()) {
        return geometries;
    }

    const std::regex pattern("<Geometry\\s+x:Key=\"([^\"]+)\"\\s*>\\s*([\\s\\S]*?)\\s*</Geometry>");
    for (std::sregex_iterator it(text_value.begin(), text_value.end(), pattern), last; it != last; ++it) {
        geometries.emplace((*it)[1].str(), (*it)[2].str());
    }
    return geometries;
}

const std::unordered_map<std::string, std::string>& xaml_geometries() {
    static const auto geometries = load_xaml_geometries();
    return geometries;
}

class GeometryPathParser {
public:
    explicit GeometryPathParser(std::string data) : data_(std::move(data)) {}

    void parse(Gdiplus::GraphicsPath& path) {
        char command = 0;
        while (true) {
            skip_separators();
            if (pos_ >= data_.size()) {
                break;
            }
            if (is_command(data_[pos_])) {
                command = data_[pos_++];
            } else if (command == 0) {
                break;
            }

            switch (command) {
            case 'M':
            case 'm':
                parse_move(path, command == 'm');
                command = command == 'm' ? 'l' : 'L';
                break;
            case 'L':
            case 'l':
                parse_lines(path, command == 'l');
                break;
            case 'H':
            case 'h':
                parse_horizontal(path, command == 'h');
                break;
            case 'V':
            case 'v':
                parse_vertical(path, command == 'v');
                break;
            case 'C':
            case 'c':
                parse_beziers(path, command == 'c');
                break;
            case 'Z':
            case 'z':
                path.CloseFigure();
                current_ = figure_start_;
                break;
            default:
                skip_unknown_command();
                break;
            }
        }
    }

private:
    static bool is_command(char ch) {
        switch (ch) {
        case 'M': case 'm': case 'L': case 'l': case 'H': case 'h': case 'V': case 'v': case 'C': case 'c': case 'Z': case 'z':
            return true;
        default:
            return false;
        }
    }

    void skip_separators() {
        while (pos_ < data_.size()) {
            const unsigned char ch = static_cast<unsigned char>(data_[pos_]);
            if (!std::isspace(ch) && ch != ',') {
                break;
            }
            ++pos_;
        }
    }

    bool has_number() {
        skip_separators();
        if (pos_ >= data_.size() || is_command(data_[pos_])) {
            return false;
        }
        const char ch = data_[pos_];
        return ch == '-' || ch == '+' || ch == '.' || std::isdigit(static_cast<unsigned char>(ch)) != 0;
    }

    double number() {
        skip_separators();
        const char* begin = data_.c_str() + pos_;
        char* end = nullptr;
        const double value = std::strtod(begin, &end);
        if (end == begin) {
            ++pos_;
            return 0.0;
        }
        pos_ = static_cast<std::size_t>(end - data_.c_str());
        return value;
    }

    Gdiplus::PointF point(bool relative) {
        const float x = static_cast<float>(number());
        const float y = static_cast<float>(number());
        if (relative) {
            return {current_.X + x, current_.Y + y};
        }
        return {x, y};
    }

    void parse_move(Gdiplus::GraphicsPath& path, bool relative) {
        if (!has_number()) {
            return;
        }
        current_ = point(relative);
        figure_start_ = current_;
        path.StartFigure();
        while (has_number()) {
            const auto next = point(relative);
            path.AddLine(current_, next);
            current_ = next;
        }
    }

    void parse_lines(Gdiplus::GraphicsPath& path, bool relative) {
        while (has_number()) {
            const auto next = point(relative);
            path.AddLine(current_, next);
            current_ = next;
        }
    }

    void parse_horizontal(Gdiplus::GraphicsPath& path, bool relative) {
        while (has_number()) {
            const float x = static_cast<float>(number());
            Gdiplus::PointF next{relative ? current_.X + x : x, current_.Y};
            path.AddLine(current_, next);
            current_ = next;
        }
    }

    void parse_vertical(Gdiplus::GraphicsPath& path, bool relative) {
        while (has_number()) {
            const float y = static_cast<float>(number());
            Gdiplus::PointF next{current_.X, relative ? current_.Y + y : y};
            path.AddLine(current_, next);
            current_ = next;
        }
    }

    void parse_beziers(Gdiplus::GraphicsPath& path, bool relative) {
        while (has_number()) {
            const auto control1 = point(relative);
            const auto control2 = point(relative);
            const auto next = point(relative);
            path.AddBezier(current_, control1, control2, next);
            current_ = next;
        }
    }

    void skip_unknown_command() {
        while (pos_ < data_.size() && !is_command(data_[pos_])) {
            ++pos_;
        }
    }

    std::string data_;
    std::size_t pos_ = 0;
    Gdiplus::PointF current_{0.0f, 0.0f};
    Gdiplus::PointF figure_start_{0.0f, 0.0f};
};

// Parses a XAML geometry once and caches the immutable GraphicsPath (plus its bounds)
// keyed by icon name. The overlay paints these icons every frame, so re-running the
// path parser and rebuilding the GDI+ path each time was pure overhead. The cached path
// is never mutated: the per-draw scale/translate is applied to the Graphics transform
// instead, so no path is allocated per frame.
struct CachedGeometry {
    std::unique_ptr<Gdiplus::GraphicsPath> path;
    Gdiplus::RectF bounds;
    bool valid = false;
};

const CachedGeometry* cached_geometry(const std::string& resolved_key) {
    static std::unordered_map<std::string, CachedGeometry> cache;
    const auto existing = cache.find(resolved_key);
    if (existing != cache.end()) {
        return existing->second.valid ? &existing->second : nullptr;
    }

    CachedGeometry entry;
    const auto& geometries = xaml_geometries();
    const auto found = geometries.find(resolved_key);
    if (found != geometries.end()) {
        ensure_gdiplus();
        entry.path = std::make_unique<Gdiplus::GraphicsPath>(Gdiplus::FillModeAlternate);
        GeometryPathParser parser(found->second);
        parser.parse(*entry.path);
        if (entry.path->GetBounds(&entry.bounds) == Gdiplus::Ok &&
            entry.bounds.Width > 0.0f && entry.bounds.Height > 0.0f) {
            entry.valid = true;
        }
    }

    const auto [it, inserted] = cache.emplace(resolved_key, std::move(entry));
    (void)inserted;
    return it->second.valid ? &it->second : nullptr;
}

bool draw_xaml_icon(HDC dc, RECT rect, const std::string& key, COLORREF color) {
    const CachedGeometry* geometry = cached_geometry(xaml_icon_key(key));
    if (!geometry) {
        return false;
    }

    const Gdiplus::RectF& bounds = geometry->bounds;
    const float target_w = static_cast<float>(rect.right - rect.left);
    const float target_h = static_cast<float>(rect.bottom - rect.top);
    const float scale = std::min(target_w / bounds.Width, target_h / bounds.Height) * 0.92f;
    Gdiplus::Matrix transform;
    transform.Translate(-bounds.X, -bounds.Y, Gdiplus::MatrixOrderAppend);
    transform.Scale(scale, scale, Gdiplus::MatrixOrderAppend);
    transform.Translate(static_cast<float>(rect.left) + (target_w - bounds.Width * scale) * 0.5f,
                        static_cast<float>(rect.top) + (target_h - bounds.Height * scale) * 0.5f,
                        Gdiplus::MatrixOrderAppend);

    Gdiplus::Graphics graphics(dc);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetTransform(&transform);
    Gdiplus::SolidBrush brush(Gdiplus::Color(255, GetRValue(color), GetGValue(color), GetBValue(color)));
    graphics.FillPath(&brush, geometry->path.get());
    return true;
}

void draw_accent_symbol(HDC dc, RECT rect, const std::string& key, COLORREF color, int width = 3) {
    if (draw_xaml_icon(dc, rect, key, color)) {
        return;
    }

    const int w = rect.right - rect.left;
    const int h = rect.bottom - rect.top;
    const int cx = rect.left + w / 2;
    const int cy = rect.top + h / 2;

    HPEN pen = CreatePen(PS_SOLID, width, color);
    HBRUSH brush = CreateSolidBrush(color);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));

    const auto line = [&](int x1, int y1, int x2, int y2) {
        MoveToEx(dc, rect.left + x1, rect.top + y1, nullptr);
        LineTo(dc, rect.left + x2, rect.top + y2);
    };
    const auto rr = [&](int l, int t, int r, int b, int radius) {
        RoundRect(dc, rect.left + l, rect.top + t, rect.left + r, rect.top + b, radius, radius);
    };
    const auto ellipse = [&](int l, int t, int r, int b) {
        Ellipse(dc, rect.left + l, rect.top + t, rect.left + r, rect.top + b);
    };

    if (key == "Raid") {
        ellipse(9, 7, w - 9, h - 7);
        ellipse(17, 17, w - 17, h - 13);
        line(w / 2, 3, w / 2, 13);
        line(w / 2 - 8, 8, w / 2 + 8, 8);
        line(w / 2 - 10, h - 9, w / 2 - 4, h - 17);
        line(w / 2 + 10, h - 9, w / 2 + 4, h - 17);
        line(w / 2 - 6, h / 2 + 2, w / 2 + 6, h / 2 + 2);
    } else if (key == "Dungeon") {
        rr(12, 10, w - 12, h - 7, 3);
        for (int i = 0; i < 3; ++i) {
            const int x = 17 + i * 9;
            line(x, 13, x, h - 12);
        }
        line(9, 18, w - 9, 18);
        line(9, h - 12, w - 9, h - 12);
    } else if (key == "World" || key == "Player") {
        ellipse(7, 7, w - 7, h - 7);
        line(w / 2, 7, w / 2, h - 7);
        line(8, h / 2, w - 8, h / 2);
        Arc(dc, rect.left + 12, rect.top + 8, rect.left + w - 12, rect.top + h - 8, rect.left + 16, cy, rect.left + w - 16, cy);
        Arc(dc, rect.left + 12, rect.top + 8, rect.left + w - 12, rect.top + h - 8, rect.left + w - 16, cy, rect.left + 16, cy);
    } else if (key == "Api") {
        rr(11, 11, w - 11, 21, 3);
        rr(11, 25, w - 11, 35, 3);
        rr(11, 39, w - 11, 49, 3);
        line(18, 16, 20, 16);
        line(18, 30, 20, 30);
        line(18, 44, 20, 44);
    } else if (key == "Load") {
        draw_polyline(dc, {{cx, rect.top + 8}, {rect.left + 18, rect.top + 28}, {rect.left + 28, rect.top + 28}, {rect.left + 28, rect.top + h - 10}, {rect.left + w - 28, rect.top + h - 10}, {rect.left + w - 28, rect.top + 28}, {rect.left + w - 18, rect.top + 28}, {cx, rect.top + 8}});
    } else if (key == "Reconnect") {
        Arc(dc, rect.left + 9, rect.top + 10, rect.left + w - 9, rect.top + h - 8, rect.left + w - 14, rect.top + 17, rect.left + 14, rect.top + h - 17);
        Arc(dc, rect.left + 9, rect.top + 10, rect.left + w - 9, rect.top + h - 8, rect.left + 14, rect.top + h - 17, rect.left + w - 14, rect.top + 17);
        SelectObject(dc, brush);
        POINT arrow1[]{{rect.left + w - 15, rect.top + 12}, {rect.left + w - 7, rect.top + 12}, {rect.left + w - 10, rect.top + 21}};
        Polygon(dc, arrow1, 3);
        POINT arrow2[]{{rect.left + 15, rect.top + h - 10}, {rect.left + 7, rect.top + h - 10}, {rect.left + 10, rect.top + h - 19}};
        Polygon(dc, arrow2, 3);
        SelectObject(dc, GetStockObject(NULL_BRUSH));
    } else if (key == "Pause") {
        SelectObject(dc, brush);
        RoundRect(dc, rect.left + 17, rect.top + 12, rect.left + 25, rect.top + h - 12, 3, 3);
        RoundRect(dc, rect.left + w - 25, rect.top + 12, rect.left + w - 17, rect.top + h - 12, 3, 3);
        SelectObject(dc, GetStockObject(NULL_BRUSH));
    } else if (key == "Instance" || key == "InstanceLong") {
        Arc(dc, rect.left + 10, rect.top + 20, rect.left + 30, rect.top + 42, rect.left + 10, cy, rect.left + 20, rect.top + 20);
        Arc(dc, rect.left + 22, rect.top + 13, rect.left + 44, rect.top + 40, rect.left + 23, rect.top + 25, rect.left + 42, rect.top + 19);
        Arc(dc, rect.left + 36, rect.top + 20, rect.left + w - 10, rect.top + 42, rect.left + 40, rect.top + 20, rect.left + w - 10, cy);
        line(18, 42, w - 16, 42);
        if (key == "InstanceLong") {
            ellipse(w - 26, h - 25, w - 9, h - 8);
            line(w - 18, h - 21, w - 18, h - 14);
            line(w - 18, h - 14, w - 13, h - 14);
        }
    } else {
        rr(14, 14, w - 14, h - 14, 8);
        line(20, h / 2, w - 20, h / 2);
    }

    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(brush);
    DeleteObject(pen);
}

BOOL CALLBACK invalidate_boblimt_window(HWND hwnd, LPARAM) {
    wchar_t class_name[64] = {};
    GetClassNameW(hwnd, class_name, static_cast<int>(sizeof(class_name) / sizeof(class_name[0])));
    if (std::wcsncmp(class_name, L"BobLimt", 7) == 0) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return TRUE;
}

void invalidate_boblimt_windows() {
    EnumThreadWindows(GetCurrentThreadId(), invalidate_boblimt_window, 0);
}

int image_encoder_clsid(const wchar_t* mime_type, CLSID& clsid) {
    UINT count = 0;
    UINT size = 0;
    if (Gdiplus::GetImageEncodersSize(&count, &size) != Gdiplus::Ok || size == 0) {
        return -1;
    }

    std::vector<unsigned char> buffer(size);
    auto* encoders = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
    if (Gdiplus::GetImageEncoders(count, size, encoders) != Gdiplus::Ok) {
        return -1;
    }

    for (UINT i = 0; i < count; ++i) {
        if (std::wcscmp(encoders[i].MimeType, mime_type) == 0) {
            clsid = encoders[i].Clsid;
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool save_bitmap_as(Gdiplus::Bitmap& bitmap, const std::filesystem::path& path, const wchar_t* mime_type) {
    CLSID clsid{};
    if (image_encoder_clsid(mime_type, clsid) < 0) {
        return false;
    }
    return bitmap.Save(path.c_str(), &clsid, nullptr) == Gdiplus::Ok;
}

template <typename T>
void release_com(T*& value) {
    if (value) {
        value->Release();
        value = nullptr;
    }
}

std::unique_ptr<Gdiplus::Bitmap> clone_bitmap(Gdiplus::Bitmap& source) {
    if (source.GetLastStatus() != Gdiplus::Ok || source.GetWidth() == 0 || source.GetHeight() == 0) {
        return {};
    }

    auto bitmap = std::make_unique<Gdiplus::Bitmap>(source.GetWidth(), source.GetHeight(), PixelFormat32bppARGB);
    if (!bitmap || bitmap->GetLastStatus() != Gdiplus::Ok) {
        return {};
    }

    Gdiplus::Graphics graphics(bitmap.get());
    graphics.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
    graphics.Clear(Gdiplus::Color(0, 0, 0, 0));
    graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    if (graphics.DrawImage(&source, 0, 0, static_cast<int>(source.GetWidth()), static_cast<int>(source.GetHeight())) != Gdiplus::Ok) {
        return {};
    }
    return bitmap;
}

std::unique_ptr<Gdiplus::Bitmap> load_bitmap_with_wic(const std::filesystem::path& source_path) {
    ensure_gdiplus();

    const HRESULT init_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninitialize = init_hr == S_OK || init_hr == S_FALSE;
    if (FAILED(init_hr) && init_hr != RPC_E_CHANGED_MODE) {
        return {};
    }

    IWICImagingFactory* factory = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;

    auto cleanup = [&]() {
        release_com(converter);
        release_com(frame);
        release_com(decoder);
        release_com(factory);
        if (uninitialize) {
            CoUninitialize();
        }
    };

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        cleanup();
        return {};
    }

    hr = factory->CreateDecoderFromFilename(source_path.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr) || FAILED(decoder->GetFrame(0, &frame))) {
        cleanup();
        return {};
    }

    UINT width = 0;
    UINT height = 0;
    if (FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0) {
        cleanup();
        return {};
    }

    hr = factory->CreateFormatConverter(&converter);
    if (FAILED(hr)) {
        cleanup();
        return {};
    }

    hr = converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                               nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        cleanup();
        return {};
    }

    auto bitmap = std::make_unique<Gdiplus::Bitmap>(width, height, PixelFormat32bppARGB);
    if (!bitmap || bitmap->GetLastStatus() != Gdiplus::Ok) {
        cleanup();
        return {};
    }

    Gdiplus::BitmapData data{};
    Gdiplus::Rect lock_rect(0, 0, static_cast<INT>(width), static_cast<INT>(height));
    if (bitmap->LockBits(&lock_rect, Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &data) != Gdiplus::Ok) {
        cleanup();
        return {};
    }

    const UINT source_stride = width * 4;
    std::vector<BYTE> pixels(static_cast<std::size_t>(source_stride) * height);
    hr = converter->CopyPixels(nullptr, source_stride, static_cast<UINT>(pixels.size()), pixels.data());
    if (SUCCEEDED(hr)) {
        const UINT dest_stride = static_cast<UINT>(std::abs(data.Stride));
        BYTE* dest = static_cast<BYTE*>(data.Scan0);
        for (UINT y = 0; y < height; ++y) {
            BYTE* row = data.Stride >= 0
                ? dest + static_cast<std::size_t>(y) * dest_stride
                : dest + static_cast<std::size_t>(height - 1 - y) * dest_stride;
            std::memcpy(row, pixels.data() + static_cast<std::size_t>(y) * source_stride, source_stride);
        }
    }
    bitmap->UnlockBits(&data);
    cleanup();
    if (FAILED(hr)) {
        return {};
    }
    return bitmap;
}

std::unique_ptr<Gdiplus::Bitmap> load_import_bitmap(const std::filesystem::path& source_path) {
    ensure_gdiplus();
    Gdiplus::Bitmap source(source_path.c_str());
    if (auto bitmap = clone_bitmap(source)) {
        return bitmap;
    }
    return load_bitmap_with_wic(source_path);
}

int color_distance_sq(const Gdiplus::Color& a, const Gdiplus::Color& b) {
    const int dr = static_cast<int>(a.GetR()) - static_cast<int>(b.GetR());
    const int dg = static_cast<int>(a.GetG()) - static_cast<int>(b.GetG());
    const int db = static_cast<int>(a.GetB()) - static_cast<int>(b.GetB());
    return dr * dr + dg * dg + db * db;
}

bool bitmap_has_alpha(Gdiplus::Bitmap& bitmap) {
    for (UINT y = 0; y < bitmap.GetHeight(); ++y) {
        for (UINT x = 0; x < bitmap.GetWidth(); ++x) {
            Gdiplus::Color pixel;
            if (bitmap.GetPixel(x, y, &pixel) == Gdiplus::Ok && pixel.GetA() < 250) {
                return true;
            }
        }
    }
    return false;
}

Gdiplus::Color average_corner_color(Gdiplus::Bitmap& bitmap) {
    const UINT width = bitmap.GetWidth();
    const UINT height = bitmap.GetHeight();
    const UINT sample = std::max<UINT>(1, std::min<UINT>({4, width, height}));
    unsigned total_r = 0;
    unsigned total_g = 0;
    unsigned total_b = 0;
    unsigned count = 0;

    const auto sample_block = [&](UINT start_x, UINT start_y) {
        for (UINT y = 0; y < sample; ++y) {
            for (UINT x = 0; x < sample; ++x) {
                Gdiplus::Color pixel;
                if (bitmap.GetPixel(start_x + x, start_y + y, &pixel) != Gdiplus::Ok) {
                    continue;
                }
                total_r += pixel.GetR();
                total_g += pixel.GetG();
                total_b += pixel.GetB();
                ++count;
            }
        }
    };

    sample_block(0, 0);
    sample_block(width - sample, 0);
    sample_block(0, height - sample);
    sample_block(width - sample, height - sample);
    if (count == 0) {
        return Gdiplus::Color(255, 0, 0, 0);
    }
    return Gdiplus::Color(255,
                          static_cast<BYTE>(total_r / count),
                          static_cast<BYTE>(total_g / count),
                          static_cast<BYTE>(total_b / count));
}

void infer_solid_background_alpha(Gdiplus::Bitmap& bitmap) {
    if (bitmap_has_alpha(bitmap)) {
        return;
    }

    const Gdiplus::Color background = average_corner_color(bitmap);
    constexpr int kTransparentDistance = 28;
    constexpr int kOpaqueDistance = 86;
    constexpr int transparent_sq = kTransparentDistance * kTransparentDistance;
    constexpr int opaque_sq = kOpaqueDistance * kOpaqueDistance;

    for (UINT y = 0; y < bitmap.GetHeight(); ++y) {
        for (UINT x = 0; x < bitmap.GetWidth(); ++x) {
            Gdiplus::Color pixel;
            if (bitmap.GetPixel(x, y, &pixel) != Gdiplus::Ok) {
                continue;
            }

            const int distance = color_distance_sq(pixel, background);
            BYTE alpha = 255;
            if (distance <= transparent_sq) {
                alpha = 0;
            } else if (distance < opaque_sq) {
                alpha = static_cast<BYTE>(
                    std::clamp((distance - transparent_sq) * 255 / std::max(1, opaque_sq - transparent_sq), 0, 255));
            }
            bitmap.SetPixel(x, y, Gdiplus::Color(alpha, pixel.GetR(), pixel.GetG(), pixel.GetB()));
        }
    }
}

std::unique_ptr<Gdiplus::Bitmap> scaled_trace_bitmap(Gdiplus::Bitmap& source) {
    constexpr double kMaxTracePixels = 96.0;
    const double scale = std::min(1.0, kMaxTracePixels / std::max<double>(source.GetWidth(), source.GetHeight()));
    const int width = std::max(1, static_cast<int>(std::lround(source.GetWidth() * scale)));
    const int height = std::max(1, static_cast<int>(std::lround(source.GetHeight() * scale)));
    auto bitmap = std::make_unique<Gdiplus::Bitmap>(width, height, PixelFormat32bppARGB);
    if (!bitmap || bitmap->GetLastStatus() != Gdiplus::Ok) {
        return {};
    }

    Gdiplus::Graphics graphics(bitmap.get());
    graphics.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
    graphics.Clear(Gdiplus::Color(0, 0, 0, 0));
    graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    graphics.DrawImage(&source, 0, 0, width, height);
    return bitmap;
}

// Decodes any supported image into crosshair.png next to the exe. An image
// with no transparency (a JPG, or a PNG with a solid or baked-in checkerboard
// backdrop) has its background cleared so it doesn't draw as a box over the
// game; `background_removed` reports whether that happened.
bool import_crosshair_file(const std::filesystem::path& source_path, bool& background_removed) {
    background_removed = false;
    const auto destination = crosshair::image_path();
    std::error_code ec;
    // Re-importing crosshair.png itself is allowed (it reprocesses it): the
    // decode is a copy in memory, so the file isn't held open when replaced.
    auto bitmap = load_import_bitmap(source_path);
    if (!bitmap) {
        return false;
    }
    // Nothing bigger than this is ever drawn, and the backdrop keying below
    // walks every pixel, so shrink oversized images up front.
    constexpr double kMaxSide = 512.0;
    const double longest = std::max<double>(bitmap->GetWidth(), bitmap->GetHeight());
    if (longest > kMaxSide) {
        const int width = std::max(1, static_cast<int>(std::lround(bitmap->GetWidth() * kMaxSide / longest)));
        const int height = std::max(1, static_cast<int>(std::lround(bitmap->GetHeight() * kMaxSide / longest)));
        auto scaled = std::make_unique<Gdiplus::Bitmap>(width, height, PixelFormat32bppARGB);
        if (!scaled || scaled->GetLastStatus() != Gdiplus::Ok) {
            return false;
        }
        Gdiplus::Graphics graphics(scaled.get());
        graphics.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
        graphics.Clear(Gdiplus::Color(0, 0, 0, 0));
        graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
        graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        graphics.DrawImage(bitmap.get(), 0, 0, width, height);
        bitmap = std::move(scaled);
    }
    // remove_background decides for itself whether the image already has a
    // transparent background; a few soft-edged pixels mustn't skip it.
    {
        const int width = static_cast<int>(bitmap->GetWidth());
        const int height = static_cast<int>(bitmap->GetHeight());
        Gdiplus::Rect rect(0, 0, width, height);
        Gdiplus::BitmapData data{};
        if (bitmap->LockBits(&rect, Gdiplus::ImageLockModeRead | Gdiplus::ImageLockModeWrite,
                             PixelFormat32bppARGB, &data) == Gdiplus::Ok) {
            // Rows may be padded, so work on a packed copy.
            std::vector<std::uint32_t> pixels(static_cast<std::size_t>(width) * height);
            auto* base = static_cast<std::uint8_t*>(data.Scan0);
            for (int y = 0; y < height; ++y) {
                std::memcpy(&pixels[static_cast<std::size_t>(y) * width], base + static_cast<std::ptrdiff_t>(y) * data.Stride,
                            static_cast<std::size_t>(width) * 4);
            }
            background_removed = crosshair::remove_background(pixels.data(), width, height);
            if (background_removed) {
                for (int y = 0; y < height; ++y) {
                    std::memcpy(base + static_cast<std::ptrdiff_t>(y) * data.Stride,
                                &pixels[static_cast<std::size_t>(y) * width], static_cast<std::size_t>(width) * 4);
                }
            }
            bitmap->UnlockBits(&data);
        }
    }

    auto temp = destination;
    temp += L".tmp";
    std::filesystem::remove(temp, ec);
    if (!save_bitmap_as(*bitmap, temp, L"image/png")) {
        ec.clear();
        std::filesystem::remove(temp, ec);
        return false;
    }
    crosshair::reset_image_cache();
    if (!MoveFileExW(temp.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ec.clear();
        std::filesystem::remove(temp, ec);
        return false;
    }
    crosshair::reset_image_cache();
    return true;
}

std::string module_symbol_key(const modules::PacketModuleBase& module) {
    if (module.name() == "PVE") return "World";
    if (module.name() == "PVP") return "Player";
    if (module.name() == "API Block" || module.name() == "WitnessButtons" || module.name() == "Shot7500") return "Api";
    if (module.name() == "Weasel") return "Reconnect";
    if (module.name() == "30k") return "Instance";
    if (module.name().find("30k") == 0 || module.display_name().find("30") != std::string::npos) return "InstanceLong";
    if (module.name() == "Load Manipulation") return "Load";
    if (module.name() == "Reconnect") return "Reconnect";
    if (module.name() == "GamePauser" || module.name() == "FpsCap") return "Pause";
    return "World";
}

// Short text shown on a badge when module icons are turned off. Port modules
// use their port number; the rest get a compact tag.
std::wstring module_label(const modules::PacketModuleBase& module) {
    const std::string& name = module.name();
    if (name == "PVE") return L"3074";
    if (name == "PVP") return L"27K";
    if (name == "Weasel") return L"7500 RST";
    if (name == "WitnessButtons") return L"WITNESS";
    if (name == "Shot7500") return L"SHOT";
    if (name == "API Block") return L"7500";
    if (name.rfind("30k", 0) == 0) return L"30K";  // "30k" and "30k Slow"
    if (name == "Load Manipulation") return L"LOAD";
    if (name == "Reconnect") return L"RECON";
    if (name == "GamePauser") return L"PAUSE";
    if (name == "FpsCap") return L"FPS";
    return widen(module.display_name());
}

bool destiny_is_foreground();
void apply_rounded_window_region(HWND hwnd, int radius);
void show_popup_window(HWND hwnd);
bool popup_is_open(HWND hwnd);
bool point_in(RECT rect, int x, int y);
std::wstring hex_from_color(COLORREF color);
std::optional<COLORREF> color_from_hex_text(std::wstring value);
std::optional<std::wstring> clipboard_text(HWND owner);

} // namespace

OverlaySettings from_config(const config::OverlayUiSettings& value) {
    OverlaySettings settings;
    settings.show_app_icon = value.show_app_icon;
    settings.show_timer = value.show_timer;
    settings.show_modules = value.show_modules;
    settings.show_module_icons = value.show_module_icons;
    settings.show_badge_directions = value.show_badge_directions;
    settings.show_badge_seconds = value.show_badge_seconds;
    settings.show_raid_clears = false;
    settings.panel_opacity = std::clamp(value.panel_opacity, 0, 100);
    settings.transparent_backgrounds = settings.panel_opacity == 0;
    settings.accent_color = color_from_rgb(value.accent_rgb);
    settings.icon_scale = std::clamp(value.module_badge_scale, 50, 200) / 100.0;
    settings.app_icon_scale = std::clamp(value.app_icon_scale, 50, 200) / 100.0;
    settings.icon_mode = static_cast<IconMode>(std::clamp(value.icon_mode, 0, 2));
    settings.module_style = static_cast<ModuleStyle>(std::clamp(value.module_style, 0, 1));
    settings.show_key_display = value.show_key_display;
    settings.key_display_visibility =
        static_cast<KeyDisplayVisibility>(std::clamp(value.key_display_visibility, 0, 2));
    settings.key_display_position = {value.key_display_x, value.key_display_y};
    settings.key_display_scale = std::clamp(value.key_display_scale, 50, 200);
    settings.key_display_visible_mask = value.key_display_visible_mask;
    settings.show_run_timer = value.show_run_timer;
    settings.run_timer_position = {value.run_timer_x, value.run_timer_y};
    settings.run_timer_size = {std::max(value.run_timer_width, 140), std::max(value.run_timer_height, 44)};
    settings.timer_position = {value.timer_x, value.timer_y};
    settings.timer_size = {std::max(value.timer_width, 88), std::max(value.timer_height, 34)};
    settings.raid_clears_size = {std::max(value.raid_clears_width, 118), std::max(value.raid_clears_height, 38)};
    settings.show_net_monitor = value.show_net_monitor;
    settings.net_monitor_position = {value.net_monitor_x, value.net_monitor_y};
    settings.net_monitor_size = {std::max(value.net_monitor_width, kNetMonitorMinWidth),
                                 std::max(value.net_monitor_height, kNetMonitorMinHeight)};
    settings.show_first_input_timer = value.show_first_input_timer;
    settings.first_input_timer_position = {value.first_input_timer_x, value.first_input_timer_y};
    settings.first_input_timer_size = {std::max(value.first_input_timer_width, kFirstInputMinWidth),
                                       std::max(value.first_input_timer_height, kFirstInputMinHeight)};
    settings.active_region = {
        value.region_x,
        value.region_y,
        value.region_x + std::max(value.region_width, 48),
        value.region_y + std::max(value.region_height, 48)
    };
    return settings;
}

std::wstring overlay_module_label(const modules::PacketModuleBase& module) {
    return module_label(module);
}

void to_config(const OverlaySettings& settings, config::OverlayUiSettings& value) {
    value.show_app_icon = settings.show_app_icon;
    value.show_timer = settings.show_timer;
    value.show_modules = settings.show_modules;
    value.show_module_icons = settings.show_module_icons;
    value.show_badge_directions = settings.show_badge_directions;
    value.show_badge_seconds = settings.show_badge_seconds;
    value.accent_rgb = rgb_from_color(settings.accent_color);
    value.module_badge_scale = std::clamp(static_cast<int>(std::lround(settings.icon_scale * 100.0)), 50, 200);
    value.app_icon_scale = std::clamp(static_cast<int>(std::lround(settings.app_icon_scale * 100.0)), 50, 200);
    value.panel_opacity = std::clamp(settings.panel_opacity, 0, 100);
    value.icon_mode = static_cast<int>(settings.icon_mode);
    value.module_style = static_cast<int>(settings.module_style);
    value.show_key_display = settings.show_key_display;
    value.key_display_visibility = static_cast<int>(settings.key_display_visibility);
    value.key_display_x = settings.key_display_position.x;
    value.key_display_y = settings.key_display_position.y;
    value.key_display_scale = std::clamp(settings.key_display_scale, 50, 200);
    value.key_display_visible_mask = settings.key_display_visible_mask;
    value.show_run_timer = settings.show_run_timer;
    value.run_timer_x = settings.run_timer_position.x;
    value.run_timer_y = settings.run_timer_position.y;
    value.run_timer_width = static_cast<int>(std::max(140L, settings.run_timer_size.cx));
    value.run_timer_height = static_cast<int>(std::max(44L, settings.run_timer_size.cy));
    value.timer_x = settings.timer_position.x;
    value.timer_y = settings.timer_position.y;
    value.timer_width = std::max(88L, settings.timer_size.cx);
    value.timer_height = std::max(34L, settings.timer_size.cy);
    value.raid_clears_width = std::max(118L, settings.raid_clears_size.cx);
    value.raid_clears_height = std::max(38L, settings.raid_clears_size.cy);
    value.show_net_monitor = settings.show_net_monitor;
    value.net_monitor_x = settings.net_monitor_position.x;
    value.net_monitor_y = settings.net_monitor_position.y;
    value.net_monitor_width = std::max<LONG>(kNetMonitorMinWidth, settings.net_monitor_size.cx);
    value.net_monitor_height = std::max<LONG>(kNetMonitorMinHeight, settings.net_monitor_size.cy);
    value.show_first_input_timer = settings.show_first_input_timer;
    value.first_input_timer_x = settings.first_input_timer_position.x;
    value.first_input_timer_y = settings.first_input_timer_position.y;
    value.first_input_timer_width = std::max<LONG>(kFirstInputMinWidth, settings.first_input_timer_size.cx);
    value.first_input_timer_height = std::max<LONG>(kFirstInputMinHeight, settings.first_input_timer_size.cy);
    value.region_x = settings.active_region.left;
    value.region_y = settings.active_region.top;
    value.region_width = std::max(48L, settings.active_region.right - settings.active_region.left);
    value.region_height = std::max(48L, settings.active_region.bottom - settings.active_region.top);
}

OverlayWindow::OverlayWindow(interception::InterceptionManager& manager,
                             bungie::ClearTracker& clear_tracker, run::RunTimer& run_timer,
                             const run::FirstInputTimer& first_input, const config::KeybindSettings& keybinds)
    : manager_(manager),
      clear_tracker_(clear_tracker),
      run_timer_(run_timer),
      keybinds_(keybinds),
      first_input_(first_input) {}

bool OverlayWindow::first_input_widget_visible() const {
    return settings_.show_first_input_timer && first_input_.enabled();
}

bool OverlayWindow::run_timer_widget_visible() const {
    return settings_.show_run_timer && run_timer_.enabled();
}

bool OverlayWindow::create(HINSTANCE instance) {
    instance_ = instance;

    WNDCLASSW wc{};
    wc.lpfnWndProc = OverlayWindow::window_proc;
    wc.hInstance = instance_;
    wc.lpszClassName = L"BobLimtOverlay";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    // A screen-sized layered window parked over the game forces DWM to
    // alpha-blend the full screen every compositor frame and knocks the game
    // out of independent-flip presentation, which tanks in-game FPS whenever
    // Destiny is foreground (the only time this window is visible). Keep the
    // window no larger than the union of the widgets it actually draws; it is
    // repositioned as widgets appear and disappear.
    window_bounds_ = compute_widget_bounds();

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName,
        L"BobLimt Overlay",
        WS_POPUP,
        window_bounds_.left,
        window_bounds_.top,
        window_bounds_.right - window_bounds_.left,
        window_bounds_.bottom - window_bounds_.top,
        nullptr,
        nullptr,
        instance_,
        this);

    if (!hwnd_) {
        return false;
    }

    app_badge_icon_ = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_BOBLIMT_APP), IMAGE_ICON, 36, 36, LR_DEFAULTCOLOR));
    // Layered content is delivered via UpdateLayeredWindow in present() (atomic
    // move/resize/pixels), not SetLayeredWindowAttributes — that is what avoids
    // the resize flash when widgets appear/disappear.
    schedule_overlay_timer();
    sync_visibility();
    present();  // seed the layered surface so nothing shows stale on first display

    // The key display is a sibling window, not a child: a child of a
    // click-through layered window inherits its bounds, and CaptureOnly needs to
    // sit outside them entirely. A failure here is not fatal — the rest of the
    // overlay still works, the keycaps just never appear.
    if (key_display_.create(instance_)) {
        sync_key_display();
    }
    return true;
}

void OverlayWindow::destroy() {
    key_display_.destroy();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

bool OverlayWindow::key_display_active() const {
    if (!settings_.show_key_display || !enabled_) {
        return false;
    }
    return destiny_is_foreground() ||
           settings_.key_display_visibility == KeyDisplayVisibility::CaptureOnly;
}

void OverlayWindow::sync_key_display() {
    KeyDisplaySettings key{};
    key.enabled = settings_.show_key_display;
    key.visibility = settings_.key_display_visibility;
    key.position = settings_.key_display_position;
    key.scale = settings_.key_display_scale;
    key.opacity = settings_.panel_opacity;
    key.accent = settings_.accent_color;
    key.visible_mask = settings_.key_display_visible_mask;
    key_display_.set_settings(key);
    key_display_.tick(key_display_active());
}

void OverlayWindow::set_enabled(bool enabled) {
    enabled_ = enabled;
    schedule_overlay_timer();
    sync_visibility();
    if (enabled_ && destiny_is_foreground()) {
        update_window_bounds();
    }
}

void OverlayWindow::set_settings(const OverlaySettings& settings) {
    settings_ = settings;
    g_ui_accent = settings_.accent_color;
    // The redesign reads its accent from here, so the user colour flows through
    // every screen and the overlay.
    theme::set_accent(settings_.accent_color);
    g_panel_opacity = std::clamp(settings_.panel_opacity, 35, 100);
    schedule_overlay_timer();
    sync_key_display();
    update_window_bounds();  // recomputes bounds and presents the new frame
}

bool OverlayWindow::enabled() const {
    return enabled_;
}

const OverlaySettings& OverlayWindow::settings() const {
    return settings_;
}

HWND OverlayWindow::hwnd() const {
    return hwnd_;
}

LRESULT CALLBACK OverlayWindow::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<OverlayWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = reinterpret_cast<OverlayWindow*>(create->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }

    return self ? self->handle_message(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT OverlayWindow::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_TIMER:
        sync_visibility();
        {
            const auto* provider = manager_.tcp_30000();
            const bool active_instance = provider && provider->instance_duration().count() > 0;
            if (had_active_instance_ && !active_instance) {
                // Activity just ended — fast-poll until the clear appears.
                clear_tracker_.request_refresh(true);
            }
            had_active_instance_ = active_instance;
        }
        if (settings_.show_net_monitor) {
            update_net_rates();
        }
        key_display_.tick(key_display_active());
        schedule_overlay_timer();
        if (enabled_ && destiny_is_foreground()) {
            // Throttle to the overlay's own content rate; a faster tick (key
            // display polling) must not force a full overlay repaint.
            const auto now = std::chrono::steady_clock::now();
            const auto since_present = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_overlay_present_);
            if (since_present.count() + 2 >= static_cast<long long>(overlay_content_interval_ms_)) {
                update_window_bounds();
            }
        }
        return 0;
    case bungie::kClearTrackerUpdatedMessage:
        schedule_overlay_timer();
        update_window_bounds();
        return 0;
    case WM_PAINT: {
        // Validate the update region (so we don't repaint-storm), then push the
        // current frame to the layered window.
        PAINTSTRUCT ps{};
        BeginPaint(hwnd_, &ps);
        EndPaint(hwnd_, &ps);
        present();
        return 0;
    }
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_DESTROY:
        KillTimer(hwnd_, kOverlayTimerId);
        overlay_timer_interval_ms_ = 0;
        if (app_badge_icon_) {
            DestroyIcon(app_badge_icon_);
            app_badge_icon_ = nullptr;
        }
        if (back_dc_) {
            SelectObject(back_dc_, back_old_bitmap_);
            DeleteObject(back_bitmap_);
            DeleteDC(back_dc_);
            back_dc_ = nullptr;
            back_bitmap_ = nullptr;
            back_old_bitmap_ = nullptr;
            back_width_ = 0;
            back_height_ = 0;
        }
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
}

void OverlayWindow::present() {
    if (!hwnd_) {
        return;
    }

    // The draw_* helpers (GDI and GDI+) position widgets in absolute screen
    // coordinates, so we render into a screen-sized back buffer and hand
    // UpdateLayeredWindow just the window's sub-rectangle of it. The buffer is a
    // 32-bit top-down DIB (required by ULW) reused across frames; recreate it
    // only when the screen size changes.
    const int screen_width = std::max(1, GetSystemMetrics(SM_CXSCREEN));
    const int screen_height = std::max(1, GetSystemMetrics(SM_CYSCREEN));

    HDC screen_dc = GetDC(nullptr);
    if (!back_dc_ || back_width_ != screen_width || back_height_ != screen_height) {
        if (back_dc_) {
            SelectObject(back_dc_, back_old_bitmap_);
            DeleteObject(back_bitmap_);
            DeleteDC(back_dc_);
        }
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = screen_width;
        bi.bmiHeader.biHeight = -screen_height;  // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        back_dc_ = CreateCompatibleDC(screen_dc);
        back_bitmap_ = CreateDIBSection(screen_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        back_bits_ = bits;
        back_old_bitmap_ = SelectObject(back_dc_, back_bitmap_);
        back_width_ = screen_width;
        back_height_ = screen_height;
    }

    const RECT screen{0, 0, screen_width, screen_height};

    // Clamp the window bounds to the screen; this is the region ULW reads.
    RECT win{};
    if (!IntersectRect(&win, &window_bounds_, &screen) || IsRectEmpty(&win)) {
        win = RECT{0, 0, 1, 1};
    }
    const int win_w = std::max(1L, win.right - win.left);
    const int win_h = std::max(1L, win.bottom - win.top);

    // Clear just the window region to the transparent color key, then draw.
    static HBRUSH transparent = CreateSolidBrush(kTransparentKey);
    FillRect(back_dc_, &win, transparent);

    // Per-pixel alpha via an offscreen premultiplied surface: this is what lets
    // the panel be translucent while the text on it stays fully opaque. A DC
    // render target cannot do it — its GDI blit discards alpha.
    bool drew_with_alpha = false;
    bool drew_with_d2d = false;
    if (enabled_ && destiny_is_foreground() && dx::init() && back_bits_ != nullptr) {
        dx::AlphaFrame frame;
        if (frame.begin(screen_width, screen_height, win)) {
            {
                dx::Canvas canvas(frame);
                paint_overlay(canvas, screen);
            }
            if (frame.end(back_bits_, screen_width, screen_height, win)) {
                drew_with_alpha = true;
                drew_with_d2d = true;
            }
        }
    }
    if (!drew_with_d2d && enabled_ && destiny_is_foreground() && dx::init()) {
        // Colour-key fallback: opaque draw, key pixels drop out.
        dx::Canvas canvas(back_dc_, screen);
        if (canvas) {
            paint_overlay(canvas, screen);
            drew_with_d2d = true;
        }
    }

    SetBkMode(back_dc_, TRANSPARENT);
    if (!drew_with_d2d && enabled_ && destiny_is_foreground()) {
        draw_app_badge(back_dc_, screen);
        draw_timer(back_dc_, screen);
        draw_raid_clears(back_dc_, screen);
        draw_net_monitor(back_dc_, screen);
        draw_first_input_timer(back_dc_, screen);
        draw_raid_clear_notification(back_dc_, screen);
        draw_modules(back_dc_, screen);
        draw_swap_counter(back_dc_);
    }
    GdiFlush();  // ensure GDI/GDI+ drawing is committed before ULW reads the bits

    // Move/resize the window AND set its pixels in a single atomic call. Because
    // there is no separate SetWindowPos + deferred WM_PAINT, a resize can never
    // expose an unpainted (black) frame — this is what eliminates the tick/untick
    // flash. Color-key pixels render fully transparent; everything else composites
    // at the same ~90% constant alpha the overlay has always used.
    POINT dst{win.left, win.top};
    SIZE size{win_w, win_h};
    POINT src{win.left, win.top};
    if (drew_with_alpha) {
        // Box opacity is baked into the panel fills, so nothing is dimmed
        // globally here: text stays fully opaque.
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(hwnd_, screen_dc, &dst, &size, back_dc_, &src, 0, &blend, ULW_ALPHA);
    } else {
        const int opacity_percent = std::clamp(settings_.panel_opacity, 35, 100);
        const auto overlay_alpha = static_cast<BYTE>((opacity_percent * 255) / 100);
        BLENDFUNCTION blend{AC_SRC_OVER, 0, overlay_alpha, 0};
        UpdateLayeredWindow(hwnd_, screen_dc, &dst, &size, back_dc_, &src,
                            kTransparentKey, &blend, ULW_COLORKEY | ULW_ALPHA);
    }

    ReleaseDC(nullptr, screen_dc);
}

void OverlayWindow::sync_visibility() {
    if (!hwnd_) {
        return;
    }

    sync_visibility(enabled_ && destiny_is_foreground());
}

void OverlayWindow::sync_visibility(bool should_show) {
    if (!hwnd_) {
        return;
    }

    const bool is_visible = IsWindowVisible(hwnd_) != FALSE;
    if (should_show) {
        if (!is_visible) {
            SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        return;
    }

    if (is_visible) {
        ShowWindow(hwnd_, SW_HIDE);
    }
}

bool OverlayWindow::notification_active() const {
    return clear_tracker_.snapshot().notification_until > std::chrono::steady_clock::now();
}

void OverlayWindow::schedule_overlay_timer() {
    if (!hwnd_) {
        return;
    }

    UINT interval = kOverlayIdleTimerMs;
    UINT content_interval = kOverlayIdleTimerMs;
    // A live run clock shows centiseconds. The value is computed at paint time,
    // so it is the repaint rate — not the tick rate — that decides whether the
    // last digits move smoothly or jump a second at a time.
    const bool run_timer_live =
        run_timer_widget_visible() && enabled_ && destiny_is_foreground() && run_timer_.busy();
    if (run_timer_live) {
        // The run clock changes every frame while up.
        content_interval = kOverlayFastTimerMs;
    } else if (first_input_widget_visible() && first_input_.busy()) {
        // Armed or running: repaint fast so the clock counts smoothly. This is
        // display only — MainWindow drives the timer itself.
        content_interval = kOverlayFastTimerMs;
    } else if (enabled_ && destiny_is_foreground()) {
        bool pulse_live = false;
        if (module_bar_active() && settings_.show_modules) {
            const auto items = module_bar_items();
            pulse_live = std::any_of(items.begin(), items.end(), [](const ModuleBarItem& item) { return item.pulse && item.active; });
        }
        if (notification_active() || swap_counter_visible() || pulse_live) {
            content_interval = kOverlayFastTimerMs;
        } else if (manager_.tcp_30000() && manager_.tcp_30000()->instance_duration().count() > 0) {
            content_interval = kOverlayActiveTimerMs;
        } else if (settings_.show_net_monitor) {
            content_interval = kOverlayNetTimerMs;
        }
    }

    // The keycaps only need a cheap key-state poll (they repaint their own small
    // window on a real change). That poll must NOT drag the whole overlay window
    // along: repainting it at frame rate for as long as the key display is up is
    // what cost in-game FPS. The overlay repaints at content_interval only.
    interval = content_interval;
    if (key_display_active()) {
        interval = std::min(interval, kOverlayFastTimerMs);
    }
    overlay_content_interval_ms_ = content_interval;

    if (overlay_timer_interval_ms_ == interval) {
        return;
    }

    SetTimer(hwnd_, kOverlayTimerId, interval, nullptr);
    overlay_timer_interval_ms_ = interval;
}

std::vector<OverlayWindow::ModuleBarItem> OverlayWindow::module_bar_items() const {
    const auto& k = keybinds_;
    const auto bound = [&](const std::string& name) {
        if (name == "PVE") return !k.pve_inbound.empty() || !k.pve_outbound.empty() ||
            !k.pve_slow_inbound.empty() || !k.pve_slow_outbound.empty();
        if (name == "PVP") return !k.pvp_inbound.empty() || !k.pvp_outbound.empty();
        if (name == "30k") return !k.instance_30k.empty() || !k.instance_slow.empty() || !k.instance_super.empty();
        if (name == "API Block") return !k.api_block.empty();
        if (name == "Reconnect") return !k.reconnect.empty();
        if (name == "Load Manipulation") return !k.load_manipulation.empty();
        if (name == "GamePauser") return !k.game_pause.empty();
        if (name == "Reinject") return !k.reinject.empty();
        if (name == "Weasel") return !k.weasel.empty();
        return false;  // FpsCap / Shot7500 / WitnessButtons included: never on the bar
    };
    std::vector<ModuleBarItem> items;
    for (const auto& module : manager_.modules()) {
        std::string group = module->name();
        if (group == "30k Slow" || group == "Super 30k") group = "30k";
        if (!bound(group)) continue;
        auto found = std::find_if(items.begin(), items.end(), [&](const ModuleBarItem& item) { return item.name == group; });
        if (found == items.end()) {
            ModuleBarItem item;
            item.name = group;
            item.label = overlay_module_label(*module);
            items.push_back(std::move(item));
            found = items.end() - 1;
        }
        found->pulse = !module->togglable();
        const auto since_pulse = core::Clock::now() - module->activated_at();
        const bool flashing = found->pulse && module->activated_at() != core::TimePoint{} &&
            since_pulse >= core::Clock::duration::zero() && since_pulse < std::chrono::milliseconds(250);
        const bool active = found->pulse ? flashing : module->activated();
        found->active |= active;
        if (!active) continue;
        found->active_ms = std::max(found->active_ms, static_cast<long long>(module->active_duration().count()));
        if (auto* pve = dynamic_cast<modules::PveModule*>(module.get())) {
            found->upload |= pve->outbound() || pve->slow_outbound();
            found->download |= pve->inbound() || pve->slow_inbound();
        } else if (auto* pvp = dynamic_cast<modules::PvpModule*>(module.get())) {
            found->upload |= pvp->outbound();
            found->download |= pvp->inbound();
        }
    }
    return items;
}
int OverlayWindow::visible_module_badge_count() const {
    // Mirrors the item filter in draw_modules; keep the two in sync.
    if (!settings_.show_modules) {
        return 0;
    }

    // Bar style is permanent: every module has a chip whether or not it is on.
    const bool bar_style = module_bar_active();
    if (bar_style) return static_cast<int>(module_bar_items().size());
    int count = 0;
    for (const auto& module : manager_.modules()) {
        if (hidden_from_overlay(*module)) {
            continue;
        }
        if (!bar_style && settings_.icon_mode != IconMode::AlwaysShowGlowActive && !module->activated()) {
            continue;
        }
        ++count;
    }
    return count;
}

bool OverlayWindow::module_bar_active() const {
    // The bar is Direct2D only; the GDI fallback keeps drawing legacy badges,
    // so it must keep legacy bounds too.
    return settings_.module_style == ModuleStyle::Bar && dx::available();
}

OverlayWindow::ModuleBarGeometry OverlayWindow::module_bar_geometry(const RECT& client, int item_count) const {
    ModuleBarGeometry g;
    if (item_count <= 0) {
        return g;
    }
    double scale = std::clamp(settings_.icon_scale, 0.5, 2.0);
    const bool confined = settings_.icon_mode == IconMode::ConfinedRegion;
    if (confined) {
        const double base_width = 12 + item_count * 22 - 1 + (settings_.show_timer ? 54 : 12);
        const double width = std::max(1L, settings_.active_region.right - settings_.active_region.left);
        const double height = std::max(1L, settings_.active_region.bottom - settings_.active_region.top);
        scale = std::max(0.1, std::min(width / base_width, height / 26.0));
    }
    g.scale = scale;
    const auto sc = [scale](int v) { return std::max(1, static_cast<int>(std::lround(v * scale))); };
    g.chip = sc(21);
    g.icon_height = sc(22);
    g.gap = sc(1);
    g.lead = sc(12);
    g.pad = sc(2);
    g.tail = sc(settings_.show_timer ? 54 : 12);
    const int step = g.chip + g.gap;
    g.timer_height = settings_.show_badge_seconds ? sc(6) : 0;
    const int single_height = g.icon_height + g.pad * 2;

    // Same anchors as the legacy badges, so Icon mode and the region editor
    // mean the same thing in both styles.
    int x = 2;
    int y = static_cast<int>(client.bottom * 0.475) - single_height / 2;
    int max_right = client.right;
    int max_bottom = client.bottom - 12;
    if (settings_.icon_mode == IconMode::PopupWhenActive) {
        x = 8;
        y = std::clamp(y, 70, std::max(70, max_bottom - single_height));
    } else if (settings_.icon_mode == IconMode::ConfinedRegion) {
        x = settings_.active_region.left;
        y = settings_.active_region.top;
        max_right = settings_.active_region.right;
        max_bottom = settings_.active_region.bottom;
    }

    const int fit_columns = std::max(1, (max_right - x - g.lead - g.tail + g.gap) / step);
    if (!confined) y = std::clamp(y, 0, std::max(0, max_bottom - single_height));
    g.columns = confined ? item_count : std::min(fit_columns, item_count);
    const int rows = 1;
    g.visible = std::min(item_count, g.columns * rows);
    g.bar = RECT{x, y, x + g.lead + g.columns * step - g.gap + g.tail, y + single_height};
    g.bar.right = std::min<LONG>(g.bar.right, max_right);
    g.bar.bottom = std::min<LONG>(g.bar.bottom, max_bottom);
    if (confined) {
        const LONG dx = (settings_.active_region.right - settings_.active_region.left - (g.bar.right - g.bar.left)) / 2;
        const LONG dy = (settings_.active_region.bottom - settings_.active_region.top - (g.bar.bottom - g.bar.top)) / 2;
        g.bar.left += dx;
        g.bar.right += dx;
        g.bar.top += dy;
        g.bar.bottom += dy;
    }
    return g;
}

RECT OverlayWindow::modules_bounds(const RECT& client, int item_count) const {
    // Mirrors the placement walk in draw_modules; keep the two in sync.
    if (item_count <= 0) {
        return RECT{};
    }
    if (module_bar_active()) {
        return module_bar_geometry(client, item_count).bar;
    }

    // Badge dimensions scale uniformly with the user's badge-size setting; the
    // walk below and draw_modules must use the same scaled values to stay in sync.
    const double scale = std::clamp(settings_.icon_scale, 0.5, 2.0);
    const int badge_width = static_cast<int>(std::lround(theme::kOverlayBadgeWidth * scale));
    const int badge_height = static_cast<int>(std::lround(theme::kOverlayBadgeHeight * scale));
    const int gap = static_cast<int>(std::lround(theme::kOverlayBadgeGap * scale));

    int x = 2;
    int y = static_cast<int>(client.bottom * 0.475) -
            ((item_count * badge_height) + (item_count - 1) * gap) / 2;
    int max_y = client.bottom - badge_height - 12;
    int max_x = client.right - badge_width;

    if (settings_.icon_mode == IconMode::PopupWhenActive) {
        x = 8;
        y = std::clamp(y, 70, max_y);
    } else if (settings_.icon_mode == IconMode::ConfinedRegion) {
        x = settings_.active_region.left;
        y = settings_.active_region.top;
        max_x = settings_.active_region.right - badge_width;
        max_y = settings_.active_region.bottom - badge_height;
    }

    RECT bounds{};
    int draw_x = x;
    int draw_y = y;
    for (int i = 0; i < item_count; ++i) {
        const RECT rect{draw_x, draw_y, draw_x + badge_width, draw_y + badge_height};
        if (IsRectEmpty(&bounds)) {
            bounds = rect;
        } else {
            RECT merged{};
            UnionRect(&merged, &bounds, &rect);
            bounds = merged;
        }

        // Mirrors the walk in paint_overlay.
        draw_y += badge_height + gap;
        if (draw_y > max_y) {
            draw_y = settings_.icon_mode == IconMode::ConfinedRegion ? settings_.active_region.top : 70;
            draw_x += badge_width + gap;
            if (draw_x > max_x) {
                break;
            }
        }
    }
    return bounds;
}

RECT OverlayWindow::compute_widget_bounds() const {
    const RECT screen{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    RECT bounds{};
    const auto include = [&bounds](const RECT& rect) {
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
            return;
        }
        if (IsRectEmpty(&bounds)) {
            bounds = rect;
            return;
        }
        RECT merged{};
        UnionRect(&merged, &bounds, &rect);
        bounds = merged;
    };

    if (settings_.show_app_icon) {
        include(app_badge_box());
    }
    if (settings_.show_timer && !module_bar_active()) {
        include({settings_.timer_position.x,
                 settings_.timer_position.y,
                 settings_.timer_position.x + std::max(88L, settings_.timer_size.cx),
                 settings_.timer_position.y + std::max(34L, settings_.timer_size.cy)});
    }
    if (settings_.show_raid_clears || settings_.show_dungeon_clears) {
        include({settings_.raid_clears_position.x,
                 settings_.raid_clears_position.y,
                 settings_.raid_clears_position.x + std::max(118L, settings_.raid_clears_size.cx),
                 settings_.raid_clears_position.y + std::max(38L, settings_.raid_clears_size.cy)});
    }
    if (settings_.show_net_monitor) {
        include(net_monitor_rect());
    }
    if (first_input_widget_visible()) {
        include(first_input_timer_rect());
    }
    if (run_timer_widget_visible()) {
        include(run_timer_rect());
    }
    if (swap_counter_visible()) include(swap_counter_rect());
    include(modules_bounds(screen, visible_module_badge_count()));
    if (notification_active()) {
        // Covers the toast's full slide path off the right screen edge.
        include({screen.right - kToastWidth - kToastMargin,
                 screen.bottom - kToastHeight - kToastMargin,
                 screen.right,
                 screen.bottom - kToastMargin});
    }

    if (IsRectEmpty(&bounds)) {
        return RECT{0, 0, 1, 1};
    }

    // Room for stroke pens and antialiasing at the widget edges.
    InflateRect(&bounds, 4, 4);
    RECT clipped{};
    if (!IntersectRect(&clipped, &bounds, &screen) || IsRectEmpty(&clipped)) {
        return RECT{0, 0, 1, 1};
    }
    return clipped;
}

void OverlayWindow::update_window_bounds() {
    if (!hwnd_) {
        return;
    }
    // Recompute the window rect and push a frame. present() moves, resizes, and
    // repaints the layered window in one atomic UpdateLayeredWindow call, so it
    // covers both the bounds-changed case (module ticked/unticked) and the
    // content-only case (badge seconds advancing) with no resize flash.
    window_bounds_ = compute_widget_bounds();
    if (IsWindowVisible(hwnd_) || (enabled_ && destiny_is_foreground())) {
        last_overlay_present_ = std::chrono::steady_clock::now();
        present();
    }
}

void OverlayWindow::refresh_now() {
    if (!hwnd_) {
        return;
    }
    schedule_overlay_timer();
    update_window_bounds();
}

void OverlayWindow::maintain_visibility() {
    if (!hwnd_) {
        return;
    }

    const bool should_show = enabled_ && destiny_is_foreground();
    const bool is_visible = IsWindowVisible(hwnd_) != FALSE;
    if (should_show && !is_visible) {
        update_window_bounds();
    }
    sync_visibility(should_show);
    schedule_overlay_timer();
}

bool OverlayWindow::swap_counter_visible() const {
    const auto* swap = dynamic_cast<modules::SwapModule*>(manager_.module("Swap"));
    if (!swap) return false;
    const auto progress = swap->progress();
    return (progress.active && progress.counter_enabled) || !progress.message.empty();
}

RECT OverlayWindow::swap_counter_rect() const {
    // Same lower-left anchor as Loadouts Manager's progress tooltip.
    const int height = GetSystemMetrics(SM_CYSCREEN);
    const int width = GetSystemMetrics(SM_CXSCREEN);
    const int left = 73 * width / 1920;
    const int top = 820 * height / 1080;
    return RECT{left, top, std::min(width, left + 195), std::min(height, top + 75)};
}

void OverlayWindow::draw_swap_counter(HDC dc) {
    if (!swap_counter_visible()) return;
    const auto* swap = dynamic_cast<modules::SwapModule*>(manager_.module("Swap"));
    const auto progress = swap->progress();
    const auto box = swap_counter_rect();
    overlay_fill_round(dc, box, kOverlayFill, 10, 100);
    const auto old_font = SelectObject(dc, cached_font(18, FW_BOLD));
    SetTextColor(dc, settings_.accent_color);
    RECT count{box.left + 16, box.top + 8, box.right - 16, box.top + 39};
    const auto label = progress.active || progress.message.empty()
                           ? std::to_wstring(progress.current) + L"/" + std::to_wstring(progress.target)
                           : std::wstring(L"Swap");
    DrawTextW(dc, label.c_str(), -1, &count, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    wchar_t elapsed[32]{};
    swprintf_s(elapsed, L"%.2fs", progress.elapsed_ms / 1000.0);
    SetTextColor(dc, theme::kText2);
    RECT time{box.left + 16, box.top + 39, box.right - 16, box.bottom - 8};
    const std::wstring second_line = progress.message.empty() ? std::wstring(elapsed) : progress.message;
    DrawTextW(dc, second_line.c_str(), -1, &time, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, old_font);
}

void OverlayWindow::draw_app_badge(HDC dc, const RECT& client) {
    (void)client;
    if (!settings_.show_app_icon) {
        return;
    }

    const RECT badge = app_badge_box();
    const double s = std::clamp(settings_.app_icon_scale, 0.5, 2.0);
    const int pad = static_cast<int>(std::lround(9.0 * s));
    overlay_fill_round(dc, badge, settings_.transparent_backgrounds ? kTransparentKey : kOverlayFill, 8);
    overlay_stroke_round(dc, badge, settings_.accent_color, 8, 3);

    if (app_badge_icon_) {
        const int sz = static_cast<int>(std::lround(36.0 * s));
        DrawIconEx(dc, badge.left + pad, badge.top + pad, app_badge_icon_, sz, sz, 0, nullptr, DI_NORMAL);
    } else {
        RECT inner{badge.left + pad + 1, badge.top + pad + 1, badge.right - pad - 1, badge.bottom - pad - 1};
        draw_accent_symbol(dc, inner, "Load", settings_.accent_color, 3);
    }
}

// The app-icon badge sits at the top-left corner; its base size (24px in the
// Direct2D overlay, 54px in the GDI fallback) scales with the app-icon-size
// setting. paint_overlay and the window bounds both read this.
RECT OverlayWindow::app_badge_box() const {
    const double s = std::clamp(settings_.app_icon_scale, 0.5, 2.0);
    const int side = static_cast<int>(std::lround((dx::available() ? 24.0 : 54.0) * s));
    return RECT{8, 8, 8 + side, 8 + side};
}

void OverlayWindow::draw_timer(HDC dc, const RECT& client) {
    (void)client;
    if (!settings_.show_timer || module_bar_active()) {
        return;
    }

    const auto text = timer_text();
    RECT badge{
        settings_.timer_position.x,
        settings_.timer_position.y,
        settings_.timer_position.x + std::max(88L, settings_.timer_size.cx),
        settings_.timer_position.y + std::max(34L, settings_.timer_size.cy)
    };

    const int box_w = std::max(1L, badge.right - badge.left);
    const int box_h = std::max(1L, badge.bottom - badge.top);
    int font_points = std::clamp((box_h * 7) / 18, 11, 30);
    HGDIOBJ old_font = SelectObject(dc, cached_font(font_points, FW_BOLD));
    for (int guard = 0; guard < 8; ++guard) {
        const auto size = overlay_text_size(dc, text);
        if (size.cx <= box_w - 16 || font_points <= 8) {
            break;
        }
        SelectObject(dc, cached_font(--font_points, FW_BOLD));
    }

    overlay_fill_round(dc, badge, settings_.transparent_backgrounds ? kTransparentKey : kOverlayFill, 8);
    overlay_stroke_round(dc, badge, settings_.accent_color, 8, 3);
    SetTextColor(dc, settings_.accent_color);
    DrawTextW(dc, text.c_str(), -1, &badge, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(dc, old_font);
}

void OverlayWindow::draw_raid_clears(HDC dc, const RECT& client) {
    (void)client;
    if (!settings_.show_raid_clears && !settings_.show_dungeon_clears) {
        return;
    }

    const auto snapshot = clear_tracker_.snapshot();
    if (!snapshot.configured) {
        return;
    }

    const std::wstring raid = snapshot.loading ? L"..." : snapshot.raid_clears >= 0 ? std::to_wstring(snapshot.raid_clears) : L"--";
    const std::wstring dungeon = snapshot.loading ? L"..." : snapshot.dungeon_clears >= 0 ? std::to_wstring(snapshot.dungeon_clears) : L"--";

    // Only the enabled counters are drawn, each in its own slot; a single
    // counter uses a narrower badge so it isn't stretched across the full width.
    struct Counter { const char* icon; std::wstring value; };
    std::vector<Counter> counters;
    if (settings_.show_raid_clears) {
        counters.push_back({"Raid", raid});
    }
    if (settings_.show_dungeon_clears) {
        counters.push_back({"Dungeon", dungeon});
    }

    const long min_width = counters.size() == 1 ? 76L : 118L;
    RECT badge{
        settings_.raid_clears_position.x,
        settings_.raid_clears_position.y,
        settings_.raid_clears_position.x + std::max(min_width, settings_.raid_clears_size.cx),
        settings_.raid_clears_position.y + std::max(38L, settings_.raid_clears_size.cy)
    };

    const int box_h = std::max(1L, badge.bottom - badge.top);
    HGDIOBJ old_font = SelectObject(dc, cached_font(std::clamp((box_h * 5) / 18, 9, 22), FW_BOLD));

    overlay_fill_round(dc, badge, settings_.transparent_backgrounds ? kTransparentKey : kOverlayFill, 8);
    overlay_stroke_round(dc, badge, settings_.accent_color, 8, 3);

    // Tracker connection status dot in the top-right corner.
    HBRUSH dot_brush = CreateSolidBrush(snapshot.ok ? RGB(80, 230, 135) : snapshot.loading ? RGB(235, 200, 90) : RGB(235, 95, 95));
    HGDIOBJ old_brush = SelectObject(dc, dot_brush);
    HGDIOBJ old_pen = SelectObject(dc, GetStockObject(NULL_PEN));
    Ellipse(dc, badge.right - 15, badge.top + 8, badge.right - 7, badge.top + 16);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
    DeleteObject(dot_brush);

    const int width = badge.right - badge.left;
    const int icon_size = std::clamp(box_h - 18, 22, 42);
    const int icon_top = badge.top + (box_h - icon_size) / 2;
    const int reserved_right = 18;  // keep clear of the status dot
    const int usable = std::max(1, width - 12 - reserved_right);
    const int slot = usable / static_cast<int>(counters.size());

    SetTextColor(dc, settings_.accent_color);
    for (std::size_t i = 0; i < counters.size(); ++i) {
        const int slot_left = badge.left + 12 + static_cast<int>(i) * slot;
        draw_accent_symbol(dc, {slot_left, icon_top, slot_left + icon_size, icon_top + icon_size},
                           counters[i].icon, settings_.accent_color, 2);
        RECT value_rect{slot_left + icon_size + 4, badge.top,
                        std::min(slot_left + slot - 2, static_cast<int>(badge.right) - reserved_right), badge.bottom};
        DrawTextW(dc, counters[i].value.c_str(), -1, &value_rect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    SelectObject(dc, old_font);
}

namespace {
std::wstring format_rate(double bytes_per_second) {
    if (bytes_per_second < 1.0) {
        return L"0";
    }
    // Ladder: bytes -> K -> M -> B (billions) -> T (trillions). Steps are 1024x,
    // so B kicks in around a billion bytes and T around a trillion.
    constexpr double kK = 1024.0;
    constexpr double kM = kK * 1024.0;
    constexpr double kB = kM * 1024.0;
    constexpr double kT = kB * 1024.0;
    std::wostringstream out;
    out << std::fixed;
    if (bytes_per_second < kK) {
        out << std::setprecision(0) << bytes_per_second << L"B";
    } else if (bytes_per_second < kM) {
        const double v = bytes_per_second / kK;
        out << std::setprecision(v < 10.0 ? 1 : 0) << v << L"K";
    } else if (bytes_per_second < kB) {
        const double v = bytes_per_second / kM;
        out << std::setprecision(v < 10.0 ? 1 : 0) << v << L"M";
    } else if (bytes_per_second < kT) {
        const double v = bytes_per_second / kB;
        out << std::setprecision(v < 10.0 ? 1 : 0) << v << L"B";
    } else {
        const double v = bytes_per_second / kT;
        out << std::setprecision(v < 10.0 ? 1 : 0) << v << L"T";
    }
    return out.str();
}
} // namespace

RECT OverlayWindow::net_monitor_rect() const {
    const int w = std::max<LONG>(kNetMonitorMinWidth, settings_.net_monitor_size.cx);
    const int h = std::max<LONG>(kNetMonitorMinHeight, settings_.net_monitor_size.cy);
    return {
        settings_.net_monitor_position.x,
        settings_.net_monitor_position.y,
        settings_.net_monitor_position.x + w,
        settings_.net_monitor_position.y + h
    };
}

void OverlayWindow::update_net_rates() {
    static const char* const kProviders[3] = {"Xbox", "Players", "30000"};
    const auto now = std::chrono::steady_clock::now();
    const double dt = std::chrono::duration<double>(now - net_last_sample_).count();
    for (int i = 0; i < 3; ++i) {
        auto* provider = manager_.provider(kProviders[i]);
        if (!provider) {
            continue;
        }
        const std::uint64_t in = provider->bytes_inbound();
        const std::uint64_t out = provider->bytes_outbound();
        if (net_sampled_ && dt > 0.05) {
            const double in_rate = static_cast<double>(in - net_rates_[i].last_in) / dt;
            const double out_rate = static_cast<double>(out - net_rates_[i].last_out) / dt;
            // Light smoothing so the readout doesn't jitter every tick.
            net_rates_[i].in_rate = net_rates_[i].in_rate * 0.4 + in_rate * 0.6;
            net_rates_[i].out_rate = net_rates_[i].out_rate * 0.4 + out_rate * 0.6;
        }
        net_rates_[i].last_in = in;
        net_rates_[i].last_out = out;
    }
    net_last_sample_ = now;
    net_sampled_ = true;
}

void OverlayWindow::draw_net_monitor(HDC dc, const RECT& client) {
    (void)client;
    if (!settings_.show_net_monitor) {
        return;
    }

    const RECT box = net_monitor_rect();
    overlay_fill_round(dc, box, settings_.transparent_backgrounds ? kTransparentKey : kOverlayFill, 8);
    overlay_stroke_round(dc, box, settings_.accent_color, 8, 3);

    const int width = std::max(1L, box.right - box.left);
    const int height = std::max(1L, box.bottom - box.top);
    const int pad = std::max(5, width / 26);
    constexpr int rows = 4;  // header + 3 ports
    const int row_h = std::max(12, (height - pad * 2) / rows);
    const int font_pt = std::clamp(row_h - 7, 8, 22);

    // Columns scale with the box width: a port-label column on the left, then
    // equal DL and UL value columns.
    const int label_left = box.left + pad;
    const int col_dl = box.left + pad + static_cast<int>((width - pad * 2) * 0.40);
    const int col_ul = box.left + pad + static_cast<int>((width - pad * 2) * 0.70);
    const int right = box.right - pad;

    const COLORREF value_color = RGB(228, 230, 236);
    const auto cell = [&](int x0, int x1, int y, const std::wstring& s, COLORREF color) {
        RECT r{x0, y, x1, y + row_h};
        SetTextColor(dc, color);
        DrawTextW(dc, s.c_str(), -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    };

    // Header row: column labels.
    HGDIOBJ old_font = SelectObject(dc, cached_font(std::max(8, font_pt - 1), FW_BOLD));
    int y = box.top + pad;
    cell(col_dl, col_ul - 2, y, L"DL", settings_.accent_color);
    cell(col_ul, right, y, L"UL", settings_.accent_color);

    // Separator line under the header.
    const int sep_y = box.top + pad + row_h - 1;
    HPEN sep_pen = CreatePen(PS_SOLID, 1, RGB(58, 60, 70));
    HGDIOBJ old_pen = SelectObject(dc, sep_pen);
    MoveToEx(dc, label_left, sep_y, nullptr);
    LineTo(dc, right, sep_y);
    SelectObject(dc, old_pen);
    DeleteObject(sep_pen);

    // Port rows.
    static const wchar_t* const kLabels[3] = {L"3074", L"27K", L"30K"};
    SelectObject(dc, cached_font(font_pt, FW_BOLD));
    for (int i = 0; i < 3; ++i) {
        y = box.top + pad + (i + 1) * row_h;
        cell(label_left, col_dl - 2, y, kLabels[i], settings_.accent_color);
        cell(col_dl, col_ul - 2, y, format_rate(net_rates_[i].in_rate), value_color);
        cell(col_ul, right, y, format_rate(net_rates_[i].out_rate), value_color);
    }
    SelectObject(dc, old_font);
}

void OverlayWindow::draw_raid_clear_notification(HDC dc, const RECT& client) {
    const auto snapshot = clear_tracker_.snapshot();
    const auto now = std::chrono::steady_clock::now();
    if (snapshot.notification_until <= now) {
        return;
    }

    constexpr int width = kToastWidth;
    constexpr int height = kToastHeight;
    constexpr auto total_duration = std::chrono::milliseconds(3200);
    constexpr auto slide_in_duration = std::chrono::milliseconds(180);
    constexpr auto hold_duration = std::chrono::milliseconds(2300);
    constexpr auto slide_out_start = slide_in_duration + hold_duration;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(snapshot.notification_until - now);
    const auto elapsed = total_duration > remaining ? total_duration - remaining : std::chrono::milliseconds(0);
    const auto ease = [](double t) {
        t = std::clamp(t, 0.0, 1.0);
        return 1.0 - std::pow(1.0 - t, 3.0);
    };

    double visible = 1.0;
    if (elapsed < slide_in_duration) {
        visible = ease(static_cast<double>(elapsed.count()) / slide_in_duration.count());
    } else if (elapsed > slide_out_start) {
        visible = 1.0 - ease(static_cast<double>((elapsed - slide_out_start).count()) /
                             static_cast<double>((total_duration - slide_out_start).count()));
    }

    const int resting_left = client.right - width - kToastMargin;
    const int hidden_offset = width + 28;
    const int left = resting_left + static_cast<int>((1.0 - visible) * hidden_offset);
    const int top = client.bottom - height - kToastMargin;
    RECT toast{left, top, left + width, top + height};
    overlay_fill_round(dc, toast, RGB(5, 5, 7), 8);
    overlay_stroke_round(dc, toast, settings_.accent_color, 8, 2);

    const auto icon_key = snapshot.notification_icon.empty() ? std::string("Raid") : snapshot.notification_icon;
    draw_accent_symbol(dc, {toast.left + 14, toast.top + 12, toast.left + 52, toast.top + 50}, icon_key, settings_.accent_color, 2);

    HGDIOBJ old_font = SelectObject(dc, cached_font(12, FW_BOLD));
    SetTextColor(dc, RGB(244, 244, 246));
    RECT title{toast.left + 62, toast.top + 9, toast.right - 14, toast.top + 31};
    const std::wstring title_text = snapshot.notification_title.empty() ? L"Raid Clear Result" : snapshot.notification_title;
    DrawTextW(dc, title_text.c_str(), -1, &title, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    SelectObject(dc, cached_font(16, FW_BOLD));
    SetTextColor(dc, settings_.accent_color);
    RECT time_rect{toast.left + 62, toast.top + 30, toast.right - 14, toast.bottom - 8};
    DrawTextW(dc, snapshot.notification_time.c_str(), -1, &time_rect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, old_font);
}


void OverlayWindow::draw_modules(HDC dc, const RECT& client) {
    // The item filter and placement walk are mirrored by visible_module_badge_count
    // and modules_bounds, which size the overlay window; keep them in sync.
    if (!settings_.show_modules) {
        return;
    }

    struct Item {
        std::string symbol;
        std::wstring label;
        std::wstring meta;
        bool active = false;
    };

    std::vector<Item> items;
    for (const auto& module : manager_.modules()) {
        if (hidden_from_overlay(*module)) {
            continue;
        }

        const bool active = module->activated();
        if (settings_.icon_mode != IconMode::AlwaysShowGlowActive && !active) {
            continue;
        }

        std::wstring direction;
        if (settings_.show_badge_directions) {
            bool upload = false;
            bool download = false;
            if (auto* pve = dynamic_cast<modules::PveModule*>(module.get())) {
                upload = pve->outbound() || pve->slow_outbound();
                download = pve->inbound() || pve->slow_inbound();
            } else if (auto* pvp = dynamic_cast<modules::PvpModule*>(module.get())) {
                upload = pvp->outbound();
                download = pvp->inbound();
            }

            if (upload && download) {
                direction = L"\u2195";
            } else if (upload) {
                direction = L"\u2191";
            } else if (download) {
                direction = L"\u2193";
            }
        }

        std::wstring meta = direction;
        if (settings_.show_badge_seconds && active) {
            const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(module->active_duration()).count();
            const auto seconds = std::max<long long>(1, (millis + 999) / 1000);
            if (!meta.empty()) {
                meta += L" ";
            }
            meta += std::to_wstring(seconds) + L"s";
        }

        items.push_back({module_symbol_key(*module), module_label(*module), meta, active});
    }

    if (items.empty()) {
        return;
    }

    // Keep in sync with modules_bounds (which sizes the overlay window).
    const double scale = std::clamp(settings_.icon_scale, 0.5, 2.0);
    const int badge_width = static_cast<int>(std::lround(74 * scale));
    const int badge_height = static_cast<int>(std::lround(64 * scale));
    const int gap = static_cast<int>(std::lround(8 * scale));

    int x = 2;
    int y = static_cast<int>(client.bottom * 0.475) - ((static_cast<int>(items.size()) * badge_height) + (static_cast<int>(items.size()) - 1) * gap) / 2;
    int max_y = client.bottom - badge_height - 12;
    int max_x = client.right - badge_width;

    if (settings_.icon_mode == IconMode::PopupWhenActive) {
        x = 8;
        y = std::clamp(y, 70, max_y);
    } else if (settings_.icon_mode == IconMode::ConfinedRegion) {
        x = settings_.active_region.left;
        y = settings_.active_region.top;
        max_x = settings_.active_region.right - badge_width;
        max_y = settings_.active_region.bottom - badge_height;
    }

    const auto draw_items = [&] {
        int draw_x = x;
        int draw_y = y;
        for (const auto& item : items) {
            RECT rect{draw_x, draw_y, draw_x + badge_width, draw_y + badge_height};
            draw_icon(dc, rect, item.symbol, item.label, item.meta, item.active);

            draw_y += badge_height + gap;
            if (draw_y > max_y) {
                draw_y = settings_.icon_mode == IconMode::ConfinedRegion ? settings_.active_region.top : 70;
                draw_x += badge_width + gap;
                if (draw_x > max_x) {
                    break;
                }
            }
        }
    };

    draw_items();
}

void OverlayWindow::draw_icon(HDC dc, const RECT& rect, const std::string& module_name, const std::wstring& label, const std::wstring& meta, bool active) {
    const COLORREF fill = settings_.transparent_backgrounds ? kTransparentKey : (active ? kOverlayFill : RGB(8, 8, 10));
    const COLORREF edge = settings_.accent_color;
    const COLORREF icon_color = active ? settings_.accent_color : RGB(170, 172, 182);
    const int left = static_cast<int>(rect.left);
    const int top = static_cast<int>(rect.top);
    const int right = static_cast<int>(rect.right);
    const int bottom = static_cast<int>(rect.bottom);
    const int width = std::max(1, right - left);
    const int height = std::max(1, bottom - top);
    // Scale interior paddings/fonts/radii by the badge-size setting so the badge
    // keeps its proportions when scaled (the rect passed in is already scaled).
    const double s = std::clamp(settings_.icon_scale, 0.5, 2.0);
    const auto sc = [s](int v) { return std::max(1, static_cast<int>(std::lround(v * s))); };
    const int icon_height = meta.empty() ? std::max(sc(22), height - sc(16)) : std::max(sc(22), height - sc(24));
    const int icon_width = std::max(sc(22), width - sc(20));
    const int icon_top = top + sc(6);
    const int radius = sc(8);
    const int stroke = std::max(2, sc(active ? 3 : 2));

    overlay_fill_round(dc, rect, fill, radius);
    overlay_stroke_round(dc, rect, edge, radius, stroke);

    RECT icon_rect{
        left + (width - icon_width) / 2,
        icon_top,
        left + (width + icon_width) / 2,
        std::min(bottom - sc(6), icon_top + icon_height)
    };
    if (settings_.show_module_icons) {
        draw_accent_symbol(dc, icon_rect, module_name, icon_color, stroke);
    } else {
        // Port-label mode: draw the module's short text where the icon would go.
        HGDIOBJ old_font = SelectObject(dc, cached_font(std::clamp(width / 5, sc(12), sc(16)), FW_BOLD));
        SetTextColor(dc, icon_color);
        RECT label_rect = icon_rect;
        DrawTextW(dc, label.c_str(), -1, &label_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, old_font);
    }

    if (!meta.empty()) {
        HGDIOBJ old_font = SelectObject(dc, cached_font(std::clamp(height / 6, sc(10), sc(14)), FW_BOLD));
        SetTextColor(dc, active ? settings_.accent_color : RGB(170, 172, 182));
        RECT meta_rect{left + sc(5), bottom - std::max(sc(21), height / 4), right - sc(5), bottom - sc(2)};
        DrawTextW(dc, meta.c_str(), -1, &meta_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        SelectObject(dc, old_font);
    }
}

std::wstring OverlayWindow::timer_text() const {
    const auto* provider = manager_.tcp_30000();
    auto duration = provider ? provider->instance_duration() : std::chrono::milliseconds(0);
    if (duration.count() > 0) {
        if (auto* load = manager_.module("Load Manipulation")) {
            const auto activated_at = load->activated_at();
            if (activated_at != core::TimePoint{}) {
                const auto now = core::Clock::now();
                const auto since_start = std::chrono::duration_cast<std::chrono::milliseconds>(now - activated_at);
                std::chrono::milliseconds pause_offset{0};

                if (load->activated()) {
                    pause_offset = since_start;
                } else {
                    const auto deactivated_at = load->deactivated_at();
                    if (deactivated_at != core::TimePoint{} && deactivated_at >= activated_at) {
                        const auto active_span = std::chrono::duration_cast<std::chrono::milliseconds>(deactivated_at - activated_at);
                        const auto tail = std::min(std::chrono::duration_cast<std::chrono::milliseconds>(now - deactivated_at),
                                                   std::chrono::milliseconds(2000));
                        pause_offset = active_span + tail;
                    }
                }

                if (pause_offset.count() > 0 && since_start <= duration + pause_offset + std::chrono::seconds(5)) {
                    duration = duration <= pause_offset ? std::chrono::milliseconds(0) : duration - pause_offset;
                }
            }
        }
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
    const auto minutes = elapsed / 60;
    const auto seconds = elapsed % 60;

    std::wostringstream out;
    if (minutes < 10) out << L'0';
    out << minutes << L':';
    if (seconds < 10) out << L'0';
    out << seconds;
    return out.str();
}


namespace {

constexpr COLORREF kPanel = RGB(12, 13, 16);
constexpr COLORREF kPanel2 = RGB(30, 32, 38);
constexpr COLORREF kText = RGB(248, 249, 252);
constexpr COLORREF kMuted = RGB(180, 184, 192);
constexpr COLORREF kLine = RGB(94, 98, 110);
constexpr COLORREF kWindowStroke = RGB(80, 230, 135);
constexpr COLORREF kWindowStrokeDim = RGB(36, 92, 62);
constexpr COLORREF kWindowFill = RGB(7, 8, 10);
// Card-dashboard tokens used by the main window.
constexpr COLORREF kSurface = RGB(24, 26, 31);    // card idle
constexpr COLORREF kSurfaceHi = RGB(33, 36, 42);  // card hover
constexpr COLORREF kBorder = RGB(45, 49, 57);     // subtle border
constexpr COLORREF kDanger = RGB(235, 110, 110);  // error / power
constexpr COLORREF kWarning = RGB(235, 196, 104); // warnings / in-progress
constexpr COLORREF kKnob = RGB(238, 240, 246);
constexpr UINT_PTR kCaptureTimerId = 42;
constexpr UINT_PTR kComboCaptureTimerId = 43;
constexpr UINT_PTR kMainHotkeyTimerId = 77;
constexpr UINT_PTR kFirstInputArmTimerId = 78;
constexpr UINT kFirstInputArmPollMs = 5;
constexpr UINT kTrayMessage = WM_APP + 42;
constexpr UINT kTrayIconId = 100;

std::wstring key_name(core::KeyCode key) {
    const auto vk = static_cast<UINT>(key);
    if (vk == 0) {
        return L"No keybind";
    }
    switch (vk) {
    case VK_LCONTROL: return L"LCtrl";
    case VK_RCONTROL: return L"RCtrl";
    case VK_LSHIFT: return L"LShift";
    case VK_RSHIFT: return L"RShift";
    case VK_LMENU: return L"LAlt";
    case VK_RMENU: return L"RAlt";
    case VK_CONTROL: return L"Ctrl";
    case VK_SHIFT: return L"Shift";
    case VK_MENU: return L"Alt";
    case VK_LBUTTON: return L"Mouse L";
    case VK_RBUTTON: return L"Mouse R";
    case VK_MBUTTON: return L"Mouse M";
    case VK_XBUTTON1: return L"Mouse 4";
    case VK_XBUTTON2: return L"Mouse 5";
    default: break;
    }

    wchar_t buffer[64]{};
    UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    LONG lparam = static_cast<LONG>(scan << 16);
    if (GetKeyNameTextW(lparam, buffer, 64) > 0) {
        return buffer;
    }

    if (vk >= static_cast<UINT>('A') && vk <= static_cast<UINT>('Z')) {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }
    if (vk >= static_cast<UINT>('0') && vk <= static_cast<UINT>('9')) {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }

    return L"VK " + std::to_wstring(vk);
}

bool is_modifier_key(WPARAM key) {
    switch (key) {
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
        return true;
    default:
        return false;
    }
}

// Written by the low-level keyboard hook (its own thread) and read by the UI
// thread's hotkey/timer logic, so they must be atomic. Plain bools here would be
// a data race once the hook runs off-thread (see install_keyboard_hook).
std::array<std::atomic<bool>, 256> g_hook_key_down{};
std::array<std::atomic<bool>, 256> g_hook_key_pressed{};
HHOOK g_keyboard_hook = nullptr;
// Mouse buttons on the same thread: binds on Mouse R / M / 4 / 5 react at once
// (and a click shorter than the 50 ms timer is never missed), like keys.
HHOOK g_mouse_hook = nullptr;
// The LL keyboard hook runs on this dedicated thread (not the UI thread) so that
// overlay repaints / packet-processing load on the UI thread can never delay the
// hook and, with it, ALL real keyboard input system-wide. See the input-lag fix.
std::thread g_keyboard_hook_thread;
std::atomic<DWORD> g_keyboard_hook_thread_id{0};
// The main window, woken by key changes (see kHotkeyWakeMsg). One wake-up is
// in flight at a time; the main window clears the flag when it handles it.
std::atomic<HWND> g_hotkey_wake_window{nullptr};
std::atomic<bool> g_hotkey_wake_pending{false};

void wake_hotkeys() {
    HWND window = g_hotkey_wake_window.load(std::memory_order_acquire);
    if (window != nullptr && !g_hotkey_wake_pending.exchange(true, std::memory_order_acq_rel)) {
        if (!PostMessageW(window, kHotkeyWakeMsg, 0, 0)) {
            g_hotkey_wake_pending.store(false, std::memory_order_release);
        }
    }
}

LRESULT CALLBACK keyboard_hook_proc(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HC_ACTION) {
        const auto* event = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
        const auto vk = static_cast<std::size_t>(event->vkCode);
        // Skip keys the app itself sent (swaps) so they
        // can't trigger our own binds. Other software's input still counts.
        const bool own_key = event->dwExtraInfo == system::Win32Automation::kSyntheticKeyTag;
        if (vk < g_hook_key_down.size() && !own_key) {
            const bool down = wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN;
            const bool up = wparam == WM_KEYUP || wparam == WM_SYSKEYUP;
            if (down) {
                g_hook_key_pressed[vk] = true;
                // Key repeats are not changes; only a fresh press wakes.
                if (!g_hook_key_down[vk].exchange(true)) {
                    wake_hotkeys();
                }
            } else if (up) {
                g_hook_key_down[vk] = false;
                // Releases wake too, so a quick second tap is seen as a new press.
                wake_hotkeys();
            }
        }
    }
    return CallNextHookEx(g_keyboard_hook, code, wparam, lparam);
}

LRESULT CALLBACK mouse_hook_proc(int code, WPARAM wparam, LPARAM lparam) {
    // Runs for every mouse move too, so anything that isn't a button change
    // goes straight on.
    if (code == HC_ACTION && wparam != WM_MOUSEMOVE && wparam != WM_MOUSEWHEEL && wparam != WM_MOUSEHWHEEL) {
        const auto* event = reinterpret_cast<MSLLHOOKSTRUCT*>(lparam);
        int vk = 0;
        bool down = false;
        switch (wparam) {
        case WM_RBUTTONDOWN: vk = VK_RBUTTON; down = true; break;
        case WM_RBUTTONUP: vk = VK_RBUTTON; break;
        case WM_MBUTTONDOWN: vk = VK_MBUTTON; down = true; break;
        case WM_MBUTTONUP: vk = VK_MBUTTON; break;
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
            vk = HIWORD(event->mouseData) == XBUTTON2 ? VK_XBUTTON2 : VK_XBUTTON1;
            down = wparam == WM_XBUTTONDOWN;
            break;
        default: break;
        }
        // Left clicks are left out: they can't be bound, and they're what
        // BobLimt itself sends (swaps, Witness Buttons, 7500 Shot).
        if (vk != 0) {
            const auto index = static_cast<std::size_t>(vk);
            if (down) {
                g_hook_key_pressed[index] = true;
                if (!g_hook_key_down[index].exchange(true)) {
                    wake_hotkeys();
                }
            } else {
                g_hook_key_down[index] = false;
                wake_hotkeys();
            }
        }
    }
    return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
}

void install_keyboard_hook() {
    if (g_keyboard_hook_thread.joinable()) {
        return;
    }
    // Run the WH_KEYBOARD_LL hook on its own thread with a minimal message pump.
    // A low-level hook is dispatched on the thread that set it, and Windows holds
    // each keystroke until that thread services the hook (or the LL-hook timeout
    // elapses). On the UI thread, a busy overlay repaint or CPU contention from
    // heavy 3074 traffic stalls that servicing and lags ALL system keyboard input.
    // A dedicated thread that does nothing but pump messages is woken promptly for
    // each event and can't be starved by UI work, so input stays responsive.
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_keyboard_hook_thread = std::thread([ready] {
        g_keyboard_hook_thread_id = GetCurrentThreadId();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        g_keyboard_hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboard_hook_proc, GetModuleHandleW(nullptr), 0);
        g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_hook_proc, GetModuleHandleW(nullptr), 0);
        if (ready) {
            SetEvent(ready);
        }
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_keyboard_hook) {
            UnhookWindowsHookEx(g_keyboard_hook);
            g_keyboard_hook = nullptr;
        }
        if (g_mouse_hook) {
            UnhookWindowsHookEx(g_mouse_hook);
            g_mouse_hook = nullptr;
        }
    });
    if (ready) {
        WaitForSingleObject(ready, 2000);  // let the hook install before we return
        CloseHandle(ready);
    }
}

void uninstall_keyboard_hook() {
    const DWORD thread_id = g_keyboard_hook_thread_id.load();
    if (thread_id != 0) {
        PostThreadMessageW(thread_id, WM_QUIT, 0, 0);  // unblock GetMessage so it unhooks + exits
    }
    if (g_keyboard_hook_thread.joinable()) {
        g_keyboard_hook_thread.join();
    }
    g_keyboard_hook_thread_id = 0;
}

void clear_keyboard_pulses() {
    for (auto& pressed : g_hook_key_pressed) {
        pressed.store(false, std::memory_order_relaxed);
    }
}

bool key_down(int vk) {
    if (vk <= 0 || vk >= static_cast<int>(g_hook_key_down.size())) {
        return false;
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0 ||
           g_hook_key_down[static_cast<std::size_t>(vk)] ||
           g_hook_key_pressed[static_cast<std::size_t>(vk)];
}

// Pure held-state for one key, with no pulse latch. key_down() above also ORs
// in g_hook_key_pressed so a tap can never be missed between polls, but that
// keeps a released key "down" until the pulses are cleared — which would make
// the key display's caps stick.
bool key_held_now(int vk) {
    if (vk <= 0 || vk >= static_cast<int>(g_hook_key_down.size())) {
        return false;
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0 ||
           g_hook_key_down[static_cast<std::size_t>(vk)];
}

// True if any keyboard key (tracked by the low-level hook) or mouse button is
// currently held. Drives the first-input timer's "first press after arming"
// trigger. Uses the persistent down-state, not the per-frame pulses, so it is
// unaffected by clear_keyboard_pulses().
bool any_user_input_down() {
    for (std::size_t vk = 1; vk < g_hook_key_down.size(); ++vk) {
        if (g_hook_key_down[vk]) {
            return true;
        }
    }
    static const int kMouseButtons[] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
    for (const int vk : kMouseButtons) {
        if (GetAsyncKeyState(vk) & 0x8000) {
            return true;
        }
    }
    return false;
}

bool is_bindable_non_modifier_key(int vk) {
    if (is_modifier_key(static_cast<WPARAM>(vk))) {
        return false;
    }

    switch (vk) {
    case VK_LBUTTON:
        // Left click drives the whole UI (including selecting the bind box), so
        // it can never be a bindable hotkey.
        return false;
    case VK_RBUTTON:
    case VK_MBUTTON:
    case VK_XBUTTON1:
    case VK_XBUTTON2:
        // Right / middle / side mouse buttons are valid hotkeys.
        return true;
    default:
        return vk > 0 && vk < 256;
    }
}

// Returns the VK of a bindable mouse button currently held (right, middle, or
// the two side buttons), or 0 if none. Used to trigger keybind capture from a
// mouse press, since mouse buttons don't raise WM_KEYDOWN. Left is excluded.
int pressed_mouse_button() {
    static const int kButtons[] = {VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
    for (const int vk : kButtons) {
        if (GetAsyncKeyState(vk) & 0x8000) {
            return vk;
        }
    }
    return 0;
}

void append_unique(std::vector<core::KeyCode>& keys, core::KeyCode key) {
    if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
        keys.push_back(key);
    }
}

std::vector<core::KeyCode> capture_combo_from_key(WPARAM key) {
    if (key == VK_ESCAPE) {
        return {};
    }

    std::vector<core::KeyCode> keys;
    if (key_down(VK_LCONTROL)) append_unique(keys, core::KeyCode::LeftCtrl);
    if (key_down(VK_RCONTROL)) append_unique(keys, core::KeyCode::RightCtrl);
    if (key_down(VK_LSHIFT)) append_unique(keys, core::KeyCode::LeftShift);
    if (key_down(VK_RSHIFT)) append_unique(keys, core::KeyCode::RightShift);
    if (key_down(VK_LMENU)) append_unique(keys, core::KeyCode::LeftAlt);
    if (key_down(VK_RMENU)) append_unique(keys, core::KeyCode::RightAlt);

    for (int vk = 1; vk < 256; ++vk) {
        if (is_bindable_non_modifier_key(vk) && key_down(vk)) {
            append_unique(keys, static_cast<core::KeyCode>(vk));
        }
    }

    if (!is_modifier_key(key)) {
        append_unique(keys, static_cast<core::KeyCode>(static_cast<int>(key)));
    }

    return keys;
}

std::wstring combo_name(const std::vector<core::KeyCode>& keys) {
    if (keys.empty()) {
        return L"No keybind";
    }

    std::wstring result;
    for (const auto key : keys) {
        if (!result.empty()) {
            result += L" + ";
        }
        result += key_name(key);
    }
    return result;
}

bool combo_down(const std::vector<core::KeyCode>& keys) {
    if (keys.empty()) {
        return false;
    }

    return std::all_of(keys.begin(), keys.end(), [](core::KeyCode key) {
        return key_down(static_cast<int>(key));
    });
}

bool combo_suppressed(const std::vector<core::KeyCode>& keys);

bool point_in(RECT rect, int x, int y) {
    return x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom;
}

void fill_round(HDC dc, RECT rect, COLORREF color, int radius = 8) {
    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    HGDIOBJ old_brush = SelectObject(dc, brush);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
    DeleteObject(pen);
    DeleteObject(brush);
}

void fill_round_alpha(HDC dc, RECT rect, COLORREF color, int opacity_percent, int radius = 8) {
    const int opacity = std::clamp(opacity_percent, 0, 100);
    if (opacity >= 100) {
        fill_round(dc, rect, color, radius);
        return;
    }

    ensure_gdiplus();
    Gdiplus::Graphics graphics(dc);
    graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

    const Gdiplus::REAL left = static_cast<Gdiplus::REAL>(rect.left);
    const Gdiplus::REAL top = static_cast<Gdiplus::REAL>(rect.top);
    const Gdiplus::REAL width = static_cast<Gdiplus::REAL>(rect.right - rect.left);
    const Gdiplus::REAL height = static_cast<Gdiplus::REAL>(rect.bottom - rect.top);
    const Gdiplus::REAL diameter = static_cast<Gdiplus::REAL>(std::max(0, radius * 2));

    Gdiplus::GraphicsPath path;
    if (diameter > 0.0f) {
        path.AddArc(left, top, diameter, diameter, 180.0f, 90.0f);
        path.AddArc(left + width - diameter, top, diameter, diameter, 270.0f, 90.0f);
        path.AddArc(left + width - diameter, top + height - diameter, diameter, diameter, 0.0f, 90.0f);
        path.AddArc(left, top + height - diameter, diameter, diameter, 90.0f, 90.0f);
        path.CloseFigure();
    } else {
        path.AddRectangle(Gdiplus::RectF(left, top, width, height));
    }

    const BYTE alpha = static_cast<BYTE>((opacity * 255 + 50) / 100);
    Gdiplus::SolidBrush brush(Gdiplus::Color(alpha, GetRValue(color), GetGValue(color), GetBValue(color)));
    graphics.FillPath(&brush, &path);
}

int ui_panel_opacity() {
    return std::clamp(g_panel_opacity, 35, 100);
}

void fill_ui_surface(HDC dc, RECT rect, COLORREF color, int radius = 8) {
    fill_round_alpha(dc, rect, color, ui_panel_opacity(), radius);
}

void fill_main_panel(HDC dc, RECT rect, COLORREF color, int radius, const config::Config& config) {
    fill_round_alpha(dc, rect, color,
                     std::clamp(config.overlay_ui.panel_opacity, 35, 100),
                     radius);
}

void stroke_round(HDC dc, RECT rect, COLORREF color, int radius = 8, int width = 1) {
    HPEN pen = CreatePen(PS_SOLID, width, color);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
}

void text(HDC dc, RECT rect, const std::wstring& value, COLORREF color = kText, UINT format = DT_LEFT | DT_VCENTER | DT_SINGLELINE) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, value.c_str(), -1, &rect, format);
}

void draw_window_background_base(HDC dc, RECT client, int radius) {
    fill_round(dc, client, blend(kWindowFill, g_ui_accent, 0.07), radius);
}

// One accent-colored border instead of the old two-tone double stroke (whose
// mismatched radii made the corners look off, most visibly on the main
// window). A wide dim pass under a narrower bright core reads as a soft glow.
void draw_window_shell(HDC dc, RECT client, int radius = 22) {
    // Same tinted dark fill + layered accent glow ring as the main window.
    draw_window_background_base(dc, client, radius);
    RECT border{client.left + 3, client.top + 3, client.right - 3, client.bottom - 3};
    stroke_round(dc, border, scale_color(g_ui_accent, 0.45), radius - 2, 6);
    stroke_round(dc, border, g_ui_accent, radius - 2, 3);
}

void draw_close_icon(HDC dc, RECT rect, COLORREF color = kText, int width = 2) {
    HPEN pen = CreatePen(PS_SOLID, width, color);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    const int pad_x = std::max(7, static_cast<int>((rect.right - rect.left) / 4));
    const int pad_y = std::max(7, static_cast<int>((rect.bottom - rect.top) / 4));
    MoveToEx(dc, rect.left + pad_x, rect.top + pad_y, nullptr);
    LineTo(dc, rect.right - pad_x, rect.bottom - pad_y);
    MoveToEx(dc, rect.right - pad_x, rect.top + pad_y, nullptr);
    LineTo(dc, rect.left + pad_x, rect.bottom - pad_y);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
}

// Shared popup chrome: tricorn logo top-left, bold title, and an X close
// button (the power glyph is reserved for the main window). The close hit
// zone stays at {right-42, 10, right-12, 40}, matching every popup's
// on_click handler.
void draw_popup_titlebar(HDC dc, const RECT& client, const std::wstring& title) {
    draw_accent_symbol(dc, {20, 11, 44, 35}, "Design", g_ui_accent, 2);
    HFONT title_font = make_font(14, FW_BOLD);
    HGDIOBJ old_font = SelectObject(dc, title_font);
    text(dc, {52, 16, client.right - 54, 42}, title, kText);
    SelectObject(dc, old_font);
    DeleteObject(title_font);
    draw_close_icon(dc, {client.right - 42, 10, client.right - 12, 40}, RGB(240, 240, 244), 2);

    // Accent divider under the header, matching the main window's separator.
    HPEN divider = CreatePen(PS_SOLID, 1, scale_color(g_ui_accent, 0.30));
    HGDIOBJ old_pen = SelectObject(dc, divider);
    MoveToEx(dc, 20, 48, nullptr);
    LineTo(dc, client.right - 20, 48);
    SelectObject(dc, old_pen);
    DeleteObject(divider);
}

void draw_accent_glow(HDC dc, RECT rect, int radius, double dim_factor = 0.40, int bright_width = 2) {
    stroke_round(dc, rect, scale_color(g_ui_accent, dim_factor), radius, 5);
    stroke_round(dc, rect, g_ui_accent, radius, bright_width);
}

void draw_popup_card(HDC dc, RECT rect, bool active = false, bool hovered = false, int radius = 14) {
    fill_ui_surface(dc, rect, active ? scale_color(g_ui_accent, 0.16) : hovered ? kSurfaceHi : kSurface, radius);
    if (active || hovered) {
        draw_accent_glow(dc, rect, radius, active ? 0.55 : 0.36, active ? 2 : 1);
    } else {
        stroke_round(dc, rect, kBorder, radius, 1);
    }
}

void draw_section_label(HDC dc, RECT rect, const std::wstring& label) {
    HFONT label_font = make_font(8, FW_BOLD);
    HGDIOBJ old_font = SelectObject(dc, label_font);
    text(dc, rect, label, kMuted, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, old_font);
    DeleteObject(label_font);
}

void draw_popup_button(HDC dc, RECT rect, const std::wstring& label, bool active = false, bool hovered = false, int radius = 10) {
    draw_popup_card(dc, rect, active, hovered, radius);
    RECT label_rect{rect.left + 8, rect.top, rect.right - 8, rect.bottom};
    text(dc, label_rect, label, active ? g_ui_accent : kText,
         DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

void fill_ellipse(HDC dc, RECT rect, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    HGDIOBJ old_brush = SelectObject(dc, brush);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    Ellipse(dc, rect.left, rect.top, rect.right, rect.bottom);
    SelectObject(dc, old_pen);
    SelectObject(dc, old_brush);
    DeleteObject(pen);
    DeleteObject(brush);
}

void draw_popup_switch(HDC dc, RECT rect, bool value, bool hovered = false) {
    const int height = rect.bottom - rect.top;
    const int radius = std::max(6, height / 2);
    fill_ui_surface(dc, rect, value ? g_ui_accent : hovered ? kSurfaceHi : kPanel2, radius);
    stroke_round(dc, rect, value ? g_ui_accent : hovered ? scale_color(g_ui_accent, 0.36) : kBorder, radius, value || hovered ? 2 : 1);

    const int knob_size = std::max(8, height - 6);
    const int knob_top = rect.top + (height - knob_size) / 2;
    RECT knob = value
        ? RECT{rect.right - knob_size - 4, knob_top, rect.right - 4, knob_top + knob_size}
        : RECT{rect.left + 4, knob_top, rect.left + knob_size + 4, knob_top + knob_size};
    fill_ellipse(dc, knob, kKnob);
}

void draw_compact_toggle(HDC dc, RECT rect, bool value, bool active = false) {
    fill_ui_surface(dc, rect, value ? scale_color(g_ui_accent, 0.30) : kPanel2, 6);
    stroke_round(dc, rect, value ? g_ui_accent : active ? scale_color(g_ui_accent, 0.45) : kBorder, 6, value || active ? 2 : 1);
    if (value) {
        RECT mark{rect.left + 5, rect.top + 5, rect.right - 5, rect.bottom - 5};
        fill_round(dc, mark, kKnob, 3);
    }
}

// Multi-segment radio control (one mutually-exclusive choice shown inline).
// Highlights the selected segment with the accent knob; hovered segments lift
// to kSurfaceHi. Segment boundaries match (rect.left + i * seg_w), so on_click
// hit-testing must use the same seg_w = (right - left) / count.
void draw_segmented(HDC dc, RECT rect, const std::vector<std::wstring>& labels, int selected, POINT mouse) {
    const int count = static_cast<int>(labels.size());
    if (count <= 0) {
        return;
    }
    fill_ui_surface(dc, rect, kPanel2, 10);
    stroke_round(dc, rect, kBorder, 10, 1);
    const int seg_w = (rect.right - rect.left) / count;
    for (int i = 0; i < count; ++i) {
        RECT seg{rect.left + i * seg_w, rect.top,
                 i == count - 1 ? rect.right : rect.left + (i + 1) * seg_w, rect.bottom};
        const bool sel = (i == selected);
        const bool hov = point_in(seg, mouse.x, mouse.y);
        RECT knob{seg.left + 3, seg.top + 3, seg.right - 3, seg.bottom - 3};
        if (sel) {
            fill_ui_surface(dc, knob, scale_color(g_ui_accent, 0.22), 8);
            stroke_round(dc, knob, g_ui_accent, 8, 2);
        } else if (hov) {
            fill_ui_surface(dc, knob, kSurfaceHi, 8);
        }
        text(dc, seg, labels[static_cast<std::size_t>(i)], sel ? g_ui_accent : hov ? kText : kMuted,
             DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
}

void draw_tray_caret(HDC dc, RECT rect, COLORREF color = kText, int width = 2) {
    HPEN pen = CreatePen(PS_SOLID, width, color);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    const int center = (rect.left + rect.right) / 2;
    const int top = rect.top + std::max(7, static_cast<int>((rect.bottom - rect.top) / 4));
    const int bottom = rect.bottom - std::max(7, static_cast<int>((rect.bottom - rect.top) / 4));
    MoveToEx(dc, rect.left + 7, bottom, nullptr);
    LineTo(dc, center, top);
    LineTo(dc, rect.right - 7, bottom);
    SelectObject(dc, old_pen);
    DeleteObject(pen);
}

RECT inset(RECT rect, int dx, int dy) {
    rect.left += dx;
    rect.right -= dx;
    rect.top += dy;
    rect.bottom -= dy;
    return rect;
}

bool text_equals_ignore_case(const std::wstring& lhs, const wchar_t* rhs) {
    return CompareStringOrdinal(lhs.c_str(), -1, rhs, -1, TRUE) == CSTR_EQUAL;
}

std::wstring process_name_for_window(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        return {};
    }

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        return {};
    }

    wchar_t path[MAX_PATH]{};
    DWORD size = static_cast<DWORD>(std::size(path));
    std::wstring name;
    if (QueryFullProcessImageNameW(process, 0, path, &size)) {
        name.assign(path, size);
        const auto slash = name.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            name.erase(0, slash + 1);
        }
    }
    CloseHandle(process);
    return name;
}

bool destiny_is_foreground() {
    // This is polled several times per overlay timer tick and per paint, plus on
    // every main-window hotkey tick. The underlying OpenProcess/QueryFullProcessImageName
    // calls are comparatively expensive, so cache the result for a short window. The
    // foreground app never changes faster than a human can perceive, so a sub-frame
    // staleness is invisible while cutting process-handle churn by ~20x. All callers
    // run on the same UI thread, so no synchronization is required.
    constexpr ULONGLONG kCacheLifetimeMs = 200;
    static ULONGLONG cached_at = 0;
    static bool cached_result = false;

    const ULONGLONG now = GetTickCount64();
    if (cached_at != 0 && now - cached_at < kCacheLifetimeMs) {
        return cached_result;
    }

    const auto name = process_name_for_window(GetForegroundWindow());
    cached_result = text_equals_ignore_case(name, L"destiny2.exe") || text_equals_ignore_case(name, L"destiny.exe");
    cached_at = now;
    return cached_result;
}

std::array<bool, 256> g_suppressed_keys{};

void suppress_key_until_released(WPARAM key) {
    if (key < g_suppressed_keys.size()) {
        g_suppressed_keys[static_cast<std::size_t>(key)] = true;
    }
}

void suppress_combo_until_released(const std::vector<core::KeyCode>& keys) {
    for (const auto key : keys) {
        suppress_key_until_released(static_cast<WPARAM>(key));
    }
}

bool key_is_suppressed(int key) {
    if (key < 0 || key >= static_cast<int>(g_suppressed_keys.size())) {
        return false;
    }

    auto& suppressed = g_suppressed_keys[static_cast<std::size_t>(key)];
    if (!suppressed) {
        return false;
    }

    if ((GetAsyncKeyState(key) & 0x8000) == 0) {
        suppressed = false;
        return false;
    }

    return true;
}

bool combo_suppressed(const std::vector<core::KeyCode>& keys) {
    return std::any_of(keys.begin(), keys.end(), [](core::KeyCode key) {
        return key_is_suppressed(static_cast<int>(key));
    });
}

void apply_rounded_window_region(HWND hwnd, int radius) {
    if (!hwnd) {
        return;
    }

    RECT rect{};
    GetClientRect(hwnd, &rect);
    HRGN region = CreateRoundRectRgn(rect.left, rect.top, rect.right + 1, rect.bottom + 1, radius, radius);
    SetWindowRgn(hwnd, region, TRUE);
}

void show_popup_window(HWND hwnd) {
    if (!hwnd) {
        return;
    }

    ShowWindow(hwnd, SW_SHOW);
    SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    // Embedded views live inside the shell: taking foreground would yank focus
    // away from the main window they are drawn in.
    if ((GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) == 0) {
        SetForegroundWindow(hwnd);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

bool popup_is_open(HWND hwnd) {
    return hwnd && IsWindowVisible(hwnd) != FALSE;
}

std::wstring hex_from_color(COLORREF color) {
    std::wostringstream out;
    out << L"#" << std::uppercase << std::hex << std::setfill(L'0')
        << std::setw(2) << static_cast<int>(GetRValue(color))
        << std::setw(2) << static_cast<int>(GetGValue(color))
        << std::setw(2) << static_cast<int>(GetBValue(color));
    return out.str();
}

std::optional<COLORREF> color_from_hex_text(std::wstring value) {
    value.erase(std::remove_if(value.begin(), value.end(), [](wchar_t ch) {
        return std::iswspace(ch) != 0;
    }), value.end());

    if (!value.empty() && value.front() == L'#') {
        value.erase(value.begin());
    }
    if (value.size() != 6 || !std::all_of(value.begin(), value.end(), [](wchar_t ch) {
            return std::iswxdigit(ch) != 0;
        })) {
        return std::nullopt;
    }

    const auto parsed = std::stoul(value, nullptr, 16);
    return RGB((parsed >> 16) & 0xFF, (parsed >> 8) & 0xFF, parsed & 0xFF);
}

std::optional<std::wstring> clipboard_text(HWND owner) {
    if (!OpenClipboard(owner)) {
        return std::nullopt;
    }

    std::optional<std::wstring> result;
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (data) {
        if (auto* text = static_cast<const wchar_t*>(GlobalLock(data))) {
            result = text;
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    return result;
}

bool set_clipboard_text(HWND owner, const std::wstring& value) {
    if (!OpenClipboard(owner)) {
        return false;
    }

    bool ok = false;
    EmptyClipboard();
    const SIZE_T bytes = (value.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (auto* text = static_cast<wchar_t*>(GlobalLock(data))) {
            std::memcpy(text, value.c_str(), bytes);
            GlobalUnlock(data);
            // On success the clipboard owns the handle; free it only on failure.
            ok = SetClipboardData(CF_UNICODETEXT, data) != nullptr;
        }
        if (!ok) {
            GlobalFree(data);
        }
    }
    CloseClipboard();
    return ok;
}

int parse_number_text(const std::wstring& text_value, int fallback, int min_value, int max_value) {
    if (text_value.empty()) {
        return fallback;
    }

    try {
        return std::clamp(std::stoi(text_value), min_value, max_value);
    } catch (...) {
        return fallback;
    }
}

HICON load_app_icon(HINSTANCE instance, int width, int height) {
    return reinterpret_cast<HICON>(LoadImageW(
        instance,
        MAKEINTRESOURCEW(IDI_BOBLIMT_APP),
        IMAGE_ICON,
        width,
        height,
        LR_DEFAULTCOLOR | LR_SHARED));
}

std::wstring lower_copy(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return value;
}

bool wide_equals_ignore_case(const std::wstring& lhs, const std::wstring& rhs) {
    return CompareStringOrdinal(lhs.c_str(), -1, rhs.c_str(), -1, TRUE) == CSTR_EQUAL;
}

std::filesystem::path app_directory() {
    std::wstring buffer(MAX_PATH, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    while (length == buffer.size()) {
        buffer.resize(buffer.size() * 2);
        length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    }
    buffer.resize(length);
    return std::filesystem::path(buffer).parent_path();
}

std::filesystem::path ahk_directory() {
    const auto directory = app_directory() / L"Ahk";
    std::error_code ignored;
    std::filesystem::create_directories(directory, ignored);
    return directory;
}

struct AhkDetectionContext {
    std::filesystem::path directory;
    std::vector<AhkManagerWindow::Script>* scripts = nullptr;
};

BOOL CALLBACK enum_ahk_windows(HWND hwnd, LPARAM lparam) {
    auto* context = reinterpret_cast<AhkDetectionContext*>(lparam);
    if (!context || !context->scripts) {
        return TRUE;
    }

    const int length = GetWindowTextLengthW(hwnd);
    if (length <= 0) {
        return TRUE;
    }

    std::wstring title(static_cast<std::size_t>(length + 1), L'\0');
    GetWindowTextW(hwnd, title.data(), length + 1);
    title.resize(static_cast<std::size_t>(length));
    if (title.find(L"AutoHotkey") == std::wstring::npos) {
        return TRUE;
    }

    const auto split = title.find(L" - ");
    if (split == std::wstring::npos) {
        return TRUE;
    }

    const std::wstring script_title = title.substr(0, split);
    const std::wstring title_lower = lower_copy(script_title);
    const std::wstring directory_lower = lower_copy(context->directory.wstring());
    if (title_lower.find(directory_lower) == std::wstring::npos && directory_lower.find(title_lower) == std::wstring::npos) {
        return TRUE;
    }

    const auto filename = std::filesystem::path(script_title).filename().wstring();
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        return TRUE;
    }

    for (auto& script : *context->scripts) {
        if (wide_equals_ignore_case(script.name, filename)) {
            script.pid = pid;
            break;
        }
    }
    return TRUE;
}

constexpr int kAhkRowHeight = 46;

std::vector<AhkManagerWindow::Script> load_ahk_scripts() {
    std::vector<AhkManagerWindow::Script> scripts;
    const auto directory = ahk_directory();
    std::error_code ignored;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ignored)) {
        if (ignored || !entry.is_regular_file(ignored)) {
            continue;
        }
        if (wide_equals_ignore_case(entry.path().extension().wstring(), L".ahk")) {
            scripts.push_back({entry.path().filename().wstring(), 0});
        }
    }

    std::sort(scripts.begin(), scripts.end(), [](const auto& lhs, const auto& rhs) {
        return lower_copy(lhs.name) < lower_copy(rhs.name);
    });

    AhkDetectionContext context{directory, &scripts};
    EnumWindows(enum_ahk_windows, reinterpret_cast<LPARAM>(&context));
    return scripts;
}

bool start_ahk_script(const std::wstring& name, DWORD& pid) {
    const auto directory = ahk_directory();
    const auto path = directory / name;
    if (!std::filesystem::exists(path)) {
        return false;
    }

    const auto working_directory = directory.wstring();
    SHELLEXECUTEINFOW execute{};
    execute.cbSize = sizeof(execute);
    execute.fMask = SEE_MASK_NOCLOSEPROCESS;
    execute.lpFile = path.c_str();
    execute.lpDirectory = working_directory.c_str();
    execute.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&execute)) {
        return false;
    }

    pid = execute.hProcess ? GetProcessId(execute.hProcess) : 0;
    if (execute.hProcess) {
        CloseHandle(execute.hProcess);
    }
    return true;
}

bool stop_ahk_script(DWORD pid) {
    if (pid == 0) {
        return false;
    }

    HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (!process) {
        return GetLastError() == ERROR_INVALID_PARAMETER;
    }

    const bool terminated = TerminateProcess(process, 0) != FALSE;
    if (terminated) {
        WaitForSingleObject(process, 3000);
    }
    CloseHandle(process);
    return terminated;
}

} // namespace

// Declared in KeyDisplay.h. The low-level keyboard hook lives in this
// translation unit, so the key display borrows its state rather than installing
// a second hook — two LL hooks would double the per-keystroke work Windows does
// on the input path.
bool key_display_key_down(int vk) {
    return key_held_now(vk);
}

RECT OverlayWindow::run_timer_rect() const {
    return {
        settings_.run_timer_position.x,
        settings_.run_timer_position.y,
        settings_.run_timer_position.x + std::max<LONG>(140, settings_.run_timer_size.cx),
        settings_.run_timer_position.y + std::max<LONG>(44, settings_.run_timer_size.cy)
    };
}

RECT OverlayWindow::first_input_timer_rect() const {
    return {
        settings_.first_input_timer_position.x,
        settings_.first_input_timer_position.y,
        settings_.first_input_timer_position.x + std::max<LONG>(kFirstInputMinWidth, settings_.first_input_timer_size.cx),
        settings_.first_input_timer_position.y + std::max<LONG>(kFirstInputMinHeight, settings_.first_input_timer_size.cy)
    };
}

std::wstring OverlayWindow::first_input_timer_text(const run::FirstInputSnapshot& snapshot) const {
    if (snapshot.state == run::FirstInputState::Armed) {
        return L"READY";
    }

    const long long ms = std::max<long long>(0, snapshot.elapsed_ms);
    const long long total_seconds = ms / 1000;
    const long long tenths = (ms % 1000) / 100;
    const long long hours = total_seconds / 3600;
    const long long minutes = (total_seconds % 3600) / 60;
    const long long seconds = total_seconds % 60;

    std::wostringstream out;
    if (hours > 0) {
        out << hours << L':';
        if (minutes < 10) out << L'0';
        out << minutes << L':';
        if (seconds < 10) out << L'0';
        out << seconds;
    } else {
        if (minutes < 10) out << L'0';
        out << minutes << L':';
        if (seconds < 10) out << L'0';
        out << seconds << L'.' << tenths;
    }
    return out.str();
}

void OverlayWindow::draw_first_input_timer(HDC dc, const RECT& client) {
    (void)client;
    if (!first_input_widget_visible()) {
        return;
    }

    const auto snapshot = first_input_.snapshot();
    const auto text = first_input_timer_text(snapshot);
    RECT badge = first_input_timer_rect();

    const int box_w = std::max(1L, badge.right - badge.left);
    const int box_h = std::max(1L, badge.bottom - badge.top);
    int font_points = std::clamp((box_h * 7) / 18, 11, 30);
    HGDIOBJ old_font = SelectObject(dc, cached_font(font_points, FW_BOLD));
    for (int guard = 0; guard < 8; ++guard) {
        const auto size = overlay_text_size(dc, text);
        if (size.cx <= box_w - 16 || font_points <= 8) {
            break;
        }
        SelectObject(dc, cached_font(--font_points, FW_BOLD));
    }

    overlay_fill_round(dc, badge, settings_.transparent_backgrounds ? kTransparentKey : kOverlayFill, 8);
    overlay_stroke_round(dc, badge, settings_.accent_color, 8, 3);
    // Idle/paused read as a dim, stopped clock; armed/running glow in the accent.
    const COLORREF idle_color = RGB(120, 122, 132);
    const bool stopped = snapshot.state == run::FirstInputState::Idle ||
                         snapshot.state == run::FirstInputState::Paused;
    SetTextColor(dc, stopped ? idle_color : settings_.accent_color);
    DrawTextW(dc, text.c_str(), -1, &badge, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(dc, old_font);
}

RegionEditorWindow::RegionEditorWindow(OverlayWindow& overlay, OverlaySettings& editing, config::Config& config, std::filesystem::path config_path)
    : overlay_(overlay),
      editing_(editing),
      config_(config),
      config_path_(std::move(config_path)) {}

bool RegionEditorWindow::create(HINSTANCE instance, HWND owner) {
    instance_ = instance;

    WNDCLASSW wc{};
    wc.lpfnWndProc = RegionEditorWindow::window_proc;
    wc.hInstance = instance_;
    wc.lpszClassName = L"BobLimtRegionEditor";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    const int width = GetSystemMetrics(SM_CXSCREEN);
    const int height = GetSystemMetrics(SM_CYSCREEN);
    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        wc.lpszClassName,
        L"BobLimt Overlay Region",
        WS_POPUP,
        0,
        0,
        width,
        height,
        owner,
        nullptr,
        instance_,
        this);
    if (!hwnd_) {
        return false;
    }

    SetLayeredWindowAttributes(hwnd_, kTransparentKey, 180, LWA_COLORKEY | LWA_ALPHA);
    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);
    return true;
}

void RegionEditorWindow::show() {
    if (hwnd_) {
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

HWND RegionEditorWindow::hwnd() const {
    return hwnd_;
}

LRESULT CALLBACK RegionEditorWindow::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<RegionEditorWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = reinterpret_cast<RegionEditorWindow*>(create->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }
    return self ? self->handle_message(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT RegionEditorWindow::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint();
        return 0;
    case WM_NCHITTEST:
        return HTCLIENT;
    case WM_LBUTTONDOWN:
        begin_drag(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
    case WM_MOUSEMOVE:
        drag_to(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
    case WM_LBUTTONUP:
        end_drag();
        return 0;
    case WM_KEYDOWN:
        if (wparam == VK_ESCAPE) {
            DestroyWindow(hwnd_);
            return 0;
        }
        return 0;
    case WM_DESTROY:
        hwnd_ = nullptr;
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
}

RECT RegionEditorWindow::timer_rect() const {
    return {
        editing_.timer_position.x,
        editing_.timer_position.y,
        editing_.timer_position.x + std::max(120L, editing_.timer_size.cx),
        editing_.timer_position.y + std::max(42L, editing_.timer_size.cy)
    };
}

RECT RegionEditorWindow::clears_rect() const {
    return {
        editing_.raid_clears_position.x,
        editing_.raid_clears_position.y,
        editing_.raid_clears_position.x + std::max(120L, editing_.raid_clears_size.cx),
        editing_.raid_clears_position.y + std::max(42L, editing_.raid_clears_size.cy)
    };
}

RECT RegionEditorWindow::net_monitor_rect() const {
    return {
        editing_.net_monitor_position.x,
        editing_.net_monitor_position.y,
        editing_.net_monitor_position.x + std::max<LONG>(kNetMonitorMinWidth, editing_.net_monitor_size.cx),
        editing_.net_monitor_position.y + std::max<LONG>(kNetMonitorMinHeight, editing_.net_monitor_size.cy)
    };
}

RECT RegionEditorWindow::first_input_timer_rect() const {
    return {
        editing_.first_input_timer_position.x,
        editing_.first_input_timer_position.y,
        editing_.first_input_timer_position.x + std::max<LONG>(kFirstInputMinWidth, editing_.first_input_timer_size.cx),
        editing_.first_input_timer_position.y + std::max<LONG>(kFirstInputMinHeight, editing_.first_input_timer_size.cy)
    };
}

RECT RegionEditorWindow::key_display_rect() const {
    // Sized from the scale percent, exactly as the live window does.
    const SIZE size = key_display_size(editing_.key_display_scale, editing_.key_display_visible_mask);
    return {
        editing_.key_display_position.x,
        editing_.key_display_position.y,
        editing_.key_display_position.x + size.cx,
        editing_.key_display_position.y + size.cy
    };
}

RECT RegionEditorWindow::run_timer_rect() const {
    return {
        editing_.run_timer_position.x,
        editing_.run_timer_position.y,
        editing_.run_timer_position.x + std::max<LONG>(140, editing_.run_timer_size.cx),
        editing_.run_timer_position.y + std::max<LONG>(44, editing_.run_timer_size.cy)
    };
}

RECT RegionEditorWindow::target_rect(DragTarget target) const {
    switch (target) {
    case DragTarget::Timer:
        return timer_rect();
    case DragTarget::Clears:
        return clears_rect();
    case DragTarget::Modules:
        return editing_.active_region;
    case DragTarget::NetMonitor:
        return net_monitor_rect();
    case DragTarget::FirstInput:
        return first_input_timer_rect();
    case DragTarget::KeyDisplay:
        return key_display_rect();
    case DragTarget::RunTimer:
        return run_timer_rect();
    default:
        return {0, 0, 0, 0};
    }
}

RECT RegionEditorWindow::hide_button_rect(DragTarget target) const {
    const auto rect = target_rect(target);
    return {rect.left + 8, rect.top + 8, rect.left + 34, rect.top + 32};
}

RECT RegionEditorWindow::resize_handle_rect(DragTarget target) const {
    const auto rect = target_rect(target);
    return {rect.right - 26, rect.bottom - 26, rect.right - 8, rect.bottom - 8};
}

RegionEditorWindow::DragTarget RegionEditorWindow::target_at(int x, int y) const {
    if (point_in(timer_rect(), x, y)) {
        return DragTarget::Timer;
    }
    if (point_in(clears_rect(), x, y)) {
        return DragTarget::Clears;
    }
    if (point_in(editing_.active_region, x, y)) {
        return DragTarget::Modules;
    }
    if (point_in(net_monitor_rect(), x, y)) {
        return DragTarget::NetMonitor;
    }
    if (point_in(first_input_timer_rect(), x, y)) {
        return DragTarget::FirstInput;
    }
    if (point_in(key_display_rect(), x, y)) {
        return DragTarget::KeyDisplay;
    }
    if (point_in(run_timer_rect(), x, y)) {
        return DragTarget::RunTimer;
    }
    return DragTarget::None;
}

void RegionEditorWindow::toggle_target_visibility(DragTarget target) {
    switch (target) {
    case DragTarget::Timer:
        editing_.show_timer = !editing_.show_timer;
        break;
    case DragTarget::Clears: {
        // The clears block hosts both counters; the editor toggle flips the
        // whole block on/off (per-counter control lives on the Overlay page).
        const bool any = editing_.show_raid_clears || editing_.show_dungeon_clears;
        editing_.show_raid_clears = !any;
        editing_.show_dungeon_clears = !any;
        break;
    }
    case DragTarget::Modules:
        editing_.show_modules = !editing_.show_modules;
        break;
    case DragTarget::NetMonitor:
        editing_.show_net_monitor = !editing_.show_net_monitor;
        break;
    case DragTarget::FirstInput:
        editing_.show_first_input_timer = !editing_.show_first_input_timer;
        break;
    case DragTarget::KeyDisplay:
        editing_.show_key_display = !editing_.show_key_display;
        // Persist immediately: the on-exit config save would otherwise write
        // back the stale value and the toggle would revert on next launch.
        config_.overlay_ui.show_key_display = editing_.show_key_display;
        config_.save(config_path_);
        break;
    case DragTarget::RunTimer:
        editing_.show_run_timer = !editing_.show_run_timer;
        break;
    default:
        break;
    }
    overlay_.set_settings(editing_);
}

void RegionEditorWindow::set_target_size(DragTarget target, int width, int height) {
    width = std::max(48, width);
    height = std::max(42, height);
    switch (target) {
    case DragTarget::Timer:
        editing_.timer_size = {std::max(88, width), std::max(34, height)};
        break;
    case DragTarget::Clears:
        editing_.raid_clears_size = {std::max(118, width), std::max(38, height)};
        break;
    case DragTarget::Modules:
        editing_.active_region.right = editing_.active_region.left + std::max(74, width);
        editing_.active_region.bottom = editing_.active_region.top + std::max(editing_.module_style == ModuleStyle::Bar ? 16 : 64, height);
        break;
    case DragTarget::NetMonitor:
        editing_.net_monitor_size = {std::max(kNetMonitorMinWidth, width), std::max(kNetMonitorMinHeight, height)};
        break;
    case DragTarget::FirstInput:
        editing_.first_input_timer_size = {std::max(kFirstInputMinWidth, width), std::max(kFirstInputMinHeight, height)};
        break;
    case DragTarget::KeyDisplay:
        // The cluster has a fixed aspect, so the corner grip drives the scale
        // percent rather than a free width/height.
        editing_.key_display_scale = key_display_scale_for_width(width, editing_.key_display_visible_mask);
        break;
    case DragTarget::RunTimer:
        editing_.run_timer_size = {std::max(140, width), std::max(44, height)};
        break;
    default:
        break;
    }
}

void RegionEditorWindow::paint() {
    BufferedPaint buffered(hwnd_);
    HDC dc = buffered.dc();
    RECT client = buffered.client();

    HBRUSH transparent = CreateSolidBrush(kTransparentKey);
    FillRect(dc, &client, transparent);
    DeleteObject(transparent);

    if (dx::init()) {
        dx::Canvas canvas(dc, client);
        if (canvas) {
            POINT cursor{};
            GetCursorPos(&cursor);
            ScreenToClient(hwnd_, &cursor);
            const auto hovered = [&](const RECT& r) { return point_in(r, cursor.x, cursor.y); };

            // Toolbar. Geometry matches begin_drag, so the buttons stay live.
            const RECT bar{24, 20, 488, 66};
            canvas.fill_round(bar, theme::kSurface, theme::kRadiusCard);
            widgets::icon(canvas, RECT{38, 33, 56, 51}, widgets::Icon::Mark, theme::accent());
            canvas.text(RECT{66, 20, 476, 44}, L"Position your overlay",
                        dx::TextStyle{dx::Face::UiMedium, theme::kSizeBody, theme::kText});
            canvas.text(RECT{66, 40, 476, 60},
                        L"Drag to move · corner to resize · H to hide",
                        dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted});

            const RECT save_rect{client.right - 202, 20, client.right - 112, 56};
            const RECT close_rect{client.right - 96, 20, client.right - 56, 56};
            widgets::button(canvas, save_rect, L"Save", widgets::ButtonKind::Primary,
                            hovered(save_rect));
            canvas.fill_round(close_rect, theme::kRaised, theme::kRadiusButton);
            const int ccx = (close_rect.left + close_rect.right) / 2;
            const int ccy = (close_rect.top + close_rect.bottom) / 2;
            widgets::icon(canvas, RECT{ccx - 8, ccy - 8, ccx + 8, ccy + 8}, widgets::Icon::Close,
                          hovered(close_rect) ? theme::kText : theme::kText2, 1.8f);

            const auto block = [&](DragTarget target, const std::wstring& label, bool visible) {
                const RECT rect = target_rect(target);
                // Opaque fill: this window colour-keys its background, so alpha
                // would not survive the composite.
                canvas.fill_round(rect, theme::kScrim, 9.0f);
                if (visible) {
                    canvas.stroke_round(rect, theme::accent(), 9.0f, 1.0f);
                } else {
                    canvas.stroke_round(rect, theme::kHairline, 9.0f, 1.0f);
                }

                canvas.text(rect, visible ? label : label + L" · hidden",
                            dx::TextStyle{dx::Face::Ui, theme::kSizeCaption,
                                          visible ? theme::kText : theme::kFaint},
                            dx::HAlign::Center, dx::VAlign::Middle);

                const RECT hide = hide_button_rect(target);
                canvas.fill_round(hide, visible ? theme::kRaised : theme::accent_dim(), 6.0f);
                widgets::icon(canvas, RECT{hide.left + 3, hide.top + 3, hide.right - 3,
                                           hide.bottom - 3},
                              visible ? widgets::Icon::Eye : widgets::Icon::EyeOff,
                              visible ? theme::kText2 : theme::accent(), 1.6f);

                // Corner grip: three ticks, same idea as before but drawn as
                // geometry so it stays crisp.
                const RECT grip = resize_handle_rect(target);
                const COLORREF grip_color = visible ? theme::accent() : theme::kMuted;
                for (int i = 0; i < 3; ++i) {
                    const float offset = 5.0f + i * 5.0f;
                    const dx::Pt points[2] = {
                        {static_cast<float>(grip.left) + offset,
                         static_cast<float>(grip.bottom) - 4.0f},
                        {static_cast<float>(grip.right) - 4.0f,
                         static_cast<float>(grip.top) + offset}};
                    canvas.polyline(points, 2, false, grip_color, 1.4f);
                }
            };

            block(DragTarget::Timer, L"Timer", editing_.show_timer);
            block(DragTarget::Clears, L"Clears",
                  editing_.show_raid_clears || editing_.show_dungeon_clears);
            block(DragTarget::Modules, L"Modules", editing_.show_modules);
            block(DragTarget::NetMonitor, L"Net monitor", editing_.show_net_monitor);
            block(DragTarget::FirstInput, config_.first_input_timer_enabled ? L"Input timer" : L"Input timer (off)", editing_.show_first_input_timer);
            block(DragTarget::KeyDisplay, L"Key display", editing_.show_key_display);
            block(DragTarget::RunTimer, config_.run_timer_enabled ? L"Run timer" : L"Run timer (off)", editing_.show_run_timer);
            return;
        }
    }

    HFONT title_font = make_font(12, FW_SEMIBOLD);
    HGDIOBJ old_font = SelectObject(dc, title_font);
    draw_popup_card(dc, {24, 20, 488, 66}, true, false, 14);
    draw_accent_symbol(dc, {36, 31, 60, 55}, "Design", g_ui_accent, 2);
    text(dc, {68, 20, 440, 66}, L"Drag blocks. Use H to hide/show and the corner to resize.", kText);

    RECT save_rect{client.right - 202, 20, client.right - 112, 56};
    RECT close_rect{client.right - 96, 20, client.right - 56, 56};
    draw_popup_button(dc, save_rect, L"Save", true, false, 12);
    draw_popup_card(dc, close_rect, false, false, 12);
    draw_close_icon(dc, close_rect, kText, 2);
    SelectObject(dc, old_font);
    DeleteObject(title_font);

    HFONT font = make_font(12, FW_SEMIBOLD);
    old_font = SelectObject(dc, font);
    const auto button = [&](RECT rect, const std::wstring& label, bool active = false) {
        draw_popup_button(dc, rect, label, active, false, 7);
    };
    const auto draw_block = [&](DragTarget target, const std::wstring& label, bool visible) {
        const RECT rect = target_rect(target);
        const auto draw_grip = [&](RECT grip) {
            HPEN pen = CreatePen(PS_SOLID, 1, visible ? g_ui_accent : kMuted);
            HGDIOBJ old_pen = SelectObject(dc, pen);
            MoveToEx(dc, grip.left + 5, grip.bottom - 4, nullptr);
            LineTo(dc, grip.right - 4, grip.top + 5);
            MoveToEx(dc, grip.left + 10, grip.bottom - 4, nullptr);
            LineTo(dc, grip.right - 4, grip.top + 10);
            MoveToEx(dc, grip.left + 15, grip.bottom - 4, nullptr);
            LineTo(dc, grip.right - 4, grip.top + 15);
            SelectObject(dc, old_pen);
            DeleteObject(pen);
        };
        draw_popup_card(dc, rect, visible, false, 8);
        text(dc, inset(rect, 10, 36), visible ? label : label + L" hidden", visible ? kText : kMuted,
             DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        button(hide_button_rect(target), L"H", !visible);
        const auto resize = resize_handle_rect(target);
        draw_grip(resize);
    };
    draw_block(DragTarget::Timer, L"Timer", editing_.show_timer);
    draw_block(DragTarget::Clears, L"Clears", editing_.show_raid_clears || editing_.show_dungeon_clears);
    draw_block(DragTarget::Modules, L"Active Modules", editing_.show_modules);
    draw_block(DragTarget::NetMonitor, L"Net Monitor", editing_.show_net_monitor);
    draw_block(DragTarget::FirstInput, config_.first_input_timer_enabled ? L"Input Timer" : L"Input Timer (off)", editing_.show_first_input_timer);
    draw_block(DragTarget::KeyDisplay, L"Key Display", editing_.show_key_display);
    draw_block(DragTarget::RunTimer, config_.run_timer_enabled ? L"Run Timer" : L"Run Timer (off)", editing_.show_run_timer);
    SelectObject(dc, old_font);
    DeleteObject(font);
}

void RegionEditorWindow::begin_drag(int x, int y) {
    RECT client{};
    GetClientRect(hwnd_, &client);
    if (point_in({client.right - 202, 20, client.right - 112, 56}, x, y)) {
        save();
        return;
    }
    if (point_in({client.right - 96, 20, client.right - 56, 56}, x, y)) {
        DestroyWindow(hwnd_);
        return;
    }

    dragging_ = target_at(x, y);
    if (dragging_ == DragTarget::None) {
        return;
    }

    if (point_in(hide_button_rect(dragging_), x, y)) {
        toggle_target_visibility(dragging_);
        InvalidateRect(hwnd_, nullptr, FALSE);
        dragging_ = DragTarget::None;
        return;
    }

    if (point_in(resize_handle_rect(dragging_), x, y)) {
        drag_mode_ = DragMode::Resize;
    } else {
        drag_mode_ = DragMode::Move;
    }

    const RECT target = target_rect(dragging_);
    drag_offset_ = {x - target.left, y - target.top};
    SetCapture(hwnd_);
}

void RegionEditorWindow::drag_to(int x, int y) {
    if (dragging_ == DragTarget::None) {
        return;
    }

    RECT client{};
    GetClientRect(hwnd_, &client);
    RECT target = target_rect(dragging_);
    if (drag_mode_ == DragMode::Resize) {
        set_target_size(dragging_, x - target.left, y - target.top);
        target = target_rect(dragging_);
        if (target.right > client.right) {
            set_target_size(dragging_, client.right - target.left, target.bottom - target.top);
        }
        if (target.bottom > client.bottom) {
            set_target_size(dragging_, target.right - target.left, client.bottom - target.top);
        }
    } else {
        const int width = std::max(48, static_cast<int>(target.right - target.left));
        const int height = std::max(42, static_cast<int>(target.bottom - target.top));
        const int candidate_x = x - static_cast<int>(drag_offset_.x);
        const int candidate_y = y - static_cast<int>(drag_offset_.y);
        const int left = std::clamp(candidate_x, 0, std::max(0, static_cast<int>(client.right) - width));
        const int top = std::clamp(candidate_y, 0, std::max(0, static_cast<int>(client.bottom) - height));
        if (dragging_ == DragTarget::Timer) {
            editing_.timer_position = {left, top};
        } else if (dragging_ == DragTarget::Clears) {
            editing_.raid_clears_position = {left, top};
        } else if (dragging_ == DragTarget::Modules) {
            editing_.active_region = {left, top, left + width, top + height};
        } else if (dragging_ == DragTarget::NetMonitor) {
            editing_.net_monitor_position = {left, top};
        } else if (dragging_ == DragTarget::FirstInput) {
            editing_.first_input_timer_position = {left, top};
        } else if (dragging_ == DragTarget::KeyDisplay) {
            editing_.key_display_position = {left, top};
        } else if (dragging_ == DragTarget::RunTimer) {
            editing_.run_timer_position = {left, top};
        }
    }

    editing_.icon_mode = IconMode::ConfinedRegion;
    overlay_.set_settings(editing_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void RegionEditorWindow::end_drag() {
    if (dragging_ != DragTarget::None) {
        dragging_ = DragTarget::None;
        ReleaseCapture();
    }
}

void RegionEditorWindow::save() {
    overlay_.set_settings(editing_);
    to_config(editing_, config_.overlay_ui);
    config_.raid_clears_x = editing_.raid_clears_position.x;
    config_.raid_clears_y = editing_.raid_clears_position.y;
    config_.save(config_path_);
    DestroyWindow(hwnd_);
}

// ---- List pages (Modules, Overlay, Settings) -------------------------------

ListPage::ListPage(const wchar_t* class_name) : class_name_(class_name) {}

bool ListPage::create(HINSTANCE instance, HWND owner) {
    instance_ = instance;
    WNDCLASSW wc{};
    wc.lpfnWndProc = ListPage::window_proc;
    wc.hInstance = instance_;
    wc.lpszClassName = class_name_;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    hwnd_ = CreateWindowExW(0, class_name_, L"", WS_CHILD | WS_CLIPSIBLINGS, CW_USEDEFAULT, CW_USEDEFAULT, 440,
                            700, owner, nullptr, instance_, this);
    if (!hwnd_) {
        return false;
    }
    show();
    return true;
}

void ListPage::show() {
    show_popup_window(hwnd_);
}

HWND ListPage::hwnd() const {
    return hwnd_;
}

LRESULT CALLBACK ListPage::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<ListPage*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = reinterpret_cast<ListPage*>(create->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }
    return self ? self->handle_message(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT ListPage::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint();
        return 0;
    case WM_LBUTTONDOWN:
        on_click(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
        if (dragging_ >= 0) {
            dragging_ = -1;
            if (message != WM_CAPTURECHANGED && GetCapture() == hwnd_) {
                ReleaseCapture();
            }
        }
        return 0;
    case WM_MOUSEMOVE: {
        cursor_ = POINT{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        if (dragging_ >= 0) {
            if ((wparam & MK_LBUTTON) != 0) {
                on_drag(cursor_.x);
            } else {
                dragging_ = -1;
            }
        }
        if (!tracking_) {
            TRACKMOUSEEVENT event{sizeof(event), TME_LEAVE, hwnd_, 0};
            TrackMouseEvent(&event);
            tracking_ = true;
        }
        if (dragging_ < 0) {
            tip_.track(hwnd_, hint_at(cursor_.x, cursor_.y));
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSELEAVE:
        cursor_ = POINT{-1000, -1000};
        tracking_ = false;
        tip_.reset();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_MOUSEWHEEL: {
        tip_.dismiss();
        int content = 0;
        const RECT body = area();
        (void)settings_list::place(rows(), body, 0, &content);
        const int range = settings_list::max_scroll(content, body);
        scroll_ = std::clamp(scroll_ - (GET_WHEEL_DELTA_WPARAM(wparam) / WHEEL_DELTA) * 48, 0, range);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN:
        if (edit_id_ >= 0 && wparam == L'V' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
            paste();
        }
        return 0;
    case WM_CHAR:
        on_char(wparam);
        return 0;
    case WM_PASTE:
        paste();
        return 0;
    case WM_KILLFOCUS:
        if (edit_id_ >= 0) {
            finish_edit(true);
        }
        return 0;
    case WM_TIMER:
        if (wparam == widgets::anim::kTimerId) {
            widgets::anim::tick(hwnd_);
        }
        return 0;
    case WM_DESTROY:
        widgets::anim::forget(this);
        hwnd_ = nullptr;
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
}

RECT ListPage::area() const {
    RECT client{};
    GetClientRect(hwnd_, &client);
    // Room on the right for the scrollbar.
    return RECT{popup::kPad, 6, client.right - popup::kPad - 8, client.bottom - 12};
}

void ListPage::paint() {
    BufferedPaint buffered(hwnd_);
    HDC dc = buffered.dc();
    RECT client = buffered.client();
    if (!dx::init()) {
        return;
    }
    dx::Canvas canvas(dc, client);
    if (!canvas) {
        return;
    }
    canvas.clear(theme::kWindow);

    const RECT body = area();
    auto list = rows();
    int content = 0;
    (void)settings_list::place(list, body, 0, &content);
    scroll_ = std::clamp(scroll_, 0, settings_list::max_scroll(content, body));
    const auto rects = settings_list::place(list, body, scroll_);
    settings_list::paint(canvas, list, rects, body, cursor_, this);

    canvas.push_clip(body);
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (list[i].kind == Kind::Custom) {
            paint_custom(canvas, list[i], rects[i], cursor_);
        }
    }
    canvas.pop_clip();
    settings_list::paint_scrollbar(canvas, body, scroll_, content);
    widgets::anim::schedule(hwnd_, this);
}

std::wstring ListPage::hint_at(int x, int y) {
    const RECT body = area();
    if (x < body.left || x >= body.right || y < body.top || y >= body.bottom) {
        return {};
    }
    const auto list = rows();
    const auto rects = settings_list::place(list, body, scroll_);
    for (std::size_t i = 0; i < list.size(); ++i) {
        const RECT& r = rects[i];
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
            return list[i].hint;
        }
    }
    return {};
}

void ListPage::on_click(int x, int y) {
    tip_.dismiss();
    const RECT body = area();
    const auto list = rows();
    const auto rects = settings_list::place(list, body, scroll_);
    const auto hit = settings_list::hit(list, rects, body, x, y);

    // Clicking anywhere but the field being edited commits it.
    if (edit_id_ >= 0) {
        if (hit.row >= 0 && list[static_cast<std::size_t>(hit.row)].id == edit_id_) {
            return;
        }
        finish_edit(true);
    }
    if (hit.row < 0) {
        return;
    }

    const Row& row = list[static_cast<std::size_t>(hit.row)];
    const RECT rect = rects[static_cast<std::size_t>(hit.row)];
    switch (row.kind) {
    case Kind::Slider:
        dragging_ = row.id;
        SetCapture(hwnd_);
        slide(row.id, settings_list::slider_fraction(row, rect, x));
        break;
    case Kind::Custom:
        click_custom(row, rect, x, y);
        break;
    case Kind::Segmented:
        if (hit.part >= 0 && hit.part != row.selected) {
            activate(row.id, hit.part);
        }
        break;
    default:
        activate(row.id, hit.part);
        break;
    }
    if (hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void ListPage::on_drag(int x) {
    const RECT body = area();
    const auto list = rows();
    const auto rects = settings_list::place(list, body, scroll_);
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (list[i].id == dragging_ && list[i].kind == Kind::Slider) {
            slide(dragging_, settings_list::slider_fraction(list[i], rects[i], x));
            return;
        }
    }
}

void ListPage::begin_edit(int id, const std::wstring& text, bool digits_only, std::size_t limit) {
    edit_id_ = id;
    edit_buffer_ = text;
    edit_digits_ = digits_only;
    edit_hex_ = false;
    edit_decimal_ = false;
    edit_limit_ = limit;
    edit_replace_ = true;
    SetFocus(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void ListPage::set_edit_hex(bool hex) {
    edit_hex_ = hex;
}

void ListPage::set_edit_decimal(bool decimal) {
    edit_decimal_ = decimal;
}

bool ListPage::editing(int id) const {
    return edit_id_ == id;
}

std::wstring ListPage::edit_text(int id, const std::wstring& shown) const {
    return edit_id_ == id ? edit_buffer_ + L"|" : shown;
}

void ListPage::finish_edit(bool commit) {
    const int id = edit_id_;
    const std::wstring text = edit_buffer_;
    edit_id_ = -1;
    edit_buffer_.clear();
    if (commit && id >= 0) {
        commit_edit(id, text);
    }
    if (hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void ListPage::on_char(WPARAM key) {
    if (edit_id_ < 0) {
        return;
    }
    if (key == VK_RETURN) {
        finish_edit(true);
        return;
    }
    if (key == VK_ESCAPE) {
        finish_edit(false);
        return;
    }
    if (key == VK_BACK) {
        if (edit_replace_) {
            edit_buffer_.clear();
        } else if (!edit_buffer_.empty()) {
            edit_buffer_.pop_back();
        }
        edit_replace_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    auto ch = static_cast<wchar_t>(key);
    if (edit_decimal_ && ch == L',') {
        ch = L'.';
    }
    const bool decimal_point =
        edit_decimal_ && ch == L'.' && (edit_replace_ || edit_buffer_.find(L'.') == std::wstring::npos);
    const bool accept = edit_hex_      ? (ch == L'#' || std::iswxdigit(static_cast<wint_t>(ch)) != 0)
                        : edit_decimal_ ? ((ch >= L'0' && ch <= L'9') || decimal_point)
                        : edit_digits_ ? (ch >= L'0' && ch <= L'9')
                                       : (ch >= 32 && ch != 127);
    if (!accept) {
        return;
    }
    if (edit_replace_) {
        edit_buffer_.clear();
        edit_replace_ = false;
    }
    if (edit_buffer_.size() < edit_limit_) {
        edit_buffer_.push_back(edit_hex_ ? static_cast<wchar_t>(std::towupper(static_cast<wint_t>(ch))) : ch);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void ListPage::paste() {
    if (edit_id_ < 0) {
        return;
    }
    const auto text = clipboard_text(hwnd_);
    if (!text) {
        return;
    }
    edit_buffer_.clear();
    edit_replace_ = false;
    for (wchar_t ch : *text) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') {
            continue;
        }
        if (edit_decimal_) {
            if (ch == L',') {
                ch = L'.';
            }
            const bool digit = ch >= L'0' && ch <= L'9';
            if (!digit && !(ch == L'.' && edit_buffer_.find(L'.') == std::wstring::npos)) {
                continue;
            }
        } else if (edit_digits_ && !edit_hex_ && (ch < L'0' || ch > L'9')) {
            continue;
        }
        if (edit_buffer_.size() < edit_limit_) {
            edit_buffer_.push_back(ch);
        }
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

namespace {

// Row ids on the Modules page.
enum ModulesRow : int {
    kModPveBuffer = 1,
    kModPveResync,
    kModPvpBuffer,
    kModPvpResync,
    kModApiUntick,
    kMod30kReplay,
    kMod30kUntick,
    kModSuperStall,
    kModSuperUntick,
    kModLoadDuration,
    kModLoadAuto,
    kModLoadKeepalive,
    kModFpsCap,
    kModFpsAuto,
    kModFpsGame,
    kModShotUntick,
    kModShotHold,
    kModWitUse7500,
    kModWit7500,
    kModWitUlLead,
    kModWitClick1,
    kModWitClick2,
    kModWitClick3,
    kModSkipEnabled,
    kModSkipTrigger,
    kModSkipWindow,
    kModSkipFocus,
    kMod30kSlowUntick,
    kModReinjectDuration,
    kModReinjectPorts,      // the dropdown box
    kModReinjectPort3074,   // its entries
    kModReinjectPort27k,
    kModReinjectPort30k,
    kModReinjectPort7500,
};

// Reinject's Ports entries: the regular ports only (no 30K Slow / Super 30K).
struct ReinjectPort {
    int id;
    int bit;
    const wchar_t* label;
    const wchar_t* caption;
};
constexpr ReinjectPort kReinjectPorts[] = {
    {kModReinjectPort3074, config::kReinject3074, L"3074", L"buffered packets"},
    {kModReinjectPort27k, config::kReinject27k, L"27K", L"buffered packets"},
    {kModReinjectPort30k, config::kReinject30k, L"30K", L"what 30K Block holds"},
    {kModReinjectPort7500, config::kReinject7500, L"7500", L"what 7500 holds"},
};

std::wstring reinject_ports_text(int ports) {
    std::wstring text;
    for (const auto& port : kReinjectPorts) {
        if (ports & port.bit) {
            if (!text.empty()) {
                text += L" + ";
            }
            text += port.label;
        }
    }
    return text.empty() ? std::wstring(L"none") : text;
}

// A numeric setting: stored in `value`, shown and typed divided by `scale`
// (1000 for values stored in ms but shown in seconds).
struct NumberSpec {
    int id;
    int* value;
    int scale;
    int min_shown;
    int max_shown;
    const wchar_t* unit;
    const wchar_t* zero_text;  // shown for 0 when 0 means off / any
};

std::vector<NumberSpec> module_numbers(config::Config& c) {
    return {
        {kModApiUntick, &c.api_auto_disable_ms, 1000, 0, 3600, L"s", L"off"},
        {kMod30kUntick, &c.instance_auto_disable_ms, 1000, 0, 3600, L"s", L"off"},
        {kMod30kSlowUntick, &c.instance_slow_auto_disable_ms, 1000, 0, 3600, L"s", L"off"},
        {kModSuperStall, &c.instance_super_stall_ms, 1000, 1, 120, L"s", nullptr},
        {kModSuperUntick, &c.instance_super_auto_disable_ms, 1000, 0, 3600, L"s", L"off"},
        {kModLoadDuration, &c.load_manipulation_duration_ms, 1000, 0, 600, L"s", nullptr},
        {kModFpsCap, &c.fps_cap, 1, 1, 1000, L" FPS", nullptr},
        {kModFpsGame, &c.fps_cap_game_fps, 1, 1, 2000, L" FPS", nullptr},
        {kModShotUntick, &c.shot_7500_untick_ms, 1, 0, 60000, L"ms", nullptr},
        {kModShotHold, &c.shot_7500_hold_ms, 1, 0, 60000, L"ms", nullptr},
        {kModWit7500, &c.witness_7500_ms, 1, 0, 60000, L"ms", nullptr},
        {kModWitUlLead, &c.witness_ul_lead_ms, 1, 0, 60000, L"ms", nullptr},
        {kModWitClick1, &c.witness_click1_ms, 1, 0, 60000, L"ms", nullptr},
        {kModWitClick2, &c.witness_click2_ms, 1, 0, 60000, L"ms", nullptr},
        {kModWitClick3, &c.witness_click3_ms, 1, 0, 60000, L"ms", nullptr},
        {kModSkipWindow, &c.ship_skip_search_ms, 1000, 1, 120, L"s", nullptr},
    };
}

std::wstring number_shown(const NumberSpec& spec) {
    if (*spec.value == 0 && spec.zero_text != nullptr) {
        return spec.zero_text;
    }
    return std::to_wstring(*spec.value / spec.scale) + spec.unit;
}

settings_list::Row group_row(const wchar_t* label) {
    settings_list::Row row;
    row.kind = settings_list::Kind::Group;
    row.label = label;
    return row;
}

settings_list::Row toggle_row(int id, const wchar_t* label, bool on, std::wstring caption = {}) {
    settings_list::Row row;
    row.kind = settings_list::Kind::Toggle;
    row.id = id;
    row.label = label;
    row.on = on;
    row.caption = std::move(caption);
    return row;
}

settings_list::Row caption_row(const wchar_t* text, int height = 0) {
    settings_list::Row row;
    row.kind = settings_list::Kind::Caption;
    row.label = text;
    row.height = height;
    return row;
}

settings_list::Row buttons_row(int id, const wchar_t* label, std::vector<std::wstring> options,
                               std::wstring caption = {}) {
    settings_list::Row row;
    row.kind = settings_list::Kind::Buttons;
    row.id = id;
    row.label = label;
    row.options = std::move(options);
    row.caption = std::move(caption);
    return row;
}

settings_list::Row segmented_row(int id, const wchar_t* label, std::vector<std::wstring> options, int selected,
                                 std::wstring caption = {}) {
    settings_list::Row row;
    row.kind = settings_list::Kind::Segmented;
    row.id = id;
    row.label = label;
    row.options = std::move(options);
    row.selected = selected;
    row.caption = std::move(caption);
    return row;
}

settings_list::Row slider_row(int id, const wchar_t* label, int value, int lo, int hi, std::wstring readout) {
    settings_list::Row row;
    row.kind = settings_list::Kind::Slider;
    row.id = id;
    row.label = label;
    row.fraction = static_cast<double>(value - lo) / std::max(1, hi - lo);
    row.value = std::move(readout);
    return row;
}

// Hover tooltips for a page's rows: section headers by their label, every
// other row by its id.
void apply_hints(std::vector<settings_list::Row>& rows,
                 std::initializer_list<std::pair<const wchar_t*, const wchar_t*>> groups,
                 std::initializer_list<std::pair<int, const wchar_t*>> ids) {
    for (auto& row : rows) {
        if (row.kind == settings_list::Kind::Group) {
            for (const auto& [label, hint] : groups) {
                if (row.label == label) {
                    row.hint = hint;
                }
            }
        } else if (row.kind != settings_list::Kind::Caption) {
            for (const auto& [id, hint] : ids) {
                if (row.id == id) {
                    row.hint = hint;
                }
            }
        }
    }
}

}  // namespace

ModulesPage::ModulesPage(interception::InterceptionManager& manager, config::Config& config,
                         std::filesystem::path config_path)
    : ListPage(L"BobLimtModules"), manager_(manager), config_(config), config_path_(std::move(config_path)) {}

std::vector<settings_list::Row> ModulesPage::rows() {
    const auto numbers = module_numbers(config_);
    const auto number = [&](int id, const wchar_t* label, const wchar_t* caption = L"") {
        Row row;
        row.kind = Kind::Number;
        row.id = id;
        row.label = label;
        row.caption = caption;
        for (const auto& spec : numbers) {
            if (spec.id == id) {
                row.value = edit_text(id, number_shown(spec));
            }
        }
        row.editing = editing(id);
        return row;
    };

    std::vector<Row> out;
    out.push_back(group_row(L"3074"));
    out.push_back(toggle_row(kModPveBuffer, L"Buffering", config_.pve.buffer, L"hold blocked packets, replay on untick"));
    out.push_back(toggle_row(kModPveResync, L"Auto resync", config_.pve.auto_resync));

    out.push_back(group_row(L"27K"));
    out.push_back(toggle_row(kModPvpBuffer, L"Buffering", config_.pvp.buffer, L"hold blocked packets, replay on untick"));
    out.push_back(toggle_row(kModPvpResync, L"Auto resync", config_.pvp.auto_resync));

    out.push_back(group_row(L"7500"));
    out.push_back(number(kModApiUntick, L"Auto untick", L"turns itself off after"));
    out.push_back(number(kModShotUntick, L"Shot untick after", L"7500 Shot: from the click down"));
    out.push_back(number(kModShotHold, L"Shot click hold", L"7500 Shot: how long the click is held"));

    out.push_back(group_row(L"30K"));
    out.push_back(toggle_row(kMod30kReplay, L"Replay held packets", config_.instance.buffer, L"on untick"));
    out.push_back(number(kMod30kUntick, L"Auto untick", L"turns itself off after"));

    out.push_back(group_row(L"30K SLOW"));
    out.push_back(number(kMod30kSlowUntick, L"Auto untick", L"turns itself off after"));

    out.push_back(group_row(L"SUPER 30K"));
    out.push_back(number(kModSuperStall, L"Stall length", L"repeat stalls run 1s shorter"));
    out.push_back(number(kModSuperUntick, L"Auto untick", L"turns itself off after"));

    out.push_back(group_row(L"LOAD MANIPULATION"));
    out.push_back(number(kModLoadDuration, L"Duration", L"how long each hold lasts"));
    out.push_back(toggle_row(kModLoadAuto, L"Auto on every load", config_.load_manipulation_auto));
    out.push_back(toggle_row(kModLoadKeepalive, L"Let keepalives through", config_.instance_long_auto_resync,
                             L"lets the instance resync"));

    out.push_back(group_row(L"WITNESS BUTTONS"));
    out.push_back(toggle_row(kModWitUse7500, L"Use 7500", config_.witness_use_7500,
                             config_.witness_use_7500 ? L"7500, click, Escape, then 3074 UL" : L"3074 UL, Escape only"));
    out.push_back(number(kModWit7500, L"Untick 7500 after", L"from Escape"));
    out.back().disabled = !config_.witness_use_7500;
    out.push_back(number(kModWitUlLead, L"Tick UL before untick", L"3074 UL, before 7500 unticks"));
    out.back().disabled = !config_.witness_use_7500;
    out.push_back(number(kModWitClick1, L"Click 1 wait",
                         config_.witness_use_7500 ? L"after 7500 unticks" : L"after Escape"));
    out.push_back(number(kModWitClick2, L"Click 2 wait", L"after click 1"));
    out.push_back(number(kModWitClick3, L"Click 3 wait", L"after click 2"));
    out.push_back(caption_row(config_.witness_use_7500
                                  ? L"One press (Binds > Witness): tick 7500, click, Escape, tick 3074 UL (its set "
                                    L"time before the untick), untick 7500, click 3 times, untick 3074 UL. Press "
                                    L"again to cancel. Only runs with Destiny in front."
                                  : L"One press (Binds > Witness): tick 3074 UL, Escape, click 3 times, untick 3074 "
                                    L"UL. Press again to cancel. Only runs with Destiny in front.",
                              48));

    out.push_back(group_row(L"FPS CAP"));
    out.push_back(number(kModFpsCap, L"Cap", L"while FPS Cap is ticked"));
    out.push_back(toggle_row(kModFpsAuto, L"Auto tune", config_.fps_cap_auto, L"measures frames, does the maths"));
    out.push_back(number(kModFpsGame, L"Your FPS",
                         config_.fps_cap_auto ? L"only if frames can't be measured" : L"what Destiny gets uncapped"));
    {
        std::wstring status;
        if (auto* fps = dynamic_cast<modules::FpsCapModule*>(manager_.module("FpsCap"))) {
            status = fps->status();
        }
        std::wstring caption =
            config_.fps_cap_auto
                ? L"Live cap while ticked (Binds > Game). On tick Destiny runs a few frames uncapped to measure its "
                  L"frame time, then runs exactly one frame per period: ~cap from the first frames, re-checked every "
                  L"frame."
                : L"Live cap while ticked (Binds > Game): Destiny runs for one of its frames, then pauses until the "
                  L"next. Above the cap? Raise Your FPS. Below it? Lower Your FPS.";
        if (!status.empty()) {
            caption += L" Now: " + status + L".";
        }
        out.push_back(caption_row(caption.c_str(), 64));
    }

    out.push_back(group_row(L"DIALOGUE SKIP"));
    out.push_back(toggle_row(kModSkipEnabled, L"Dialogue skip", config_.ship_skip_enabled));
    out.push_back(segmented_row(kModSkipTrigger, L"Trigger", {L"Packet", L"Screen"}, config_.ship_skip_visual ? 1 : 0,
                                config_.ship_skip_visual ? L"screen fades to black" : L"network marker packet"));
    out.push_back(number(kModSkipWindow, L"Watch window", L"after a load starts"));
    out.push_back(toggle_row(kModSkipFocus, L"Auto focus", config_.ship_skip_force_focus, L"bring Destiny to the front"));
    out.push_back(caption_row(L"Runs the Skip profile (Swaps > Skip) when a load's dialogue starts."));

    out.push_back(group_row(L"REINJECT"));
    {
        // Dropdown: the box shows the choice; open, the ports list below it.
        Row box;
        box.kind = Kind::Number;
        box.id = kModReinjectPorts;
        box.label = L"Ports";
        box.caption = reinject_ports_open_ ? L"click to close" : L"click to choose";
        box.value = reinject_ports_text(config_.reinject_ports) + (reinject_ports_open_ ? L"  \u25B4" : L"  \u25BE");
        box.control_width = 220;
        out.push_back(std::move(box));
        if (reinject_ports_open_) {
            for (const auto& port : kReinjectPorts) {
                out.push_back(toggle_row(port.id, port.label, (config_.reinject_ports & port.bit) != 0, port.caption));
            }
        }
        const int duration = config_.reinject_duration_ms;
        out.push_back(slider_row(kModReinjectDuration, L"Duration", duration, 0, 2000,
                                 duration == 0 ? std::wstring(L"once") : std::to_wstring(duration) + L" ms"));
    }
    out.push_back(caption_row(L"One press (Binds > Reinject) sends what the chosen ports are holding. Nothing is "
                              L"unticked. With a duration it keeps letting traffic through for that long.",
                              48));

    // Dialogue skip's rows grey out while it is off (up to the next section).
    bool skip_section = false;
    for (auto& row : out) {
        if (skip_section && row.kind == Kind::Group) {
            break;
        }
        if (row.id == kModSkipEnabled) {
            skip_section = true;
            continue;
        }
        if (skip_section && row.kind != Kind::Caption && !config_.ship_skip_enabled) {
            row.disabled = true;
        }
    }

    apply_hints(
        out,
        {
            {L"3074", L"3074 is the connection to the other players in your activity. Tick it with its binds on "
                      L"the Binds page; these settings change how it behaves while ticked."},
            {L"27K", L"27K is the 27000-range player connection. Tick it with its binds on the Binds page."},
            {L"7500", L"7500 is the connection to Bungie's servers that handles inventory, loot and equips. It always "
                      L"holds what it blocks and sends it on untick, and turns itself off if the server resets "
                      L"the connection."},
            {L"30K", L"30K is the connection to the activity's instance server (port 30000)."},
            {L"SUPER 30K", L"Super 30K stalls the 30000 connection in repeated bursts instead of one long block."},
            {L"LOAD MANIPULATION", L"Holds incoming 30000 traffic for a while so a load (loading screen) plays out "
                                   L"differently. Run it with its bind, or automatically on every load."},
            {L"WITNESS BUTTONS", L"One bind runs the whole sequence once: tick 7500, left click, press Escape, tick "
                                 L"3074 UL a set time before 7500 unticks, untick 7500, three left clicks where your "
                                 L"cursor is, untick 3074 UL."},
            {L"FPS CAP", L"Caps Destiny's FPS live, so you don't need RTSS. It pauses Destiny between frames "
                         L"(like a very fast Game Pause); nothing is injected. Any GPU. Unticking or closing BobLimt "
                         L"lets it run normally again."},
            {L"REINJECT", L"Reinject sends everything the ticked ports are holding without unticking them. It "
                          L"only has something to send where packets are kept: Buffering on for 3074 / 27K, Replay "
                          L"held packets on for 30K; 7500 always keeps them."},
            {L"DIALOGUE SKIP", L"Runs your Skip swap profile automatically when the dialogue after a load starts."},
        },
        {
            {kModPveBuffer, L"On: packets blocked while 3074 is ticked are kept and sent when you untick, so the game "
                            L"catches up. Off: they are thrown away."},
            {kModPveResync, L"Lets the packets the game needs to resync pass while 3074 is ticked, so the "
                            L"connection recovers cleanly when you untick."},
            {kModPvpBuffer, L"On: packets blocked while 27K is ticked are kept and sent when you untick. "
                            L"Off: they are thrown away."},
            {kModPvpResync, L"When the game sends its resync packet, 27K briefly lets traffic through so the "
                            L"connection re-syncs instead of dumping the whole backlog at once on untick."},
            {kModApiUntick, L"Unticks 7500 by itself after it has been on this long. Off: it stays on until you "
                            L"untick it."},
            {kMod30kReplay, L"On: packets held while 30K is ticked are sent when you untick. Off: they are thrown "
                            L"away."},
            {kMod30kUntick, L"Unticks 30K by itself after it has been on this long. Off: it stays on until you "
                            L"untick it."},
            {kMod30kSlowUntick, L"Unticks 30K Slow by itself after it has been on this long, so every hold is the "
                                L"same length. Off: it stays on until you untick it."},
            {kModSuperStall, L"How long each Super 30K stall lasts. Every repeat stall runs 1 second shorter."},
            {kModSuperUntick, L"Unticks Super 30K by itself after it has been on this long. Off: it stays on until "
                              L"you untick it."},
            {kModLoadDuration, L"How long Load Manipulation holds incoming traffic each time it runs."},
            {kModLoadAuto, L"Runs Load Manipulation by itself every time a load starts, without pressing its bind."},
            {kModLoadKeepalive, L"Lets the small keepalive packets through while holding, so the server doesn't "
                                L"think you disconnected."},
            {kModFpsCap, L"The FPS Destiny is held at while FPS Cap is ticked (1-1000). Changes apply live."},
            {kModFpsAuto, L"On: BobLimt sees every frame Destiny draws (Windows event tracing, like PresentMon; "
                          L"nothing injected) and works out Destiny's real frame time from how long it actually ran "
                          L"between frames. It runs Destiny for one frame time per cap period, so it's ~on the cap "
                          L"from the first frames, and updates on every new frame. Off: it uses Your FPS as set."},
            {kModFpsGame, L"The FPS Destiny gets with no cap. With Auto tune on it's only used if frames can't be "
                          L"measured. "
                          L"Off: each cycle Destiny runs for one of these frames; if the capped FPS is above the "
                          L"cap raise it, below lower it. Applies live."},
            {kModShotUntick, L"7500 Shot: the press holds left click down; 7500 unticks this long after the "
                             L"click went down."},
            {kModShotHold, L"7500 Shot: how long left click stays held, from when it went down."},
            {kModWitUse7500, L"On: tick 7500, click, Escape, tick 3074 UL its set time before 7500 unticks, untick "
                             L"7500, then the clicks. "
                             L"Off: no 7500 at all: tick 3074 UL, Escape, then the clicks."},
            {kModWit7500, L"How long after Escape 7500 unticks."},
            {kModWitUlLead, L"How long before 7500 unticks 3074 UL gets ticked. Equal to or longer than Untick 7500 "
                            L"after: 3074 UL ticks right after Escape."},
            {kModWitClick1, L"Wait before the first click: from 7500 unticking (Use 7500 on) or from Escape "
                            L"(off)."},
            {kModWitClick2, L"Wait between the first and second click."},
            {kModWitClick3, L"Wait between the second and third click. 3074 UL unticks right after it."},
            {kModReinjectPorts, L"Which ports Reinject releases. Click to open the list and switch ports on or off "
                                L"(the regular ports only: 30K Slow, Super 30K and Load Manipulation keep their "
                                L"own delays)."},
            {kModReinjectDuration, L"Once: a single release. Longer: Reinject keeps releasing whatever the ticked "
                                   L"ports catch every 10 ms for this long (up to 2 s), so traffic flows while they "
                                   L"stay ticked."},
            {kModSkipEnabled, L"Master switch for dialogue skip. Off: nothing below runs."},
            {kModSkipTrigger, L"How the dialogue is detected. Packet: a marker packet from the server (fast). "
                              L"Screen: the screen fading to black (use if Packet misses it)."},
            {kModSkipWindow, L"How long after a load starts to keep watching for the dialogue before giving up."},
            {kModSkipFocus, L"Brings Destiny to the front before skipping, so the key presses land in the game."},
        });
    return out;
}

void ModulesPage::activate(int id, int part) {
    for (const auto& spec : module_numbers(config_)) {
        if (spec.id == id) {
            begin_edit(id, std::to_wstring(*spec.value / spec.scale), true, 6);
            return;
        }
    }
    switch (id) {
    case kModPveBuffer:
        config_.pve.buffer = !config_.pve.buffer;
        manager_.pve()->set_buffer(config_.pve.buffer);
        break;
    case kModPveResync:
        config_.pve.auto_resync = !config_.pve.auto_resync;
        manager_.pve()->set_auto_resync(config_.pve.auto_resync);
        break;
    case kModPvpBuffer:
        config_.pvp.buffer = !config_.pvp.buffer;
        manager_.pvp()->set_buffer(config_.pvp.buffer);
        break;
    case kModPvpResync:
        config_.pvp.auto_resync = !config_.pvp.auto_resync;
        manager_.pvp()->set_auto_resync(config_.pvp.auto_resync);
        break;
    case kMod30kReplay:
        config_.instance.buffer = !config_.instance.buffer;
        if (auto* module = dynamic_cast<modules::InstanceModule*>(manager_.module("30k"))) {
            module->set_buffer(config_.instance.buffer);
        }
        break;
    // Read live by the Load Manipulation module.
    case kModLoadKeepalive:
        config_.instance_long_auto_resync = !config_.instance_long_auto_resync;
        break;
    case kModLoadAuto:
        config_.load_manipulation_auto = !config_.load_manipulation_auto;
        break;
    case kModReinjectPorts:
        reinject_ports_open_ = !reinject_ports_open_;
        return;  // nothing to save
    case kModReinjectPort3074:
    case kModReinjectPort27k:
    case kModReinjectPort30k:
    case kModReinjectPort7500:
        for (const auto& port : kReinjectPorts) {
            if (port.id == id) {
                config_.reinject_ports ^= port.bit;
            }
        }
        break;
    // Read live by FPS Cap.
    case kModFpsAuto:
        config_.fps_cap_auto = !config_.fps_cap_auto;
        break;
    // Read by Witness Buttons at the start of each run.
    case kModWitUse7500:
        config_.witness_use_7500 = !config_.witness_use_7500;
        break;
    case kModSkipEnabled:
        config_.ship_skip_enabled = !config_.ship_skip_enabled;
        break;
    case kModSkipTrigger:
        config_.ship_skip_visual = part == 1;
        break;
    case kModSkipFocus:
        config_.ship_skip_force_focus = !config_.ship_skip_force_focus;
        break;
    default:
        return;
    }
    save();
}

void ModulesPage::commit_edit(int id, const std::wstring& text) {
    for (const auto& spec : module_numbers(config_)) {
        if (spec.id == id) {
            const int shown = parse_number_text(text, *spec.value / spec.scale, spec.min_shown, spec.max_shown);
            *spec.value = shown * spec.scale;
            save();
            return;
        }
    }
}

void ModulesPage::slide(int id, double fraction) {
    if (id != kModReinjectDuration) {
        return;
    }
    // 50 ms steps from 0 to 2000.
    const int value = std::clamp(static_cast<int>(std::lround(fraction * 40.0)) * 50, 0, 2000);
    if (value != config_.reinject_duration_ms) {
        config_.reinject_duration_ms = value;
        save();
    }
}

void ModulesPage::save() {
    config_.save(config_path_);
}

namespace {

// Row ids on the Overlay page.
enum OverlayRow : int {
    kOvTimer = 1,
    kOvClears,
    kOvClearPopup,
    kOvNet,
    kOvFirstInput,
    kOvRunTimer,
    kOvKeys,
    kOvKeysMode,
    kOvKeysPicker,
    kOvPositions,
    kOvModules,
    kOvStyle,
    kOvPlacement,
    kOvInactive,
    kOvIcons,
    kOvArrows,
    kOvSeconds,
    kOvSize,
    kOvOpacity,
    kOvAppIcon,
    kOvAppIconSize,
    kOvAccent,
};

// Fixed preview scale for the key picker, independent of the live key
// display's own size so the picker never shifts while it is edited.
constexpr int kKeyPickerScale = 60;
constexpr int kScaleMin = 50;
constexpr int kScaleMax = 200;

}  // namespace

OverlayPage::OverlayPage(OverlayWindow& overlay, config::Config& config, std::filesystem::path config_path)
    : ListPage(L"BobLimtOverlayPage"),
      overlay_(overlay),
      config_(config),
      config_path_(std::move(config_path)),
      editing_(overlay.settings()) {}

std::vector<settings_list::Row> OverlayPage::rows() {
    const auto& ui = config_.overlay_ui;
    const bool bar = ui.module_style == static_cast<int>(ModuleStyle::Bar);
    const bool custom_place = ui.icon_mode == static_cast<int>(IconMode::ConfinedRegion);

    std::vector<Row> out;
    out.push_back(group_row(L"WIDGETS"));
    out.push_back(toggle_row(kOvTimer, L"Activity timer", ui.show_timer,
                             bar ? L"drawn inside the module bar" : L"time in the current activity"));
    {
        Row clears = buttons_row(kOvClears, L"Clears counter", {L"Raid", L"Dungeon"}, L"needs a Bungie ID in Settings");
        clears.option_on = {config_.show_raid_clears, config_.show_dungeon_clears};
        out.push_back(std::move(clears));
    }
    out.push_back(toggle_row(kOvClearPopup, L"Raid clear popup", config_.bungie_clear_notifications));
    out.push_back(toggle_row(kOvNet, L"Net monitor", ui.show_net_monitor, L"live 3074 / 27K / 30K rates"));
    out.push_back(toggle_row(kOvFirstInput, L"First input timer", ui.show_first_input_timer,
                             config_.first_input_timer_enabled ? L"" : L"timer is off in Settings"));
    out.push_back(toggle_row(kOvRunTimer, L"Run timer", ui.show_run_timer,
                             config_.run_timer_enabled ? L"" : L"timer is off in Settings"));
    out.push_back(toggle_row(kOvKeys, L"Key display", ui.show_key_display, L"keys you press, for clips"));
    if (ui.show_key_display) {
        const int mode = std::clamp(ui.key_display_visibility, 0, 2);
        out.push_back(segmented_row(kOvKeysMode, L"Recording", {L"Normal", L"Hide in clips", L"Clips only"}, mode,
                                    mode == 1   ? L"on screen, never recorded"
                                    : mode == 2 ? L"OBS window capture only"
                                                : L"on screen and recorded"));
        Row picker;
        picker.kind = Kind::Custom;
        picker.id = kOvKeysPicker;
        picker.height = key_display_size(kKeyPickerScale).cy + 20;
        out.push_back(std::move(picker));
    }
    out.push_back(buttons_row(kOvPositions, L"Positions", {L"Edit positions"}, L"drag widgets where you want them"));

    out.push_back(group_row(L"MODULE BADGES"));
    out.push_back(toggle_row(kOvModules, L"Module badges", ui.show_modules));
    out.push_back(segmented_row(kOvStyle, L"Style", {L"Legacy", L"Bar"}, bar ? 1 : 0,
                                bar ? L"one strip, modules with a bind" : L"one pill per module"));
    out.push_back(segmented_row(kOvPlacement, L"Position", {L"Default", L"Custom"}, custom_place ? 1 : 0,
                                custom_place ? L"set with Edit positions" : L"left edge of the screen"));
    if (!bar) {
        out.push_back(toggle_row(kOvInactive, L"Show inactive modules",
                                 ui.icon_mode == static_cast<int>(IconMode::AlwaysShowGlowActive),
                                 custom_place ? L"custom position shows active only" : L""));
        if (custom_place) {
            out.back().disabled = true;
            out.back().on = false;
        }
    }
    out.push_back(toggle_row(kOvIcons, L"Icons", ui.show_module_icons, L"off = port numbers"));
    if (!bar) {
        out.push_back(toggle_row(kOvArrows, L"Direction arrows", ui.show_badge_directions, L"upload / download"));
    }
    out.push_back(toggle_row(kOvSeconds, L"Active time", ui.show_badge_seconds,
                             bar ? L"timer under each icon" : L"seconds in each badge"));
    {
        const int size = std::clamp(ui.module_badge_scale, kScaleMin, kScaleMax);
        out.push_back(slider_row(kOvSize, L"Size", size, kScaleMin, kScaleMax, std::to_wstring(size) + L"%"));
    }

    out.push_back(group_row(L"LOOK"));
    {
        const int opacity = std::clamp(ui.panel_opacity, 0, 100);
        out.push_back(slider_row(kOvOpacity, L"Background opacity", opacity, 0, 100,
                                 opacity == 0 ? std::wstring(L"none") : std::to_wstring(opacity) + L"%"));
    }
    out.push_back(toggle_row(kOvAppIcon, L"App icon", ui.show_app_icon, L"top-left corner"));
    if (ui.show_app_icon) {
        const int size = std::clamp(ui.app_icon_scale, kScaleMin, kScaleMax);
        out.push_back(slider_row(kOvAppIconSize, L"App icon size", size, kScaleMin, kScaleMax,
                                 std::to_wstring(size) + L"%"));
    }
    {
        Row accent = buttons_row(kOvAccent, L"Accent colour",
                                 {L"Pick", edit_text(kOvAccent, hex_from_color(color_from_rgb(ui.accent_rgb)))},
                                 L"also tints the app");
        accent.option_on = {false, editing(kOvAccent)};
        out.push_back(std::move(accent));
    }

    apply_hints(
        out,
        {
            {L"WIDGETS", L"What the in-game overlay draws. These only show or hide things; the features themselves "
                         L"are switched on elsewhere."},
            {L"MODULE BADGES", L"The badges that show which modules (3074, 27K, 30K...) are ticked right now."},
            {L"LOOK", L"Colours and background of every overlay widget."},
        },
        {
            {kOvTimer, L"Shows how long you've been in the current activity."},
            {kOvClears, L"Shows your raid and / or dungeon clear counts. Needs your Bungie ID in Settings."},
            {kOvClearPopup, L"Pops up a message on the overlay when a raid clear is detected."},
            {kOvNet, L"Shows live upload / download rates for 3074, 27K and 30K, so you can see what is "
                     L"being blocked."},
            {kOvFirstInput, L"Shows the first input timer. The timer itself is switched on in Settings."},
            {kOvRunTimer, L"Shows the run timer and your personal bests. The timer itself is switched on in Settings."},
            {kOvKeys, L"Shows the keys and mouse buttons you press on screen, for recording clips."},
            {kOvKeysMode, L"Normal: on screen and in recordings. Hide in clips: you see it, recordings don't. "
                          L"Clips only: hidden from you, but an OBS window capture records it."},
            {kOvKeysPicker, L"Click keys to choose which ones the key display shows."},
            {kOvPositions, L"Opens the overlay on screen so you can drag each widget where you want it."},
            {kOvModules, L"Shows or hides the module badges. Modules still work while hidden."},
            {kOvStyle, L"Legacy: one pill per module. Bar: one strip with every module that has a keybind, lit "
                       L"when ticked."},
            {kOvPlacement, L"Default: down the left edge of the screen. Custom: wherever you put them with Edit "
                           L"positions."},
            {kOvInactive, L"On: every module shows and the ticked ones light up. Off: only ticked modules show."},
            {kOvIcons, L"On: each badge shows the module's icon. Off: it shows the port number instead."},
            {kOvArrows, L"Shows whether upload, download or both are blocked on each badge."},
            {kOvSeconds, L"Shows how many seconds each module has been ticked."},
            {kOvSize, L"Size of the module badges."},
            {kOvOpacity, L"How dark the panels behind overlay widgets are. 0 = no background, just the text."},
            {kOvAppIcon, L"Shows the app icon in the top-left corner of the overlay, so you know it's running."},
            {kOvAppIconSize, L"Size of the app icon in the corner."},
            {kOvAccent, L"The highlight colour used by the overlay and the app. Pick one or type a hex code "
                        L"like #7CFF3A."},
        });
    return out;
}

void OverlayPage::apply() {
    auto settings = from_config(config_.overlay_ui);
    settings.show_raid_clears = config_.show_raid_clears;
    settings.show_dungeon_clears = config_.show_dungeon_clears;
    settings.raid_clears_position = {config_.raid_clears_x, config_.raid_clears_y};
    editing_ = settings;
    overlay_.set_settings(settings);
    config_.save(config_path_);
    invalidate_boblimt_windows();
}

void OverlayPage::activate(int id, int part) {
    auto& ui = config_.overlay_ui;
    switch (id) {
    case kOvTimer:
        ui.show_timer = !ui.show_timer;
        break;
    case kOvClears:
        if (part == 0) {
            config_.show_raid_clears = !config_.show_raid_clears;
        } else if (part == 1) {
            config_.show_dungeon_clears = !config_.show_dungeon_clears;
        }
        break;
    case kOvClearPopup:
        config_.bungie_clear_notifications = !config_.bungie_clear_notifications;
        break;
    case kOvNet:
        ui.show_net_monitor = !ui.show_net_monitor;
        break;
    case kOvFirstInput:
        ui.show_first_input_timer = !ui.show_first_input_timer;
        break;
    case kOvRunTimer:
        ui.show_run_timer = !ui.show_run_timer;
        break;
    case kOvKeys:
        ui.show_key_display = !ui.show_key_display;
        break;
    case kOvKeysMode:
        ui.key_display_visibility = std::clamp(part, 0, 2);
        break;
    case kOvPositions:
        open_region_editor();
        return;
    case kOvModules:
        ui.show_modules = !ui.show_modules;
        break;
    case kOvStyle:
        ui.module_style = part == 1 ? static_cast<int>(ModuleStyle::Bar) : static_cast<int>(ModuleStyle::Legacy);
        break;
    case kOvPlacement:
        if (part == 1) {
            ui.icon_mode = static_cast<int>(IconMode::ConfinedRegion);
            apply();
            open_region_editor();
            return;
        }
        ui.icon_mode = static_cast<int>(IconMode::PopupWhenActive);
        break;
    case kOvInactive:
        ui.icon_mode = ui.icon_mode == static_cast<int>(IconMode::AlwaysShowGlowActive)
                           ? static_cast<int>(IconMode::PopupWhenActive)
                           : static_cast<int>(IconMode::AlwaysShowGlowActive);
        break;
    case kOvIcons:
        ui.show_module_icons = !ui.show_module_icons;
        break;
    case kOvArrows:
        ui.show_badge_directions = !ui.show_badge_directions;
        break;
    case kOvSeconds:
        ui.show_badge_seconds = !ui.show_badge_seconds;
        break;
    case kOvAppIcon:
        ui.show_app_icon = !ui.show_app_icon;
        break;
    case kOvAccent:
        if (part == 0) {
            choose_color();
        } else {
            begin_edit(kOvAccent, hex_from_color(color_from_rgb(ui.accent_rgb)), false, 7);
            set_edit_hex(true);
        }
        return;
    default:
        return;
    }
    apply();
}

void OverlayPage::slide(int id, double fraction) {
    auto& ui = config_.overlay_ui;
    const auto scaled = [&](int lo, int hi, int step) {
        const int raw = lo + static_cast<int>(std::lround(fraction * (hi - lo)));
        return std::clamp(static_cast<int>(std::lround(raw / static_cast<double>(step))) * step, lo, hi);
    };
    if (id == kOvSize) {
        ui.module_badge_scale = scaled(kScaleMin, kScaleMax, 5);
    } else if (id == kOvAppIconSize) {
        ui.app_icon_scale = scaled(kScaleMin, kScaleMax, 5);
    } else if (id == kOvOpacity) {
        ui.panel_opacity = scaled(0, 100, 5);
    } else {
        return;
    }
    apply();
}

void OverlayPage::commit_edit(int id, const std::wstring& text) {
    if (id != kOvAccent) {
        return;
    }
    if (const auto color = color_from_hex_text(text)) {
        config_.overlay_ui.accent_rgb = rgb_from_color(*color);
        apply();
    }
}

void OverlayPage::choose_color() {
    static COLORREF custom_colors[16]{};
    CHOOSECOLORW chooser{};
    chooser.lStructSize = sizeof(chooser);
    chooser.hwndOwner = hwnd_;
    chooser.lpCustColors = custom_colors;
    chooser.rgbResult = color_from_rgb(config_.overlay_ui.accent_rgb);
    chooser.Flags = CC_FULLOPEN | CC_RGBINIT;
    if (ChooseColorW(&chooser)) {
        config_.overlay_ui.accent_rgb = rgb_from_color(chooser.rgbResult);
        apply();
    }
}

void OverlayPage::open_region_editor() {
    auto settings = from_config(config_.overlay_ui);
    settings.show_raid_clears = config_.show_raid_clears;
    settings.show_dungeon_clears = config_.show_dungeon_clears;
    settings.raid_clears_position = {config_.raid_clears_x, config_.raid_clears_y};
    editing_ = settings;
    if (!region_editor_ || !region_editor_->hwnd()) {
        delete region_editor_;
        region_editor_ = new RegionEditorWindow(overlay_, editing_, config_, config_path_);
        region_editor_->create(instance_, hwnd_);
    } else {
        region_editor_->show();
    }
}

void OverlayPage::paint_custom(dx::Canvas& canvas, const Row& row, const RECT& rect, POINT /*cursor*/) {
    if (row.id != kOvKeysPicker) {
        return;
    }
    // Mini keycap picker, styled like the live key display (accent fill when
    // shown, idle outline when hidden).
    const SIZE size = key_display_size(kKeyPickerScale);
    const int left = (rect.left + rect.right - size.cx) / 2;
    const int top = rect.top + 8;
    const auto cells = key_display_cells();
    for (int i = 0; i < static_cast<int>(cells.size()); ++i) {
        RECT cap = key_display_cell_rect(i, kKeyPickerScale);
        OffsetRect(&cap, left, top);
        const bool on = (config_.overlay_ui.key_display_visible_mask & (1ull << i)) != 0;
        constexpr float radius = 4.0f;
        if (on) {
            canvas.fill_round(cap, theme::accent(), radius, 0.9f);
        } else {
            canvas.fill_round(cap, theme::kScrim, radius, theme::kScrimAlpha);
            canvas.stroke_round(cap, theme::kOverlayIdle, radius, 1.0f, 0.45f);
        }
        canvas.text(cap, cells[static_cast<std::size_t>(i)].label,
                    dx::TextStyle{dx::Face::UiSemi, 8.0f, on ? theme::kScrim : theme::kOverlayText},
                    dx::HAlign::Center, dx::VAlign::Middle);
    }
}

void OverlayPage::click_custom(const Row& row, const RECT& rect, int x, int y) {
    if (row.id != kOvKeysPicker) {
        return;
    }
    const SIZE size = key_display_size(kKeyPickerScale);
    const int left = (rect.left + rect.right - size.cx) / 2;
    const int top = rect.top + 8;
    const auto cells = key_display_cells();
    for (int i = 0; i < static_cast<int>(cells.size()); ++i) {
        RECT cap = key_display_cell_rect(i, kKeyPickerScale);
        OffsetRect(&cap, left, top);
        if (point_in(cap, x, y)) {
            const std::uint64_t next = config_.overlay_ui.key_display_visible_mask ^ (1ull << i);
            if (next != 0) {  // at least one key stays visible
                config_.overlay_ui.key_display_visible_mask = next;
                apply();
            }
            return;
        }
    }
}

namespace {

// Row ids on the Settings page.
enum GeneralRow : int {
    kGenBungieId = 1,
    kGenFirstInput,
    kGenRunTimer,
    kGenBackgroundBinds,
    kGenControllerBinds,
    kGenDoublePress,
    kGenPacketLog,
    kGenPacketFolder,
    kGenScripts,
};

}  // namespace

GeneralPage::GeneralPage(OverlayWindow& overlay, bungie::ClearTracker& clear_tracker, config::Config& config,
                         std::filesystem::path config_path)
    : ListPage(L"BobLimtGeneral"),
      overlay_(overlay),
      clear_tracker_(clear_tracker),
      config_(config),
      config_path_(std::move(config_path)) {}

std::vector<settings_list::Row> GeneralPage::rows() {
    std::vector<Row> out;

    out.push_back(group_row(L"DESTINY 2"));
    {
        const auto tracker = clear_tracker_.snapshot();
        Row id;
        id.kind = Kind::Number;
        id.id = kGenBungieId;
        id.label = L"Bungie ID";
        id.caption = !tracker.configured ? L"for clears, activity and the run timer"
                     : tracker.loading   ? L"connecting"
                     : tracker.ok        ? L"connected as " + tracker.player
                                         : tracker.status;
        id.value = edit_text(kGenBungieId, config_.bungie_id.empty() ? std::wstring(L"Name#1234") : widen(config_.bungie_id));
        id.editing = editing(kGenBungieId);
        id.control_width = 200;
        out.push_back(std::move(id));
    }
    out.push_back(caption_row(L"Only used to read your clears, current activity and runs from the public Bungie API. "
                              L"The limiter works without it."));

    out.push_back(group_row(L"TIMERS"));
    out.push_back(toggle_row(kGenFirstInput, L"First input timer", config_.first_input_timer_enabled,
                             L"Arm / Pause / Reset binds"));
    out.push_back(toggle_row(kGenRunTimer, L"Run timer", config_.run_timer_enabled, L"times activities, keeps PBs"));
    out.push_back(caption_row(L"Show or hide them and move them on the Overlay page."));

    out.push_back(group_row(L"BINDS"));
    out.push_back(toggle_row(kGenBackgroundBinds, L"Background binds", !config_.app.alt_tab_suppress_keybinds,
                             L"binds work while Destiny is unfocused"));
    out.push_back(toggle_row(kGenControllerBinds, L"Controller binds", config_.controller_binds_enabled,
                             L"set them up on the Binds page"));
    {
        Row window;
        window.kind = Kind::Number;
        window.id = kGenDoublePress;
        window.label = L"Double press window";
        window.caption = L"for binds marked 2\x00D7 on the Binds page";
        window.value = edit_text(kGenDoublePress, std::to_wstring(config_.double_press_ms) + L" ms");
        window.editing = editing(kGenDoublePress);
        out.push_back(std::move(window));
    }

    out.push_back(group_row(L"PACKET LOG"));
    {
        std::wstring caption = L"writes blocked packets to a CSV file";
        if (config_.packet_log_enabled) {
            caption = std::to_wstring(packet_log::written_count()) + L" packets logged this session";
        }
        out.push_back(toggle_row(kGenPacketLog, L"Packet log", config_.packet_log_enabled, caption));
    }
    out.push_back(buttons_row(kGenPacketFolder, L"Log files", {L"Open folder"}, L"PacketLogs, one file per day"));
    out.push_back(caption_row(L"Every packet a ticked module blocks is written locally with its time, port, direction "
                              L"and size. Nothing is uploaded.", 48));

    out.push_back(group_row(L"SCRIPTS"));
    out.push_back(buttons_row(kGenScripts, L"AHK scripts", {L"Manage"}, L"start and stop scripts in the Ahk folder"));

    out.push_back(group_row(L"ABOUT"));
    out.push_back(caption_row((L"BobLimt version " + widen(app::version())).c_str()));

    apply_hints(
        out,
        {
            {L"TIMERS", L"Switches the timers on or off. Whether they show on the overlay is set on the Overlay page."},
            {L"BINDS", L"When binds are allowed to fire."},
            {L"PACKET LOG", L"A local record of what the limiter blocks, for checking timings after a run."},
        },
        {
            {kGenBungieId, L"Your Bungie name, like Name#1234. Used to read your clears, current activity and runs "
                           L"from Bungie. Not needed to use the limiter."},
            {kGenFirstInput, L"A speedrun timer that starts on your first input after you arm it. Its Arm / Pause / "
                             L"Reset binds are on the Binds page."},
            {kGenRunTimer, L"Times each activity automatically and keeps your personal bests."},
            {kGenBackgroundBinds, L"On: binds work even when Destiny isn't the focused window. Off: they only work "
                                  L"while you're in the game."},
            {kGenControllerBinds, L"Lets controller button combos tick modules. Set a combo for each module on the "
                                  L"Binds page."},
            {kGenDoublePress, L"How quickly the two presses must come for a bind marked 2\x00D7 on the Binds page "
                              L"(100-2000 ms). A slower second press counts as a new first press."},
            {kGenPacketLog, L"On: every packet a ticked module blocks is added to today's CSV file in the PacketLogs "
                            L"folder next to the app."},
            {kGenPacketFolder, L"Opens the PacketLogs folder."},
            {kGenScripts, L"Start and stop AutoHotkey scripts placed in the Ahk folder next to the app."},
        });
    return out;
}

void GeneralPage::activate(int id, int /*part*/) {
    switch (id) {
    case kGenBungieId:
        begin_edit(kGenBungieId, widen(config_.bungie_id), false, 40);
        return;
    case kGenFirstInput:
        config_.first_input_timer_enabled = !config_.first_input_timer_enabled;
        break;
    case kGenRunTimer:
        config_.run_timer_enabled = !config_.run_timer_enabled;
        break;
    case kGenBackgroundBinds:
        config_.app.alt_tab_suppress_keybinds = !config_.app.alt_tab_suppress_keybinds;
        break;
    case kGenControllerBinds:
        config_.controller_binds_enabled = !config_.controller_binds_enabled;
        break;
    case kGenDoublePress:
        begin_edit(kGenDoublePress, std::to_wstring(config_.double_press_ms), true, 4);
        return;
    case kGenPacketLog:
        config_.packet_log_enabled = !config_.packet_log_enabled;
        packet_log::set_enabled(config_.packet_log_enabled);
        break;
    case kGenPacketFolder: {
        const auto folder = packet_log::folder();
        if (!folder.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(folder, ec);
            ShellExecuteW(hwnd_, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        return;
    }
    case kGenScripts:
        PostMessageW(GetParent(hwnd_), kMainOpenViewMsg, static_cast<WPARAM>(layout::kViewScripts), 0);
        return;
    default:
        return;
    }
    save();
}

void GeneralPage::commit_edit(int id, const std::wstring& text) {
    if (id == kGenDoublePress) {
        // 100-2000 ms; anything else (or empty) keeps the old value.
        if (!text.empty() && text.size() <= 4) {
            config_.double_press_ms = std::clamp(std::stoi(text), 100, 2000);
            save();
        }
        return;
    }
    if (id != kGenBungieId) {
        return;
    }
    std::wstring value = text;
    while (!value.empty() && value.front() == L' ') {
        value.erase(value.begin());
    }
    while (!value.empty() && value.back() == L' ') {
        value.pop_back();
    }
    config_.bungie_id = narrow_utf8(value);
    save();
    clear_tracker_.settings_changed();
}

void GeneralPage::save() {
    config_.save(config_path_);
}

// ---- Binds page --------------------------------------------------------------
//
// One row per bind action with two columns: the keyboard bind and the
// controller bind. Click a box to record a bind (keys for the keyboard
// column, a held button combo for the controller column); Esc or a right click
// clears it. Keyboard binds can be saved as named profiles.

namespace {

constexpr int kBindsBannerTop = 4;
constexpr int kBindsBannerHeight = 56;
constexpr int kBindsProfileTop = 72;
constexpr int kBindsProfileHeight = 28;
constexpr int kBindsHeaderTop = 112;
constexpr int kBindsListTop = 134;
constexpr int kBindsRowHeight = 38;
constexpr int kBindsGroupLabel = 22;
constexpr int kBindsGroupGap = 10;
constexpr int kBindsChipWidth = 150;
constexpr int kBindsChipGap = 10;
constexpr int kBindsDoubleWidth = 38;  // the 2x switch
constexpr int kBindsTabWidth = 112;
constexpr int kBindsTabGap = 6;
constexpr int kBindsAddWidth = 34;
constexpr int kBindsTabClose = 22;

struct BindsGeometry {
    std::array<int, binds::kActionCount> row_top{};  // content y of each row
    std::vector<std::pair<int, int>> labels;           // content y, action index
    std::vector<std::pair<int, int>> cards;            // first and last action index
    int height = 0;
};

const BindsGeometry& binds_geometry() {
    static const BindsGeometry geometry = [] {
        BindsGeometry g;
        int y = 0;
        int card_first = -1;
        for (int i = 0; i < binds::kActionCount; ++i) {
            if (binds::info(i).group != nullptr) {
                if (card_first >= 0) {
                    g.cards.emplace_back(card_first, i - 1);
                }
                if (i > 0) {
                    y += kBindsGroupGap;
                }
                g.labels.emplace_back(y, i);
                y += kBindsGroupLabel;
                card_first = i;
            }
            g.row_top[static_cast<std::size_t>(i)] = y;
            y += kBindsRowHeight;
        }
        if (card_first >= 0) {
            g.cards.emplace_back(card_first, binds::kActionCount - 1);
        }
        g.height = y + 10;
        return g;
    }();
    return geometry;
}

RECT binds_profile_tab(int index, int left) {
    const int x = left + index * (kBindsTabWidth + kBindsTabGap);
    return RECT{x, kBindsProfileTop, x + kBindsTabWidth, kBindsProfileTop + kBindsProfileHeight};
}

RECT binds_profile_close(const RECT& tab) {
    return RECT{tab.right - kBindsTabClose - 2, tab.top, tab.right - 2, tab.bottom};
}

// A bind box: the combo in mono type, "Not set" when empty, an accent
// outline while it records.
void bind_box(dx::Canvas& canvas, const RECT& rect, const std::wstring& label, bool set, bool capturing,
              bool hovered, bool muted) {
    if (capturing) {
        widgets::chip(canvas, rect, label, true);
        return;
    }
    const COLORREF fill = hovered ? theme::kRaisedHi : theme::kRaised;
    canvas.fill_round(rect, fill, theme::kRadiusChip, muted ? 0.55f : 1.0f);
    const COLORREF color = !set ? theme::kFaint : muted ? theme::kMuted : RGB(0xD2, 0xD7, 0xDF);
    canvas.text(RECT{rect.left + 8, rect.top, rect.right - 8, rect.bottom}, set ? label : std::wstring(L"Not set"),
                dx::TextStyle{set ? dx::Face::MonoMed : dx::Face::Ui, theme::kSizeCaption, color},
                dx::HAlign::Center, dx::VAlign::Middle);
}

}  // namespace

KeybindsWindow::KeybindsWindow(config::Config& config, std::filesystem::path config_path)
    : config_(config),
      config_path_(std::move(config_path)) {}

KeybindsWindow::~KeybindsWindow() {
    widgets::anim::forget(this);
}

bool KeybindsWindow::create(HINSTANCE instance, HWND owner) {
    instance_ = instance;
    WNDCLASSW wc{};
    wc.lpfnWndProc = KeybindsWindow::window_proc;
    wc.hInstance = instance_;
    wc.lpszClassName = L"BobLimtKeybinds";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"Binds", WS_CHILD | WS_CLIPSIBLINGS, CW_USEDEFAULT, CW_USEDEFAULT,
                            600, 600, owner, nullptr, instance_, this);
    if (!hwnd_) {
        return false;
    }
    SetTimer(hwnd_, kComboCaptureTimerId, 40, nullptr);
    show();
    return true;
}

void KeybindsWindow::show() {
    show_popup_window(hwnd_);
}

HWND KeybindsWindow::hwnd() const {
    return hwnd_;
}

bool KeybindsWindow::capturing_pad() const {
    return pad_capture_index_ >= 0;
}

LRESULT CALLBACK KeybindsWindow::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<KeybindsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = reinterpret_cast<KeybindsWindow*>(create->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }
    return self ? self->handle_message(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT KeybindsWindow::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint();
        return 0;
    case WM_LBUTTONDOWN:
        tip_.dismiss();
        on_click(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
    case WM_RBUTTONDOWN:
        tip_.dismiss();
        on_right_click(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
    case WM_MOUSEMOVE:
        cursor_ = POINT{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        if (!tip_tracking_) {
            TRACKMOUSEEVENT event{sizeof(event), TME_LEAVE, hwnd_, 0};
            TrackMouseEvent(&event);
            tip_tracking_ = true;
        }
        tip_.track(hwnd_, hint_at(cursor_.x, cursor_.y));
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_MOUSELEAVE:
        cursor_ = POINT{-1000, -1000};
        tip_tracking_ = false;
        tip_.reset();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        // While renaming a profile tab, keys are text input, not a bind combo;
        // only Ctrl+V (paste) needs handling here since WM_CHAR gets the rest.
        if (renaming_profile_index_ >= 0) {
            if (wparam == 'V' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                if (const auto text_value = clipboard_text(hwnd_)) {
                    profile_name_buffer_ = *text_value;
                    if (profile_name_buffer_.size() > 16) {
                        profile_name_buffer_.resize(16);
                    }
                    profile_name_replace_on_next_char_ = false;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            return 0;
        }
        if (pad_capture_index_ >= 0) {
            if (wparam == VK_ESCAPE) {
                finish_pad_capture(0);  // Esc clears the controller bind
            }
            return 0;
        }
        // F10 and Alt+key combos arrive as WM_SYSKEYDOWN (Windows menu keys),
        // not WM_KEYDOWN, so capture them here too; otherwise F10 can't be bound.
        capture_key(wparam);
        return 0;
    case WM_CHAR:
        if (renaming_profile_index_ >= 0) {
            on_char(wparam);
        }
        return 0;
    case WM_MOUSEWHEEL:
        tip_.dismiss();
        on_mouse_wheel(GET_WHEEL_DELTA_WPARAM(wparam));
        return 0;
    case WM_TIMER:
        if (wparam == widgets::anim::kTimerId) {
            widgets::anim::tick(hwnd_);
            return 0;
        }
        // Mouse buttons don't raise WM_KEYDOWN, so poll for them while a bind
        // box is armed; capture_key folds them into the combo like any key.
        if (capture_index_ >= 0) {
            if (const int mb = pressed_mouse_button()) {
                capture_key(static_cast<WPARAM>(mb));
            }
        }
        if (!pending_combo_.empty() && std::chrono::steady_clock::now() >= pending_combo_until_) {
            finalize_capture(pending_combo_);
        }
        poll_pad_capture();
        // Keep the controller status in the banner current.
        if (++status_ticks_ % 25 == 0) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_KILLFOCUS:
        // Clicking away (another page, the top bar) ends any recording.
        if (capture_index_ >= 0 || pad_capture_index_ >= 0) {
            cancel_captures();
        }
        if (renaming_profile_index_ >= 0) {
            commit_profile_rename();
        }
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd_, kComboCaptureTimerId);
        widgets::anim::forget(this);
        hwnd_ = nullptr;
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
}

int KeybindsWindow::list_top() const {
    return kBindsListTop;
}

int KeybindsWindow::list_bottom() const {
    RECT client{};
    GetClientRect(hwnd_, &client);
    return client.bottom - 8;
}

int KeybindsWindow::content_height() const {
    return binds_geometry().height;
}

int KeybindsWindow::max_scroll() const {
    return std::max(0, content_height() - (list_bottom() - list_top()));
}

RECT KeybindsWindow::row_rect(int index) const {
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int top = list_top() + binds_geometry().row_top[static_cast<std::size_t>(index)] - scroll_y_;
    return RECT{popup::kPad, top, client.right - popup::kPad - 8, top + kBindsRowHeight};
}

RECT KeybindsWindow::pad_chip(const RECT& row) const {
    const int cy = (row.top + row.bottom) / 2;
    return RECT{row.right - 12 - kBindsChipWidth, cy - 12, row.right - 12, cy + 12};
}

RECT KeybindsWindow::key_chip(const RECT& row) const {
    const RECT pad = pad_chip(row);
    return RECT{pad.left - kBindsChipGap - kBindsChipWidth, pad.top, pad.left - kBindsChipGap, pad.bottom};
}

RECT KeybindsWindow::double_chip(const RECT& row) const {
    const RECT key = key_chip(row);
    return RECT{key.left - kBindsChipGap - kBindsDoubleWidth, key.top, key.left - kBindsChipGap, key.bottom};
}

RECT KeybindsWindow::banner() const {
    RECT client{};
    GetClientRect(hwnd_, &client);
    return RECT{popup::kPad, kBindsBannerTop, client.right - popup::kPad - 8, kBindsBannerTop + kBindsBannerHeight};
}

RECT KeybindsWindow::controller_toggle() const {
    const RECT card = banner();
    const int cy = (card.top + card.bottom) / 2;
    return RECT{card.right - 16 - theme::kToggleWidth, cy - theme::kToggleHeight / 2, card.right - 16,
                cy + theme::kToggleHeight / 2};
}

RECT KeybindsWindow::profile_add() const {
    const int count = static_cast<int>(config_.keybind_profiles.size());
    const RECT anchor = binds_profile_tab(count, profiles_left());
    return RECT{anchor.left, anchor.top, anchor.left + (count == 0 ? 132 : kBindsAddWidth), anchor.bottom};
}

int KeybindsWindow::profiles_left() const {
    return popup::kPad + 66;
}

std::wstring KeybindsWindow::hint_at(int x, int y) const {
    if (point_in(controller_toggle(), x, y)) {
        return L"Turns controller binds on or off. While off, the Controller column is kept but does nothing.";
    }
    const int count = static_cast<int>(config_.keybind_profiles.size());
    for (int i = 0; i < count; ++i) {
        if (point_in(binds_profile_tab(i, profiles_left()), x, y)) {
            return i == config_.active_keybind_profile
                       ? L"The keyboard profile in use. Click its name to rename it, or the x to delete it."
                       : L"Switch to this keyboard profile.";
        }
    }
    if (point_in(profile_add(), x, y)) {
        return L"Saves your current keyboard binds as a new profile.";
    }
    if (y < list_top() || y >= list_bottom()) {
        return {};
    }
    for (int i = 0; i < binds::kActionCount; ++i) {
        const RECT row = row_rect(i);
        if (!point_in(row, x, y)) {
            continue;
        }
        if (point_in(double_chip(row), x, y)) {
            return L"Double press: when lit, this bind only works if you press it twice within the double press "
                   L"window (Settings > Binds). Keyboard and controller. Click to switch.";
        }
        if (point_in(key_chip(row), x, y)) {
            return L"Click, then press a key or combo (mouse buttons work too). Esc or right-click clears it.";
        }
        if (point_in(pad_chip(row), x, y)) {
            return L"Click, then hold a button combo on your controller and let go. Esc or right-click clears it. "
                   L"The game still sees the buttons, so pick a combo you don't use in game.";
        }
        return binds::info(i).hint;
    }
    return {};
}

void KeybindsWindow::paint() {
    BufferedPaint buffered(hwnd_);
    HDC dc = buffered.dc();
    RECT client = buffered.client();
    if (!dx::init()) {
        return;
    }
    dx::Canvas canvas(dc, client);
    if (!canvas) {
        return;
    }
    canvas.clear(theme::kWindow);
    const POINT cursor = cursor_;
    auto& pad = pad::input();

    // ---- controller banner ----
    {
        const RECT card = banner();
        widgets::card(canvas, card);
        const int cy = (card.top + card.bottom) / 2;
        const RECT badge{card.left + 14, cy - 16, card.left + 46, cy + 16};
        canvas.fill_round(badge, theme::accent(), 10.0f, config_.controller_binds_enabled ? 0.18f : 0.0f);
        if (!config_.controller_binds_enabled) {
            canvas.fill_round(badge, theme::kRaised, 10.0f);
        }
        widgets::icon(canvas, RECT{badge.left + 7, badge.top + 7, badge.right - 7, badge.bottom - 7},
                      widgets::Icon::Gamepad, config_.controller_binds_enabled ? theme::accent() : theme::kText2, 1.6f);
        const int text_left = badge.right + 12;
        const RECT toggle = controller_toggle();
        // Title and status line, centred as a 38px block in the banner.
        const int block = cy - 19;
        canvas.text(RECT{text_left, block, toggle.left - 16, block + 19}, L"Controller binds",
                    dx::TextStyle{dx::Face::UiSemi, theme::kSizeBody + 0.5f, theme::kText});
        std::wstring status;
        COLORREF dot = theme::kFaint;
        if (!pad.available() && config_.controller_binds_enabled) {
            status = L"Controllers can't be read on this PC";
            dot = theme::kDanger;
        } else if (pad.connected()) {
            status = std::wstring(pad.pad_name()) +
                     (config_.controller_binds_enabled ? L" connected. Binds are live."
                                                       : L" connected. Turn on to use the Controller column.");
            dot = config_.controller_binds_enabled ? theme::kSuccess : theme::kMuted;
        } else {
            status = L"No controller found. Xbox and PlayStation (PS4 / PS5) pads work directly.";
        }
        widgets::status_dot(canvas, text_left + 4, block + 29, dot, 3.0f);
        canvas.text(RECT{text_left + 14, block + 20, toggle.left - 16, block + 38}, status,
                    dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted});
        const float t = widgets::anim::value(this, 1, config_.controller_binds_enabled ? 1.0f : 0.0f, 150.0f);
        widgets::toggle_at(canvas, toggle, t, point_in(toggle, cursor.x, cursor.y));
    }

    // ---- keyboard profiles ----
    {
        widgets::section_label(canvas, RECT{popup::kPad + 2, kBindsProfileTop, profiles_left() - 6,
                                            kBindsProfileTop + kBindsProfileHeight},
                               L"PROFILE");
        const int count = static_cast<int>(config_.keybind_profiles.size());
        for (int i = 0; i < count; ++i) {
            const RECT tab = binds_profile_tab(i, profiles_left());
            const bool active = i == config_.active_keybind_profile;
            const bool hovered = point_in(tab, cursor.x, cursor.y);
            canvas.fill_round(tab, active ? theme::kRaisedHi : hovered ? theme::kRaised : theme::kSurface,
                              theme::kRadiusButton);
            if (active) {
                canvas.stroke_round(RECT{tab.left, tab.top, tab.right - 1, tab.bottom - 1}, theme::accent(),
                                    theme::kRadiusButton, 1.0f, 0.6f);
            }
            const std::wstring label = renaming_profile_index_ == i
                                           ? profile_name_buffer_ + L"|"
                                           : widen(config_.keybind_profiles[static_cast<std::size_t>(i)].name);
            const int text_right = active && renaming_profile_index_ != i ? tab.right - kBindsTabClose : tab.right - 8;
            canvas.text(RECT{tab.left + 10, tab.top, text_right, tab.bottom}, label,
                        dx::TextStyle{active ? dx::Face::UiSemi : dx::Face::UiMedium, theme::kSizeCaption + 0.5f,
                                      active ? theme::kText : theme::kText2});
            if (active && renaming_profile_index_ != i) {
                const RECT close = binds_profile_close(tab);
                const int cx = (close.left + close.right) / 2;
                const int ccy = (close.top + close.bottom) / 2;
                widgets::icon(canvas, RECT{cx - 5, ccy - 5, cx + 5, ccy + 5}, widgets::Icon::Close,
                              point_in(close, cursor.x, cursor.y) ? theme::kDanger : theme::kMuted, 1.5f);
            }
        }
        const RECT add = profile_add();
        if (count == 0) {
            widgets::icon_button(canvas, add, widgets::Icon::Plus, L"Save as profile", widgets::ButtonKind::Normal,
                                 point_in(add, cursor.x, cursor.y));
        } else {
            widgets::icon_button(canvas, add, widgets::Icon::Plus, L"", widgets::ButtonKind::Normal,
                                 point_in(add, cursor.x, cursor.y));
        }
    }

    // ---- column headers ----
    const RECT header_row{popup::kPad, kBindsHeaderTop, client.right - popup::kPad - 8, kBindsHeaderTop + 18};
    {
        const RECT pad_col = pad_chip(header_row);
        const RECT key_col = key_chip(header_row);
        const RECT double_col = double_chip(header_row);
        const dx::TextStyle head{dx::Face::UiSemi, theme::kSizeSection, theme::kMuted, theme::kTrackSection};
        canvas.text(RECT{header_row.left + 16, header_row.top, double_col.left, header_row.bottom}, L"ACTION", head);
        canvas.text(RECT{double_col.left - 6, header_row.top, double_col.right + 6, header_row.bottom}, L"2\x00D7",
                    head, dx::HAlign::Center);
        canvas.text(RECT{key_col.left, header_row.top, key_col.right, header_row.bottom}, L"KEYBOARD", head,
                    dx::HAlign::Center);
        canvas.text(RECT{pad_col.left, header_row.top, pad_col.right, header_row.bottom}, L"CONTROLLER", head,
                    dx::HAlign::Center);
    }

    // ---- list ----
    const RECT viewport{0, list_top(), client.right, list_bottom()};
    scroll_y_ = std::clamp(scroll_y_, 0, max_scroll());
    canvas.push_clip(viewport);
    const auto& geometry = binds_geometry();
    for (const auto& [first, last] : geometry.cards) {
        const RECT top_row = row_rect(first);
        const RECT bottom_row = row_rect(last);
        if (bottom_row.bottom < viewport.top || top_row.top > viewport.bottom) {
            continue;
        }
        widgets::card(canvas, RECT{top_row.left, top_row.top, top_row.right, bottom_row.bottom});
        for (int i = first + 1; i <= last; ++i) {
            const RECT row = row_rect(i);
            canvas.hairline(row.left + 16, row.right - 16, row.top);
        }
    }
    for (const auto& [y, index] : geometry.labels) {
        const int top = list_top() + y - scroll_y_;
        if (top + kBindsGroupLabel < viewport.top || top > viewport.bottom) {
            continue;
        }
        widgets::section_label(canvas, RECT{popup::kPad + 2, top + 2, client.right - popup::kPad, top + kBindsGroupLabel - 6},
                               binds::info(index).group);
    }
    const bool cursor_in_list = point_in(viewport, cursor.x, cursor.y);
    for (int i = 0; i < binds::kActionCount; ++i) {
        const RECT row = row_rect(i);
        if (row.bottom < viewport.top || row.top > viewport.bottom) {
            continue;
        }
        const auto& entry = binds::info(i);
        const bool row_hover = cursor_in_list && point_in(row, cursor.x, cursor.y);
        const float glow = widgets::anim::value(this, 0x100 + static_cast<std::uint64_t>(i), row_hover ? 1.0f : 0.0f,
                                                120.0f);
        if (glow > 0.01f) {
            canvas.fill_round(RECT{row.left + 5, row.top + 4, row.right - 5, row.bottom - 4}, theme::kRaised,
                              theme::kRadiusButton, 0.5f * glow);
        }

        const RECT key = key_chip(row);
        const RECT padbox = pad_chip(row);
        const RECT twice = double_chip(row);
        const bool gated_off = entry.gate != nullptr && !(config_.*entry.gate);
        const dx::TextStyle name_style{dx::Face::UiMedium, theme::kSizeBody, gated_off ? theme::kMuted : theme::kText};
        canvas.text(RECT{row.left + 16, row.top, twice.left - 12, row.bottom}, entry.name, name_style);
        if (gated_off && entry.gate_note != nullptr) {
            const int note_left = row.left + 16 + static_cast<int>(canvas.measure(entry.name, name_style).cx) + 10;
            canvas.text(RECT{note_left, row.top, twice.left - 12, row.bottom}, entry.gate_note,
                        dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted});
        }

        // 2x: lit when this bind needs a double press.
        const bool double_on = config_.is_double_press(config::keybind_name(entry.key));
        widgets::button(canvas, twice, L"2\x00D7", double_on ? widgets::ButtonKind::Primary : widgets::ButtonKind::Ghost,
                        point_in(twice, cursor.x, cursor.y));

        const auto& keys = config_.keybinds.*(entry.key);
        const bool capturing_key = capture_index_ == i;
        const std::wstring key_label = capturing_key ? (pending_combo_.empty() ? std::wstring(L"Press keys\x2026")
                                                                                : combo_name(pending_combo_))
                                                     : combo_name(keys);
        bind_box(canvas, key, key_label, !keys.empty(), capturing_key, point_in(key, cursor.x, cursor.y), false);

        const std::uint32_t mask = config_.pad_binds.*(entry.pad);
        const bool capturing_pad = pad_capture_index_ == i;
        std::wstring pad_label = pad::combo_name(mask);
        if (capturing_pad) {
            pad_label = pad_capture_mask_ != 0 ? pad::combo_name(pad_capture_mask_)
                        : pad.connected()      ? std::wstring(L"Hold buttons\x2026")
                                               : std::wstring(L"No controller");
        }
        bind_box(canvas, padbox, pad_label, mask != 0, capturing_pad, point_in(padbox, cursor.x, cursor.y),
                 !config_.controller_binds_enabled);
    }
    canvas.pop_clip();

    if (max_scroll() > 0) {
        const int track = viewport.bottom - viewport.top;
        const int thumb = std::max(28, track * track / std::max(1, content_height()));
        const int top = viewport.top + static_cast<int>(static_cast<long long>(track - thumb) * scroll_y_ /
                                                        std::max(1, max_scroll()));
        canvas.fill_round(RECT{client.right - popup::kPad - 3, top, client.right - popup::kPad + 1, top + thumb},
                          theme::kRaisedHi, theme::kRadiusPill);
    }
    widgets::anim::schedule(hwnd_, this);
}

void KeybindsWindow::on_mouse_wheel(short delta) {
    if (max_scroll() <= 0) {
        return;
    }
    scroll_y_ = std::clamp(scroll_y_ - (delta / WHEEL_DELTA) * 44, 0, max_scroll());
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::on_click(int x, int y) {
    SetFocus(hwnd_);
    if (point_in(controller_toggle(), x, y)) {
        cancel_captures();
        config_.controller_binds_enabled = !config_.controller_binds_enabled;
        if (config_.controller_binds_enabled) {
            pad::input().start();
        }
        save();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    const int profile_count = static_cast<int>(config_.keybind_profiles.size());
    for (int i = 0; i < profile_count; ++i) {
        const RECT tab = binds_profile_tab(i, profiles_left());
        if (i == config_.active_keybind_profile && renaming_profile_index_ != i &&
            point_in(binds_profile_close(tab), x, y)) {
            delete_profile(i);
            return;
        }
        if (point_in(tab, x, y)) {
            if (renaming_profile_index_ >= 0 && renaming_profile_index_ != i) {
                commit_profile_rename();
            }
            if (i == config_.active_keybind_profile) {
                if (renaming_profile_index_ != i) {
                    start_profile_rename(i);
                }
            } else {
                switch_profile(i);
            }
            return;
        }
    }
    if (point_in(profile_add(), x, y)) {
        if (renaming_profile_index_ >= 0) {
            commit_profile_rename();
        }
        add_profile();
        return;
    }
    if (renaming_profile_index_ >= 0) {
        commit_profile_rename();
    }

    if (y >= list_top() && y < list_bottom()) {
        for (int i = 0; i < binds::kActionCount; ++i) {
            const RECT row = row_rect(i);
            if (point_in(double_chip(row), x, y)) {
                cancel_captures();
                const char* name = config::keybind_name(binds::info(i).key);
                config_.set_double_press(name, !config_.is_double_press(name));
                save();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return;
            }
            if (point_in(key_chip(row), x, y)) {
                cancel_captures();
                capture_index_ = i;
                pending_combo_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return;
            }
            if (point_in(pad_chip(row), x, y)) {
                begin_pad_capture(i);
                return;
            }
        }
    }
    // A click anywhere else stops recording.
    if (capture_index_ >= 0 || pad_capture_index_ >= 0) {
        cancel_captures();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void KeybindsWindow::on_right_click(int x, int y) {
    // While a keyboard bind records, a right click is the bind (right mouse
    // button), picked up by the capture timer.
    if (capture_index_ >= 0 || y < list_top() || y >= list_bottom()) {
        return;
    }
    for (int i = 0; i < binds::kActionCount; ++i) {
        const RECT row = row_rect(i);
        if (point_in(key_chip(row), x, y)) {
            cancel_captures();
            capture_index_ = i;
            finalize_capture({});
            return;
        }
        if (point_in(pad_chip(row), x, y)) {
            cancel_captures();
            pad_capture_index_ = i;
            finish_pad_capture(0);
            return;
        }
    }
}

void KeybindsWindow::on_char(WPARAM key) {
    if (renaming_profile_index_ < 0) {
        return;
    }
    if (key == VK_RETURN) {
        commit_profile_rename();
    } else if (key == VK_ESCAPE) {
        cancel_profile_rename();
    } else if (key == VK_BACK) {
        if (profile_name_replace_on_next_char_) {
            profile_name_buffer_.clear();
            profile_name_replace_on_next_char_ = false;
        } else if (!profile_name_buffer_.empty()) {
            profile_name_buffer_.pop_back();
        }
    } else if (key >= 32 && key != 127) {
        if (profile_name_replace_on_next_char_) {
            profile_name_buffer_.clear();
            profile_name_replace_on_next_char_ = false;
        }
        if (profile_name_buffer_.size() < 16) {
            profile_name_buffer_.push_back(static_cast<wchar_t>(key));
        }
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::switch_profile(int index) {
    if (index < 0 || index >= static_cast<int>(config_.keybind_profiles.size())) {
        return;
    }
    cancel_captures();
    config_.keybinds = config_.keybind_profiles[static_cast<std::size_t>(index)].binds;
    config_.active_keybind_profile = index;
    save();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::add_profile() {
    config::KeybindProfile profile;
    profile.binds = config_.keybinds;
    int n = static_cast<int>(config_.keybind_profiles.size()) + 1;
    std::string name = "Profile " + std::to_string(n);
    while (std::any_of(config_.keybind_profiles.begin(), config_.keybind_profiles.end(),
                       [&](const config::KeybindProfile& p) { return p.name == name; })) {
        ++n;
        name = "Profile " + std::to_string(n);
    }
    profile.name = name;
    config_.keybind_profiles.push_back(std::move(profile));
    config_.active_keybind_profile = static_cast<int>(config_.keybind_profiles.size()) - 1;
    save();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::delete_profile(int index) {
    if (index < 0 || index >= static_cast<int>(config_.keybind_profiles.size())) {
        return;
    }
    config_.keybind_profiles.erase(config_.keybind_profiles.begin() + index);
    if (config_.active_keybind_profile == index) {
        config_.active_keybind_profile = -1;
    } else if (config_.active_keybind_profile > index) {
        --config_.active_keybind_profile;
    }
    save();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::start_profile_rename(int index) {
    if (index < 0 || index >= static_cast<int>(config_.keybind_profiles.size())) {
        return;
    }
    cancel_captures();
    renaming_profile_index_ = index;
    profile_name_replace_on_next_char_ = true;
    profile_name_buffer_ = widen(config_.keybind_profiles[static_cast<std::size_t>(index)].name);
    SetFocus(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::commit_profile_rename() {
    if (renaming_profile_index_ < 0 ||
        renaming_profile_index_ >= static_cast<int>(config_.keybind_profiles.size())) {
        cancel_profile_rename();
        return;
    }
    auto name = profile_name_buffer_;
    name.erase(std::remove_if(name.begin(), name.end(), [](wchar_t ch) {
                   return ch == L'\r' || ch == L'\n' || ch == L'\t';
               }),
               name.end());
    while (!name.empty() && name.front() == L' ') {
        name.erase(name.begin());
    }
    while (!name.empty() && name.back() == L' ') {
        name.pop_back();
    }
    if (name.empty()) {
        name = L"Profile " + std::to_wstring(renaming_profile_index_ + 1);
    }
    if (name.size() > 16) {
        name.resize(16);
    }
    config_.keybind_profiles[static_cast<std::size_t>(renaming_profile_index_)].name = narrow_utf8(name);
    renaming_profile_index_ = -1;
    profile_name_replace_on_next_char_ = false;
    profile_name_buffer_.clear();
    save();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::cancel_profile_rename() {
    renaming_profile_index_ = -1;
    profile_name_replace_on_next_char_ = false;
    profile_name_buffer_.clear();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::capture_key(WPARAM key) {
    if (capture_index_ < 0) {
        return;
    }

    if (key == VK_ESCAPE) {
        finalize_capture({});
        return;
    }

    const auto combo = capture_combo_from_key(key);
    if (combo.empty()) {
        return;
    }

    pending_combo_ = combo;
    pending_combo_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::finalize_capture(const std::vector<core::KeyCode>& combo) {
    if (capture_index_ >= 0 && capture_index_ < binds::kActionCount) {
        config_.keybinds.*(binds::info(capture_index_).key) = combo;
    }
    // A profile that's currently loaded tracks the live edits made to it, so
    // switching away and back doesn't lose what was just bound.
    if (config_.active_keybind_profile >= 0 &&
        config_.active_keybind_profile < static_cast<int>(config_.keybind_profiles.size())) {
        config_.keybind_profiles[static_cast<std::size_t>(config_.active_keybind_profile)].binds =
            config_.keybinds;
    }
    suppress_combo_until_released(combo);
    capture_index_ = -1;
    pending_combo_.clear();
    save();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::begin_pad_capture(int index) {
    cancel_captures();
    pad::input().start();
    pad_capture_index_ = index;
    pad_capture_mask_ = 0;
    // Buttons already down when recording starts (e.g. still held from the
    // last bind) don't count until they are let go.
    pad_capture_ignore_ = pad::input().held();
    (void)pad::input().take_seen();  // start from a clean slate
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::poll_pad_capture() {
    if (pad_capture_index_ < 0) {
        return;
    }
    const std::uint32_t held = pad::input().held();
    // Everything down at any point since the last poll, so a tap shorter
    // than this timer's interval is still recorded.
    const std::uint32_t seen = (pad::input().take_seen() | held) & ~pad_capture_ignore_;
    pad_capture_ignore_ &= held;  // released buttons count again
    if ((pad_capture_mask_ | seen) != pad_capture_mask_) {
        pad_capture_mask_ |= seen;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    if ((held & ~pad_capture_ignore_) != 0) {
        return;  // still holding
    }
    // Everything let go: the combo is whatever was held together.
    if (pad_capture_mask_ != 0) {
        finish_pad_capture(pad_capture_mask_);
    }
}

void KeybindsWindow::finish_pad_capture(std::uint32_t mask) {
    if (pad_capture_index_ >= 0 && pad_capture_index_ < binds::kActionCount) {
        config_.pad_binds.*(binds::info(pad_capture_index_).pad) = mask;
        save();
    }
    pad_capture_index_ = -1;
    pad_capture_mask_ = 0;
    pad_capture_ignore_ = 0;
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void KeybindsWindow::cancel_captures() {
    capture_index_ = -1;
    pending_combo_.clear();
    pad_capture_index_ = -1;
    pad_capture_mask_ = 0;
    pad_capture_ignore_ = 0;
}

void KeybindsWindow::save() {
    config_.save(config_path_);
}

namespace {
// Tabs, preset row and page switch stay put; everything below scrolls.
constexpr int kSwapsHeaderBottom = 124;
constexpr int kSwapsRowHeight = 32;
constexpr int kSwapsCardHead = 38;

// Tooltip text for each Swaps row, keyed by the row's label.
std::wstring swap_hint(const std::wstring& label) {
    static const std::vector<std::pair<std::wstring, std::wstring>> hints = {
        {L"Swap bind", L"Hotkey that runs this profile's swap sequence."},
        {L"Measure from FPS", L"While on, every Time (vanilla) swap watches Destiny's frames and times how long "
                              L"each click takes to register in game. Loadout swaps cost frames, so this depends "
                              L"on your FPS and the loadout. A Click delay is suggested below; Duration is left "
                              L"alone. Needs BobLimt run as administrator."},
        {L"Frames per click", L"How many frames the game must show after a click before it counts as "
                              L"registered. 2 = the frame that reads the click has finished. Try 3 if clicks still "
                              L"get dropped at the suggested delay."},
        {L"End on", L"Swaps: keep swapping until the watch point has changed colour this many times, so every "
                    L"swap is confirmed on screen. Time: click through the loadouts blindly for a fixed duration."},
        {L"Swap count", L"How many confirmed swaps to do. Each colour change at the watch point counts as one. "
                        L"Stops anyway after count x 500 ms as a safety net."},
        {L"Duration", L"How long to keep clicking through the loadouts, in milliseconds."},
        {L"Click delay", L"Time between clicks on different loadouts. Raise it if swaps get skipped; lower it "
                         L"for faster swapping."},
        {L"Advanced delay", L"Before each click, waits (up to 50 ms) for the watch point to change, so the next "
                            L"click lands right as the previous swap registers instead of on a fixed timer."},
        {L"Swap counter", L"Shows a live swaps done / target and elapsed time on the overlay while swapping."},
        {L"Watch point", L"A screen pixel that changes colour every time your gear swaps, e.g. a spot on an "
                         L"armour or weapon icon in the character screen. Click it, hover that spot in game and "
                         L"press F2. It's how swaps are counted and what Advanced delay watches."},
        {L"Order", L"Slots: click the ticked loadouts from lowest to highest number. Custom: click loadouts in "
                   L"exactly the order you type."},
        {L"Custom order", L"Loadout numbers separated by commas, repeats allowed, e.g. 3,1,2,1. The slots still "
                          L"need click points (Edit / Start editing)."},
        {L"Ending loadout", L"Loadout clicked a few more times after the sequence so you finish wearing it. "
                            L"0 = don't pick an ending loadout."},
        {L"Reserve ending", L"Reserves the final counted swap for the ending loadout: cycle to N-1, then confirm the ending equip. "
                          L"The last regular swap uses a different loadout so the ending equip is a new swap."},
        {L"Close inventory", L"Presses the inventory key after the sequence to close the menu."},
        {L"3074 UL", L"Blocks your outgoing 3074 traffic (world state: damage, buffs, activity progress) while swapping."},
        {L"27K UL", L"Blocks your outgoing 27K traffic (player connections and positions) while swapping."},
        {L"3074 DL", L"Blocks incoming 3074 traffic while swapping."},
        {L"27K DL", L"Blocks incoming 27K traffic while swapping."},
        {L"Auto disable buffering", L"Turns buffering off on the held ports for the swap, so blocked packets are "
                                    L"dropped instead of queued and replayed, then turns it back on."},
        {L"UL untick delay", L"How long the upload ports stay held after the sequence ends, in ms."},
        {L"DL extra delay", L"Extra time the download ports stay held after the upload ports come back, in ms. "
                            L"0 releases both together."},
        {L"Inventory settle", L"Wait after the inventory key, before opening the loadouts menu."},
        {L"Loadout settle", L"Wait after the five loadouts keypresses, before the first click. Set to 0 ms to skip."},
        {L"Hover confirm", L"Before each click, waits for the loadout slot's border to turn white, meaning the game "
                         L"registered the hover. Gives up after 60 ms. Assumes the game runs at your monitor's resolution."},
        {L"Equip confirm", L"After each click, watches the slot for the white equip flash and clicks again if it "
                         L"didn't happen. Gives up after 300 ms."},
        {L"Custom ending", L"Change how the ending loadout is clicked after the swap: how many clicks and the wait "
                           L"before each one. Off uses the built-in 8 clicks."},
        {L"Clicks", L"How many times the ending loadout is clicked."},
        {L"Per-loadout delays", L"Set how long the cursor sits on each loadout before clicking it, one per loadout in "
                                L"your click order plus the ending loadout. Helps on low FPS, where the game needs "
                                L"longer to register the hover."},
    };
    for (const auto& [key, value] : hints) {
        if (key == label) {
            return value;
        }
    }
    return {};
}

std::wstring widen_ascii(const std::string& value) {
    return std::wstring(value.begin(), value.end());
}

std::string narrow_ascii(const std::wstring& value) {
    std::string out;
    out.reserve(value.size());
    for (const wchar_t ch : value) {
        out.push_back(ch >= 32 && ch < 127 ? static_cast<char>(ch) : '?');
    }
    return out;
}
} // namespace

SwapsWindow::SwapsWindow(config::Config& config, std::filesystem::path config_path)
    : config_(config),
      config_path_(std::move(config_path)) {
    config::ensure_swap_presets(config_);
}

bool SwapsWindow::create(HINSTANCE instance, HWND owner) {
    instance_ = instance;
    WNDCLASSW wc{};
    wc.lpfnWndProc = SwapsWindow::window_proc;
    wc.hInstance = instance_;
    wc.lpszClassName = L"BobLimtSwaps";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"Swaps",
                            WS_CHILD | WS_CLIPSIBLINGS,
                            CW_USEDEFAULT, CW_USEDEFAULT, 650, 710,
                            owner, nullptr, instance_, this);
    if (!hwnd_) {
        return false;
    }
    SetTimer(hwnd_, kCaptureTimerId, 60, nullptr);
    show();
    return true;
}

void SwapsWindow::show() {
    show_popup_window(hwnd_);
}

HWND SwapsWindow::hwnd() const {
    return hwnd_;
}

LRESULT CALLBACK SwapsWindow::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<SwapsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = reinterpret_cast<SwapsWindow*>(create->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }
    return self ? self->handle_message(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT SwapsWindow::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_NCHITTEST: {
        POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        ScreenToClient(hwnd_, &point);
        RECT client{};
        GetClientRect(hwnd_, &client);
        // Always embedded in practice (WS_CHILD): the top strip must never
        // report HTCAPTION then, or a click-drag there moves this child
        // window inside its parent instead of reaching on_click().
        if (!popup::embedded(hwnd_) && point.y >= 0 && point.y < 46) {
            const bool over_close = point.x >= client.right - 42 && point.x < client.right - 12 && point.y >= 8 && point.y < 38;
            if (!over_close && hit_control(layout(client), client, point.x, point.y) < 0) {
                return HTCAPTION;
            }
        }
        return HTCLIENT;
    }
    case WM_PAINT:
        paint();
        return 0;
    case WM_MOUSEMOVE:
    {
        on_mouse_move(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        if (!tracking_mouse_) {
            TRACKMOUSEEVENT event{sizeof(event), TME_LEAVE, hwnd_, 0};
            TrackMouseEvent(&event);
            tracking_mouse_ = true;
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        last_mouse_ = {-1000, -1000};
        hover_control_ = -1;
        hint_control_ = -1;
        hint_visible_ = false;
        tracking_mouse_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        on_click(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        // F10 and Alt+key combos arrive as WM_SYSKEYDOWN (Windows menu keys),
        // not WM_KEYDOWN, so capture them here too; otherwise F10 can't be bound.
        capture_key(wparam);
        return 0;
    case WM_MOUSEWHEEL:
        on_mouse_wheel(GET_WHEEL_DELTA_WPARAM(wparam));
        return 0;
    case WM_CHAR:
        on_char(wparam);
        return 0;
    case WM_TIMER:
        if (const unsigned revision = run::swap_frame_history().revision(); revision != tuner_revision_) {
            tuner_revision_ = revision;
            if (page_ == Page::Detection) {
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        }
        if (hint_control_ >= 0 && !hint_visible_ &&
            std::chrono::steady_clock::now() - hint_since_ >= std::chrono::milliseconds(450)) {
            hint_visible_ = true;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        // Poll mouse buttons while a combo bind is armed, since mouse buttons
        // don't raise WM_KEYDOWN.
        if (capture_target_ != nullptr) {
            if (const int mb = pressed_mouse_button()) {
                capture_key(static_cast<WPARAM>(mb));
            }
        }
        if (!pending_swap_combo_.empty() && std::chrono::steady_clock::now() >= pending_swap_combo_until_) {
            finalize_swap_capture(pending_swap_combo_);
        }
        if (bulk_capture_armed_ && !bulk_capture_active_ &&
            (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState('0') & 0x0001)) {
            bulk_capture_active_ = true;
            bulk_capture_index_ = 0;
            GetAsyncKeyState(VK_LBUTTON);
            bulk_capture_wait_for_mouse_release_ = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            sync_editing_topmost();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        if (bulk_capture_active_) {
            if (bulk_capture_wait_for_mouse_release_ && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
                bulk_capture_wait_for_mouse_release_ = false;
            } else if (!bulk_capture_wait_for_mouse_release_ && (GetAsyncKeyState(VK_LBUTTON) & 0x0001)) {
                POINT point{};
                GetCursorPos(&point);
                auto& profile = active_profile();
                const auto index = static_cast<std::size_t>(bulk_capture_index_);
                if (index < profile.loadout_x.size()) {
                    profile.loadout_x[index] = point.x;
                    profile.loadout_y[index] = point.y;
                    ++bulk_capture_index_;
                    save();
                }
                if (bulk_capture_index_ >= 20) {
                    bulk_capture_active_ = false;
                    bulk_capture_armed_ = false;
                    bulk_capture_index_ = 0;
                    bulk_capture_wait_for_mouse_release_ = false;
                    sync_editing_topmost();
                }
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        }
        if (capture_loadout_ >= 0 && (GetAsyncKeyState(VK_F2) & 0x0001)) {
            POINT point{};
            GetCursorPos(&point);
            auto& profile = active_profile();
            profile.loadout_x[static_cast<std::size_t>(capture_loadout_)] = point.x;
            profile.loadout_y[static_cast<std::size_t>(capture_loadout_)] = point.y;
            capture_loadout_ = -1;
            save();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        if (capture_watch_point_ && (GetAsyncKeyState(VK_F2) & 0x0001)) {
            POINT point{};
            GetCursorPos(&point);
            auto& profile = active_profile();
            profile.watch_x = point.x;
            profile.watch_y = point.y;
            capture_watch_point_ = false;
            save();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd_, kCaptureTimerId);
        bulk_capture_armed_ = false;
        bulk_capture_active_ = false;
        bulk_capture_wait_for_mouse_release_ = false;
        tracking_mouse_ = false;
        sync_editing_topmost();
        hwnd_ = nullptr;
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
}

config::SwapProfile& SwapsWindow::active_profile() {
    return config_.swap_profiles[static_cast<std::size_t>(active_profile_index_)];
}

const config::SwapProfile& SwapsWindow::active_profile() const {
    return config_.swap_profiles[static_cast<std::size_t>(active_profile_index_)];
}

bool SwapsWindow::skip_profile_active() const {
    return active_profile_index_ == config::kShipSkipSwapProfileIndex;
}

int SwapsWindow::viewport_top() const {
    return kSwapsHeaderBottom;
}

RECT SwapsWindow::screen_rect(const Control& control) const {
    RECT rect = control.rect;
    if (control.scrolls) {
        OffsetRect(&rect, 0, -scroll_y_);
    }
    return rect;
}

int SwapsWindow::hit_control(const std::vector<Control>& controls, const RECT& client, int x, int y) const {
    for (int i = static_cast<int>(controls.size()) - 1; i >= 0; --i) {
        const auto& control = controls[static_cast<std::size_t>(i)];
        if (control.action == Action::None) {
            continue;
        }
        if (control.scrolls && (y < viewport_top() || y >= client.bottom)) {
            continue;
        }
        if (point_in(screen_rect(control), x, y)) {
            return i;
        }
    }
    return -1;
}

int SwapsWindow::hint_control(const std::vector<Control>& controls, const RECT& client, int x, int y) const {
    for (int i = static_cast<int>(controls.size()) - 1; i >= 0; --i) {
        const auto& control = controls[static_cast<std::size_t>(i)];
        if (control.hint.empty()) {
            continue;
        }
        if (control.scrolls && (y < viewport_top() || y >= client.bottom)) {
            continue;
        }
        if (point_in(screen_rect(control), x, y)) {
            return i;
        }
    }
    return -1;
}

void SwapsWindow::paint_hint(dx::Canvas* canvas, HDC dc, const RECT& client, const std::vector<Control>& controls) {
    if (!hint_visible_ || hint_control_ < 0 ||
        hint_control_ >= static_cast<int>(controls.size())) {
        return;
    }
    const std::wstring& hint = controls[static_cast<std::size_t>(hint_control_)].hint;
    if (hint.empty()) {
        return;
    }

    const int box_width = std::min(330, static_cast<int>(client.right) - 32);
    const int text_width = box_width - 24;
    int text_height = 0;
    const dx::TextStyle style{dx::Face::Ui, theme::kSizeCaption, theme::kText};
    if (canvas != nullptr) {
        text_height = canvas->wrapped_height(hint, style, text_width);
    } else {
        RECT measure{0, 0, text_width, 0};
        DrawTextW(dc, hint.c_str(), -1, &measure, DT_LEFT | DT_WORDBREAK | DT_CALCRECT);
        text_height = measure.bottom;
    }
    const int box_height = text_height + 18;

    int left = std::clamp(static_cast<int>(last_mouse_.x) + 14, 16, static_cast<int>(client.right) - 16 - box_width);
    int top = last_mouse_.y + 22;
    if (top + box_height > client.bottom - 8) {
        top = std::max(8, static_cast<int>(last_mouse_.y) - 12 - box_height);
    }
    const RECT box{left, top, left + box_width, top + box_height};
    const RECT inner{box.left + 12, box.top + 9, box.left + 12 + text_width, box.bottom - 9};

    if (canvas != nullptr) {
        canvas->fill_round(box, theme::kRaisedHi, theme::kRadiusButton);
        canvas->stroke_round(box, theme::accent_dim(), theme::kRadiusButton);
        canvas->text_wrapped(inner, hint, style);
    } else {
        fill_ui_surface(dc, box, kSurface, 8);
        stroke_round(dc, box, g_ui_accent, 8);
        text(dc, inner, hint, kText, DT_LEFT | DT_WORDBREAK);
    }
}

int SwapsWindow::max_scroll(const std::vector<Control>& controls, const RECT& client) const {
    int bottom = viewport_top();
    for (const auto& control : controls) {
        if (control.scrolls) {
            bottom = std::max(bottom, static_cast<int>(control.rect.bottom));
        }
    }
    return std::max(0, bottom + 16 - static_cast<int>(client.bottom));
}

std::vector<SwapsWindow::Control> SwapsWindow::layout(const RECT& client) const {
    std::vector<Control> out;
    const int left = 16;
    const int right = std::max(static_cast<int>(client.right) - 16, left + 420);

    const auto add = [&](Control control) -> Control& {
        out.push_back(std::move(control));
        return out.back();
    };
    const auto fixed = [&](Kind kind, RECT rect, std::wstring text, Action action = Action::None, int arg = 0) -> Control& {
        Control control;
        control.kind = kind;
        control.rect = rect;
        control.text = std::move(text);
        control.action = action;
        control.arg = arg;
        control.scrolls = false;
        return add(std::move(control));
    };

    // Tabs: profiles 1-5, Skip.
    for (int i = 0; i < static_cast<int>(config_.swap_profiles.size()) && i < config::kSwapProfileCount; ++i) {
        const std::wstring label = i == config::kShipSkipSwapProfileIndex ? L"Skip" : std::to_wstring(i + 1);
        fixed(Kind::Button, swap_profile_tab_rect(i), label, Action::ProfileTab, i).on =
            i == active_profile_index_;
    }
    auto& profile = config_.swap_profiles[static_cast<std::size_t>(active_profile_index_)];
    const bool skip = skip_profile_active();

    {
        auto& pages = fixed(Kind::Segmented, {left, 88, left + 330, 116}, L"", Action::Page);
        pages.options = {L"Sequence", L"Ports", L"Timing"};
        pages.selected = static_cast<int>(page_);
        pages.hint = L"Sequence: what gets clicked and when it stops. Ports: what's blocked during the swap. "
                     L"Timing: menu settle delays and click confirms.";
    }

    // ---- scrolling content --------------------------------------------------
    const auto card = [&](RECT rect, std::wstring label) {
        Control control;
        control.kind = Kind::Card;
        control.rect = rect;
        control.text = std::move(label);
        add(std::move(control));
    };
    const auto row_rect = [](int top, int index) { return top + kSwapsCardHead + index * kSwapsRowHeight; };
    const auto label = [&](int l, int y, std::wstring text) {
        Control control;
        control.kind = Kind::Label;
        control.rect = {l + 14, y, l + 190, y + 28};
        control.text = std::move(text);
        add(std::move(control));
    };
    const auto caption = [&](RECT rect, std::wstring text) {
        Control control;
        control.kind = Kind::Caption;
        control.rect = rect;
        control.text = std::move(text);
        add(std::move(control));
    };
    const auto toggle_row = [&](int l, int r, int y, std::wstring text, bool config::SwapProfile::*flag) {
        label(l, y, std::move(text));
        Control control;
        control.kind = Kind::Toggle;
        control.rect = {r - 14 - 40, y + 3, r - 14, y + 25};
        control.on = profile.*flag;
        control.action = Action::Flag;
        control.flag = flag;
        add(std::move(control));
    };
    const auto number_row = [&](int l, int r, int y, std::wstring text, int* value, int min_value, int max_value,
                                const wchar_t* suffix, const wchar_t* zero_text = nullptr) {
        label(l, y, std::move(text));
        Control control;
        control.kind = Kind::Button;
        control.rect = {r - 14 - 140, y, r - 14, y + 28};
        control.text = (zero_text != nullptr && *value == 0 && editing_number_ != value) ? std::wstring(zero_text)
                                                                                          : number_text(value, suffix);
        control.accent = editing_number_ == value;
        control.on = control.accent;
        control.action = Action::Number;
        control.number = value;
        control.number_min = min_value;
        control.number_max = max_value;
        add(std::move(control));
    };
    const auto button_row = [&](int l, int r, int y, std::wstring text, std::wstring value, Action action, bool accent) {
        label(l, y, std::move(text));
        Control control;
        control.kind = Kind::Button;
        control.rect = {r - 14 - 140, y, r - 14, y + 28};
        control.text = std::move(value);
        control.accent = accent;
        control.on = accent;
        control.action = action;
        add(std::move(control));
    };
    const auto segmented_row = [&](int l, int r, int y, std::wstring text, std::vector<std::wstring> options, int selected,
                                   Action action) {
        label(l, y, std::move(text));
        Control control;
        control.kind = Kind::Segmented;
        control.rect = {r - 14 - 140, y, r - 14, y + 28};
        control.options = std::move(options);
        control.selected = selected;
        control.action = action;
        add(std::move(control));
    };

    const int top = kSwapsHeaderBottom;
    const int mid = (left + right) / 2;

    if (page_ == Page::Sequence) {
        // Left: what starts the sequence and when it stops.
        const int a_left = left;
        const int a_right = mid - 6;
        int a_rows = 0;
        {
            const int y = row_rect(top, a_rows++);
            label(a_left, y, L"Swap bind");
            const bool capturing = capture_target_ == &profile.keybind;
            Control chip;
            chip.kind = Kind::Chip;
            chip.rect = {a_right - 14 - 140, y + 2, a_right - 14, y + 26};
            chip.text = capturing ? (pending_swap_combo_.empty() ? std::wstring(L"press combo…") : combo_name(pending_swap_combo_))
                                  : combo_name(profile.keybind);
            chip.accent = capturing;
            chip.action = Action::SwapBind;
            add(std::move(chip));
        }
        segmented_row(a_left, a_right, row_rect(top, a_rows++), L"End on", {L"Swaps", L"Time"},
                      profile.vanilla_mode ? 1 : 0, Action::EndMode);
        if (profile.vanilla_mode) {
            number_row(a_left, a_right, row_rect(top, a_rows++), L"Duration", &profile.swap_count, 1, 60000, L"ms");
        } else {
            number_row(a_left, a_right, row_rect(top, a_rows++), L"Swap count", &profile.swap_count, 1, 999, L"");
        }
        number_row(a_left, a_right, row_rect(top, a_rows++), L"Click delay", &profile.swap_delay_ms, 1, 5000, L"ms");
        if (!profile.vanilla_mode) {
            toggle_row(a_left, a_right, row_rect(top, a_rows++), L"Advanced delay", &config::SwapProfile::advanced_delay);
            toggle_row(a_left, a_right, row_rect(top, a_rows++), L"Swap counter", &config::SwapProfile::swap_counter_enabled);
            button_row(a_left, a_right, row_rect(top, a_rows++), L"Watch point",
                       (profile.watch_x != 0 || profile.watch_y != 0)
                           ? (L"(" + std::to_wstring(profile.watch_x) + L"," + std::to_wstring(profile.watch_y) + L")")
                           : std::wstring(L"Capture"),
                       Action::WatchCapture, capture_watch_point_);
        }

        // Right: click order and how the sequence finishes.
        const int b_left = mid + 6;
        const int b_right = right;
        int b_rows = 0;
        segmented_row(b_left, b_right, row_rect(top, b_rows++), L"Order", {L"Slots", L"Custom"},
                      profile.custom_order ? 1 : 0, Action::OrderMode);
        if (profile.custom_order) {
            const bool editing = editing_text_ == &profile.order;
            button_row(b_left, b_right, row_rect(top, b_rows++), L"Custom order",
                       editing ? edit_buffer_ + L"|"
                               : (profile.order.empty() ? std::wstring(L"e.g. 3,1,2") : widen_ascii(profile.order)),
                       Action::OrderText, editing);
        }
        number_row(b_left, b_right, row_rect(top, b_rows++), L"Ending loadout", &profile.ending_loadout, 0, 20, L"",
                   L"None");
        if (!profile.vanilla_mode) {
            toggle_row(b_left, b_right, row_rect(top, b_rows++), L"Reserve ending", &config::SwapProfile::weird_ending);
        }
        toggle_row(b_left, b_right, row_rect(top, b_rows++), L"Close inventory", &config::SwapProfile::close_inventory);

        const int cards_bottom = row_rect(top, std::max(a_rows, b_rows)) + 6;
        // The two cards' height depends on their rows, so they are inserted
        // after the fact, ahead of the rows so they paint underneath.
        {
            Control a;
            a.kind = Kind::Card;
            a.rect = {a_left, top, a_right, cards_bottom};
            a.text = L"TRIGGER";
            Control b;
            b.kind = Kind::Card;
            b.rect = {b_left, top, b_right, cards_bottom};
            b.text = L"ORDER & ENDING";
            const auto first_scrolling = std::find_if(out.begin(), out.end(), [](const Control& c) { return c.scrolls; });
            const auto at = out.insert(first_scrolling, std::move(a));
            out.insert(at + 1, std::move(b));
        }

        // Loadout slots.
        const int l_top = cards_bottom + 12;
        const int grid_top = l_top + 46;
        constexpr int cols = 4;
        constexpr int rows = 5;
        constexpr int cell_h = 42;
        const int cell_w = (right - left - 24) / cols;
        const int hint_top = grid_top + rows * cell_h;
        card({left, l_top, right, hint_top + 44}, L"LOADOUTS");
        {
            Control edit;
            edit.kind = Kind::Button;
            edit.rect = {right - 14 - 132, l_top + 8, right - 14, l_top + 36};
            edit.text = bulk_capture_armed_ ? L"Stop editing" : L"Start editing";
            edit.on = bulk_capture_armed_;
            edit.action = Action::BulkEdit;
            edit.hint = L"Captures where to click for all 20 loadout slots in one go: open your loadouts in game, "
                        L"press Shift+0, then click slots 1 to 20 in order.";
            add(std::move(edit));
            const std::wstring status =
                bulk_capture_active_ ? L"Click slot " + std::to_wstring(bulk_capture_index_ + 1) + L" / 20"
                : bulk_capture_armed_ ? std::wstring(L"Press Shift+0")
                                      : std::wstring(L"Capture all loadout pixels");
            caption({left + 110, l_top + 14, right - 160, l_top + 36}, status);
        }
        for (int index = 0; index < rows * cols; ++index) {
            const int row = index / cols;
            const int col = index % cols;
            const RECT cell{left + 12 + col * cell_w, grid_top + row * cell_h,
                            left + 12 + col * cell_w + cell_w - 10, grid_top + row * cell_h + 36};
            Control slot;
            slot.kind = Kind::Cell;
            slot.rect = cell;
            slot.text = std::to_wstring(index + 1);
            slot.on = profile.loadout_enabled[static_cast<std::size_t>(index)];
            slot.action = Action::LoadoutToggle;
            slot.arg = index;
            slot.hint = L"Click to toggle this slot. The light shows its enabled state; custom order is separate.";
            add(std::move(slot));
            Control edit;
            edit.kind = Kind::Button;
            edit.rect = {cell.right - 54, cell.top + 6, cell.right - 8, cell.bottom - 6};
            edit.text = L"Edit";
            edit.on = capture_loadout_ == index;
            edit.action = Action::LoadoutCapture;
            edit.arg = index;
            edit.hint = L"Set where this loadout is clicked: press Edit, hover the slot in game and press F2. "
                        L"Without one, a default point for your resolution is used.";
            add(std::move(edit));
        }
        std::wstring hint;
        if (capture_loadout_ >= 0) {
            hint = L"Capturing " + std::to_wstring(capture_loadout_ + 1) + L". Hover the game slot and press F2.";
        } else if (capture_watch_point_) {
            hint = L"Hover the pixel to watch and press F2.";
        } else if (bulk_capture_armed_) {
            hint = bulk_capture_active_ ? L"Recording clicks into this profile. Click each slot in order."
                                        : L"Ready. Press Shift+0, then click each slot.";
        } else if (profile.custom_order) {
            hint = L"Lights show enabled slots. Custom order is separate and stays as typed; repeats are allowed.";
        } else if (profile.vanilla_mode) {
            // What the Duration actually covers, so a loadout that doesn't
            // fit is visible here instead of just not happening in game.
            const auto plan = config::vanilla_click_plan(profile);
            if (plan.loadouts.empty()) {
                hint = L"Click a slot to include it. Edit captures its click point (hover it in game, press F2).";
            } else {
                hint = L"Duration " + std::to_wstring(profile.swap_count) + L" ms clicks " +
                       std::to_wstring(plan.loadouts.size()) + L": ";
                for (std::size_t i = 0; i < plan.loadouts.size(); ++i) {
                    hint += (i > 0 ? L", " : L"") + std::to_wstring(plan.loadouts[i]);
                }
                hint += L" (last at " + std::to_wstring(plan.times_ms.back()) + L" ms).";
                if (plan.next_loadout > 0) {
                    hint += L" " + std::to_wstring(plan.next_loadout) + L" next needs Duration " +
                            std::to_wstring(plan.next_needs_ms) + L" ms+.";
                }
            }
        } else {
            hint = L"Click a slot to include it. Edit captures its click point (hover it in game, press F2).";
        }
        caption({left + 14, hint_top + 4, right - 14, hint_top + 40}, hint);
    } else if (page_ == Page::Ports) {
        if (skip) {
            card({left, top, right, top + 76}, L"HOLD DURING SWAP");
            caption({left + 14, top + kSwapsCardHead, right - 14, top + 70},
                    L"The Skip profile never holds ports; it only swaps loadouts to skip dialogue. Turn it on and pick "
                    L"its trigger in Modules > Dialogue skip.");
        } else {
            const int hold_bottom = row_rect(top, 3) + 44;
            card({left, top, right, hold_bottom}, L"HOLD DURING SWAP");
            toggle_row(left, mid - 6, row_rect(top, 0), L"3074 UL", &config::SwapProfile::ul_3074);
            toggle_row(mid + 6, right, row_rect(top, 0), L"27K UL", &config::SwapProfile::ul_27k);
            toggle_row(left, mid - 6, row_rect(top, 1), L"3074 DL", &config::SwapProfile::dl_3074);
            toggle_row(mid + 6, right, row_rect(top, 1), L"27K DL", &config::SwapProfile::dl_27k);
            toggle_row(left, mid - 6, row_rect(top, 2), L"Auto disable buffering", &config::SwapProfile::auto_disable_buffering);
            caption({left + 14, row_rect(top, 3), right - 14, hold_bottom - 6},
                    L"Any mix can be held while swapping. Auto disable buffering turns buffering off on the held "
                    L"ports for the swap and restores it after.");

            const int release_top = hold_bottom + 12;
            const int release_bottom = row_rect(release_top, 2) + 40;
            card({left, release_top, right, release_bottom}, L"RELEASE");
            number_row(left, right, row_rect(release_top, 0), L"UL untick delay", &profile.untick_delay_ms, 0, 60000, L"ms");
            number_row(left, right, row_rect(release_top, 1), L"DL extra delay", &profile.dl_untick_delay_ms, 0, 60000, L"ms");
            caption({left + 14, row_rect(release_top, 2), right - 14, release_bottom - 6},
                    L"UL comes back after its delay; DL comes back that long plus its extra delay.");
        }
    } else {
        const int menus_rows = 2;
        const int menus_bottom = row_rect(top, menus_rows) + 44;
        card({left, top, right, menus_bottom}, L"MENUS");
        number_row(left, right, row_rect(top, 0), L"Inventory settle", &profile.pause_delay_ms, 0, 5000, L"ms");
        number_row(left, right, row_rect(top, 1), L"Loadout settle", &profile.loadout_delay_ms, 0, 5000, L"ms");
        caption({left + 14, row_rect(top, menus_rows), right - 14, menus_bottom - 6},
                L"Inventory settle → five keypresses with 15 ms after each → Loadout settle.");
        // Click delay tuner: measured from Destiny's frames during swaps.
        const int tuner_top = menus_bottom + 12;
        const int tuner_caption_row = 2;
        // Room for the longest result text (FPS, suggestion and a 20-entry
        // per-loadout list) at caption size in the narrowest window.
        const int tuner_caption_h = 5 * kSwapsRowHeight;
        const int tuner_buttons_y = row_rect(tuner_top, tuner_caption_row) + tuner_caption_h;
        const int tuner_bottom = tuner_buttons_y + 28 + 14;
        card({left, tuner_top, right, tuner_bottom}, L"CLICK DELAY TUNER");
        toggle_row(left, right, row_rect(tuner_top, 0), L"Measure from FPS", &config::SwapProfile::fps_tune);
        number_row(left, right, row_rect(tuner_top, 1), L"Frames per click", &profile.fps_tune_frames, 1, 5, L"");
        run::TunerResult tuned;
        const bool have_result = run::swap_frame_history().latest(profile.name, tuned);
        const auto& suggestion = tuned.suggestion;
        const bool can_apply = have_result && suggestion.click_delay_ms > 0;
        {
            std::wstring text;
            if (!profile.vanilla_mode) {
                text = L"Works with End on: Time swaps (Sequence page). This profile ends on Swaps.";
            } else if (!have_result) {
                text = profile.fps_tune
                    ? std::wstring(L"Run your swap a few times. Each swap times how long every click takes to register "
                                   L"in game, and a Click delay is suggested here.")
                    : std::wstring(L"Turn on Measure from FPS, then run your swap a few times. Each swap times how long "
                                   L"every click takes to register in game, and a Click delay is suggested here. "
                                   L"Duration stays as you set it.");
            } else if (suggestion.click_delay_ms == 0) {
                // No suggestion yet: say why, never show a guess.
                if (tuned.status == run::FrameStatus::NoFrames) {
                    text = L"Last swap: no frames seen from Destiny, so nothing was measured. BobLimt has to run as "
                           L"administrator with Destiny in front.";
                } else if (tuned.status == run::FrameStatus::ClockMismatch) {
                    text = L"Last swap: frames came in but their times didn't line up with the clicks, so nothing "
                           L"was measured. Please send BobLimt.swap-timing.txt (next to the exe).";
                } else {
                    text = L"Not enough data yet: " + std::to_wstring(suggestion.samples) + L" of " +
                           std::to_wstring(run::DelaySuggestion::kMinSamples) +
                           L" clicks measured. Run the swap again.";
                }
            } else {
                wchar_t line[160];
                if (tuned.have_frames) {
                    std::swprintf(line, std::size(line), L"Last swap: %d clicks at %.0f FPS, longest frame %.0f ms",
                                  tuned.clicks, tuned.fps, tuned.worst_frame_ms);
                    text = line;
                    text += tuned.early_clicks > 0
                        ? L", " + std::to_wstring(tuned.early_clicks) +
                              (tuned.early_clicks == 1 ? L" click came too early. " : L" clicks came too early. ")
                        : std::wstring(L", no clicks too early. ");
                } else {
                    text = L"Last swap: no frames seen. ";
                }
                if (tuned.equipped_clicks > 0 || tuned.moved_on_clicks > 0) {
                    text += std::to_wstring(tuned.equipped_clicks) + L" equipped, " +
                            std::to_wstring(tuned.moved_on_clicks) + L" moved on before equipping. ";
                }
                text += suggestion.based_on_equip
                    ? L"Suggested Click delay " + std::to_wstring(suggestion.click_delay_ms) +
                          L" ms until equipped (usually " + std::to_wstring(suggestion.equip_typical_ms) +
                          L" ms; clicks are read in " + std::to_wstring(suggestion.fastest_ms) + L" ms), "
                    : L"Suggested Click delay " + std::to_wstring(suggestion.click_delay_ms) +
                          L" ms to read the click (no equips seen yet: run it with a long Click delay like 100 ms "
                          L"so equips can show), ";
                text +=
                        std::to_wstring(suggestion.clicks_in_duration) + L" clicks in your " +
                        std::to_wstring(profile.swap_count) + L" ms. From " + std::to_wstring(suggestion.samples) +
                        L" clicks over " + std::to_wstring(suggestion.swaps) +
                        (suggestion.swaps == 1 ? L" swap." : L" swaps.");
                std::wstring per;
                for (std::size_t p = 0; p < suggestion.position_delays.size(); ++p) {
                    per += (p > 0 ? L", " : L"") + (suggestion.position_delays[p] > 0
                                                        ? std::to_wstring(suggestion.position_delays[p])
                                                        : std::wstring(L"-"));
                }
                if (!per.empty()) {
                    text += L" Per-loadout: " + per;
                    if (suggestion.ending_ms > 0) {
                        text += L" \x00B7 End " + std::to_wstring(suggestion.ending_ms);
                    }
                    text += L" ms.";
                }
            }
            caption({left + 14, row_rect(tuner_top, tuner_caption_row), right - 14,
                     row_rect(tuner_top, tuner_caption_row) + tuner_caption_h - 4},
                    std::move(text));
        }
        {
            Control apply;
            apply.kind = Kind::Button;
            apply.rect = {left + 14, tuner_buttons_y, left + 14 + 170, tuner_buttons_y + 28};
            apply.text = L"Apply suggestion";
            apply.on = can_apply;
            apply.action = can_apply ? Action::TunerApply : Action::None;
            apply.hint = profile.per_click_delays
                ? std::wstring(L"Sets Click delay and the per-loadout delays (and the ending wait) to the suggestion.")
                : std::wstring(L"Sets Click delay to the suggestion. With Per-loadout delays on, it fills those too.");
            add(std::move(apply));
            Control clear;
            clear.kind = Kind::Button;
            clear.rect = {left + 14 + 182, tuner_buttons_y, left + 14 + 182 + 110, tuner_buttons_y + 28};
            clear.text = L"Clear";
            clear.action = have_result ? Action::TunerClear : Action::None;
            clear.hint = L"Forgets the measured swaps for this profile, e.g. after changing FPS settings.";
            add(std::move(clear));
            Control log;
            log.kind = Kind::Button;
            log.rect = {left + 14 + 304, tuner_buttons_y, left + 14 + 304 + 110, tuner_buttons_y + 28};
            log.text = L"Open log";
            log.action = Action::TunerOpenLog;
            log.hint = L"Opens BobLimt.swap-timing.txt (next to BobLimt.exe), which has every click of every "
                       L"measured swap.";
            add(std::move(log));
        }

        const int checks_top = tuner_bottom + 12;
        // Per-loadout delays: one row per click position in the order, then
        // the ending loadout, in two columns.
        const auto order = config::swap_click_order(profile);
        const int positions = std::min(static_cast<int>(order.size()), config::kSwapClickPositions);
        // With Custom ending on, the ending card below owns the ending timing.
        const bool has_ending = profile.ending_loadout > 0 && !profile.custom_ending;
        const int entries = profile.per_click_delays ? positions + (has_ending ? 1 : 0) : 0;
        const int grid_rows = (entries + 1) / 2;
        const int caption_row = 3 + grid_rows;
        const int checks_bottom = row_rect(checks_top, caption_row) + (profile.per_click_delays ? 72 : 56);
        card({left, checks_top, right, checks_bottom}, L"CLICK CONFIRMS");
        toggle_row(left, right, row_rect(checks_top, 0), L"Hover confirm", &config::SwapProfile::hover_check);
        toggle_row(left, right, row_rect(checks_top, 1), L"Equip confirm", &config::SwapProfile::blink_check);
        toggle_row(left, right, row_rect(checks_top, 2), L"Per-loadout delays", &config::SwapProfile::per_click_delays);
        const std::wstring default_click = std::to_wstring(profile.swap_delay_ms) + L" ms";
        for (int e = 0; e < entries; ++e) {
            const bool ending_entry = e == positions;
            const int l = e % 2 == 0 ? left : mid + 6;
            const int r = e % 2 == 0 ? mid - 6 : right;
            const int y = row_rect(checks_top, 3 + e / 2);
            const int index = ending_entry ? config::kSwapEndingDelayIndex : e;
            const std::wstring text = ending_entry
                ? L"End \x00B7 loadout " + std::to_wstring(profile.ending_loadout)
                : std::to_wstring(e + 1) + L" \x00B7 loadout " + std::to_wstring(order[static_cast<std::size_t>(e)]);
            number_row(l, r, y, text, &profile.click_delays[static_cast<std::size_t>(index)], 0, 5000, L"ms",
                       ending_entry ? L"200 ms" : default_click.c_str());
            out[out.size() - 2].hint =
                ending_entry
                    ? L"How long the cursor sits on the ending loadout before its clicks start. 0 = 200 ms."
                    : L"Click " + std::to_wstring(e + 1) + L" in your order (loadout " +
                          std::to_wstring(order[static_cast<std::size_t>(e)]) +
                          L"): how long the cursor sits on it before clicking. 0 = Click delay.";
        }
        std::wstring confirms_text =
            L"Hover confirm waits for the slot border to turn white before clicking. Equip confirm re-clicks "
            L"until the slot flashes. Both assume the game runs at your monitor's resolution and give up after a short cap.";
        if (profile.per_click_delays) {
            confirms_text = entries == 0
                ? std::wstring(L"Per-loadout delays: no loadouts to click yet. Tick slots or type a custom order on Sequence.")
                : std::wstring(L"Per-loadout delays go by position in your click order, so 1 is the first loadout clicked "
                               L"whatever its number. Set 0 to use Click delay. They replace Advanced delay while on.");
        }
        caption({left + 14, row_rect(checks_top, caption_row), right - 14, checks_bottom - 6}, confirms_text);

        // Ending clicks: how the ending loadout gets clicked.
        const int ending_top = checks_bottom + 12;
        const int wait_count = profile.custom_ending ? std::clamp(profile.ending_click_count, 1, config::kMaxEndingClicks) : 0;
        const int wait_rows = (wait_count + 1) / 2;
        const int ending_caption_row = (profile.custom_ending ? 2 : 1) + wait_rows;
        const int ending_bottom = row_rect(ending_top, ending_caption_row) + 56;
        card({left, ending_top, right, ending_bottom}, L"ENDING CLICKS");
        toggle_row(left, right, row_rect(ending_top, 0), L"Custom ending", &config::SwapProfile::custom_ending);
        if (profile.custom_ending) {
            number_row(left, right, row_rect(ending_top, 1), L"Clicks", &profile.ending_click_count, 1,
                       config::kMaxEndingClicks, L"");
            for (int i = 0; i < wait_count; ++i) {
                const int l = i % 2 == 0 ? left : mid + 6;
                const int r = i % 2 == 0 ? mid - 6 : right;
                number_row(l, r, row_rect(ending_top, 2 + i / 2), L"Click " + std::to_wstring(i + 1) + L" wait",
                           &profile.ending_waits[static_cast<std::size_t>(i)], 0, 5000, L"ms");
                out[out.size() - 2].hint =
                    i == 0 ? std::wstring(L"Wait after the cursor lands on the ending loadout, before its first click. "
                                          L"Gives the last swap time to finish.")
                           : L"Wait before ending click " + std::to_wstring(i + 1) + L".";
            }
        }
        std::wstring ending_text;
        if (profile.ending_loadout <= 0) {
            ending_text = L"No ending loadout is set (Sequence > Ending loadout), so these clicks don't run.";
        } else if (profile.custom_ending) {
            int total = 0;
            for (int i = 0; i < wait_count; ++i) {
                total += profile.ending_waits[static_cast<std::size_t>(i)];
            }
            ending_text = L"Loadout " + std::to_wstring(profile.ending_loadout) + L" is clicked " +
                          std::to_wstring(wait_count) + (wait_count == 1 ? L" time" : L" times") +
                          L", waiting before each click as set. About " + std::to_wstring(total) + L" ms in total.";
        } else {
            ending_text = L"Built-in: loadout " + std::to_wstring(profile.ending_loadout) +
                          L" is clicked 8 times, waiting 200, 50, 50, then 10 ms five times (about 350 ms). "
                          L"Turn on Custom ending to change it.";
        }
        caption({left + 14, row_rect(ending_top, ending_caption_row), right - 14, ending_bottom - 6}, ending_text);
    }

    // Each row is a label followed by its control; both get the row's hint.
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (out[i].kind != Kind::Label) {
            continue;
        }
        if (out[i].hint.empty()) {
            out[i].hint = swap_hint(out[i].text);
        }
        if (!out[i].hint.empty() && i + 1 < out.size() && out[i + 1].kind != Kind::Label &&
            out[i + 1].kind != Kind::Card && out[i + 1].kind != Kind::Caption && out[i + 1].hint.empty()) {
            out[i + 1].hint = out[i].hint;
        }
    }

    return out;
}

void SwapsWindow::paint() {
    BufferedPaint buffered(hwnd_);
    HDC dc = buffered.dc();
    RECT client = buffered.client();
    const auto controls = layout(client);

    if (dx::init()) {
        dx::Canvas canvas(dc, client);
        if (canvas) {
            popup::shell(canvas, client, L"Swaps", last_mouse_, popup::embedded(hwnd_));
            paint_controls(canvas, client, controls);
            paint_hint(&canvas, dc, client, controls);
            return;
        }
    }

    draw_window_shell(dc, client, 22);
    if (!popup::embedded(hwnd_)) {
        draw_close_icon(dc, {client.right - 42, 8, client.right - 12, 38}, RGB(240, 240, 244), 2);
    }
    HFONT font = make_font(11, FW_SEMIBOLD);
    HGDIOBJ old_font = SelectObject(dc, font);
    paint_controls_gdi(dc, client, controls);
    paint_hint(nullptr, dc, client, controls);
    SelectObject(dc, old_font);
    DeleteObject(font);
}

void SwapsWindow::paint_controls(dx::Canvas& canvas, const RECT& client, const std::vector<Control>& controls) {
    const POINT cursor = last_mouse_;
    bool clipped = false;
    for (const auto& control : controls) {
        if (control.scrolls && !clipped) {
            canvas.push_clip(RECT{0, viewport_top(), client.right, client.bottom});
            clipped = true;
        }
        const RECT rect = screen_rect(control);
        if (control.scrolls && (rect.bottom < viewport_top() || rect.top > client.bottom)) {
            continue;
        }
        const bool hovered = control.action != Action::None && point_in(rect, cursor.x, cursor.y);
        switch (control.kind) {
        case Kind::Card:
            widgets::card(canvas, rect);
            if (!control.text.empty()) {
                widgets::section_label(canvas, RECT{rect.left + 14, rect.top + 12, rect.right - 14, rect.top + 26},
                                       control.text);
            }
            break;
        case Kind::Label:
            canvas.text(rect, control.text, dx::TextStyle{dx::Face::Ui, theme::kSizeBody, theme::kText});
            break;
        case Kind::Caption:
            canvas.text_wrapped(rect, control.text, dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted});
            break;
        case Kind::Button:
            if (control.action == Action::None) {
                widgets::button(canvas, rect, control.text, widgets::ButtonKind::Disabled, false);
            } else {
                widgets::button(canvas, rect, control.text,
                                control.on ? widgets::ButtonKind::Primary : widgets::ButtonKind::Normal, hovered);
            }
            break;
        case Kind::Chip:
            widgets::chip(canvas, rect, control.text, control.accent);
            break;
        case Kind::Toggle:
            widgets::toggle(canvas, rect, control.on, hovered);
            break;
        case Kind::Segmented: {
            const int count = static_cast<int>(control.options.size());
            const int hovered_segment = hovered ? widgets::segment_hit(rect, count, cursor.x, cursor.y) : -1;
            widgets::segmented(canvas, rect, control.options, control.selected, hovered_segment);
            break;
        }
        case Kind::Cell:
            canvas.fill_round(rect, control.on ? theme::kRaised : RGB(0x17, 0x19, 0x1C), theme::kRadiusChip);
            widgets::status_dot(canvas, rect.left + 16, (rect.top + rect.bottom) / 2,
                                control.on ? theme::accent() : RGB(0x3F, 0x44, 0x4A));
            canvas.text(RECT{rect.left + 28, rect.top, rect.left + 74, rect.bottom}, control.text,
                        dx::TextStyle{dx::Face::Mono, theme::kSizeCaption, control.on ? theme::kText : theme::kMuted});
            break;
        }
    }
    if (clipped) {
        canvas.pop_clip();
    }

    const int scroll_range = max_scroll(controls, client);
    if (scroll_range > 0) {
        const int track_top = viewport_top();
        const int track_height = client.bottom - track_top - 8;
        const int content = track_height + scroll_range;
        const int thumb_height = std::max(28, track_height * track_height / std::max(1, content));
        const int thumb_y = track_top + static_cast<int>((static_cast<double>(scroll_y_) / scroll_range) *
                                                         (track_height - thumb_height));
        canvas.fill_round(RECT{client.right - 8, thumb_y, client.right - 5, thumb_y + thumb_height},
                          theme::accent_dim(), theme::kRadiusPill);
    }
}

void SwapsWindow::paint_controls_gdi(HDC dc, const RECT& client, const std::vector<Control>& controls) {
    bool clipped = false;
    for (const auto& control : controls) {
        if (control.scrolls && !clipped) {
            IntersectClipRect(dc, 0, viewport_top(), client.right, client.bottom);
            clipped = true;
        }
        const RECT rect = screen_rect(control);
        if (control.scrolls && (rect.bottom < viewport_top() || rect.top > client.bottom)) {
            continue;
        }
        const bool hovered = control.action != Action::None && point_in(rect, last_mouse_.x, last_mouse_.y);
        switch (control.kind) {
        case Kind::Card:
            draw_popup_card(dc, rect);
            if (!control.text.empty()) {
                draw_section_label(dc, {rect.left + 14, rect.top + 8, rect.right - 14, rect.top + 26}, control.text);
            }
            break;
        case Kind::Label:
            text(dc, rect, control.text, kText);
            break;
        case Kind::Caption:
            text(dc, rect, control.text, kMuted, DT_LEFT | DT_WORDBREAK);
            break;
        case Kind::Button:
        case Kind::Chip:
            draw_popup_button(dc, rect, control.text, control.on || control.accent, hovered, 8);
            break;
        case Kind::Toggle:
            draw_popup_switch(dc, rect, control.on, hovered);
            break;
        case Kind::Segmented: {
            const int count = static_cast<int>(control.options.size());
            for (int i = 0; i < count; ++i) {
                const RECT cell = widgets::segment_rect(rect, count, i);
                draw_popup_button(dc, cell, control.options[static_cast<std::size_t>(i)], i == control.selected,
                                  point_in(cell, last_mouse_.x, last_mouse_.y), 8);
            }
            break;
        }
        case Kind::Cell:
            fill_ui_surface(dc, rect, kSurface, 7);
            stroke_round(dc, rect, control.on ? g_ui_accent : kBorder, 7);
            text(dc, {rect.left + 14, rect.top, rect.left + 74, rect.bottom}, control.text, control.on ? kText : kMuted);
            break;
        }
    }
    if (clipped) {
        SelectClipRgn(dc, nullptr);
    }
}

void SwapsWindow::on_mouse_wheel(short delta) {
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int range = max_scroll(layout(client), client);
    const int next = std::clamp(scroll_y_ - (delta / WHEEL_DELTA) * 48, 0, range);
    if (next != scroll_y_) {
        scroll_y_ = next;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SwapsWindow::sync_editing_topmost() {
    if (!hwnd_) {
        return;
    }
    const bool editing = bulk_capture_armed_ || bulk_capture_active_;
    SetWindowPos(hwnd_, editing ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void SwapsWindow::on_mouse_move(int x, int y) {
    last_mouse_ = {x, y};
    RECT client{};
    GetClientRect(hwnd_, &client);
    const auto controls = layout(client);
    const int next = hit_control(controls, client, x, y);
    // Segmented controls highlight per segment, so they repaint on every move.
    const bool segmented = next >= 0 && controls[static_cast<std::size_t>(next)].kind == Kind::Segmented;
    bool repaint = next != hover_control_ || segmented;
    hover_control_ = next;

    // Tooltips: resting on a new hinted control restarts the delay (the
    // capture timer shows it); a visible one follows the cursor.
    const int hint = hint_control(controls, client, x, y);
    if (hint != hint_control_) {
        hint_control_ = hint;
        hint_since_ = std::chrono::steady_clock::now();
        repaint = repaint || hint_visible_;
        hint_visible_ = false;
    } else if (hint_visible_) {
        repaint = true;
    }
    if (repaint) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SwapsWindow::on_char(WPARAM key) {
    if (editing_number_ == nullptr && editing_text_ == nullptr) {
        return;
    }

    if (key == VK_RETURN) {
        if (editing_number_ != nullptr) {
            commit_number_edit();
        } else {
            commit_text_edit();
        }
    } else if (key == VK_ESCAPE) {
        cancel_edits();
    } else if (key == VK_BACK) {
        if (edit_replace_on_next_char_) {
            edit_buffer_.clear();
            edit_replace_on_next_char_ = false;
        } else if (!edit_buffer_.empty()) {
            edit_buffer_.pop_back();
        }
    } else {
        bool accept = false;
        std::size_t limit = 6;
        if (editing_number_ != nullptr) {
            accept = key >= L'0' && key <= L'9';
        } else if (editing_order_text_) {
            accept = (key >= L'0' && key <= L'9') || key == L',' || key == L' ';
            limit = 60;
        } else {
            accept = key >= 32 && key < 127;
            limit = 20;
        }
        if (accept) {
            if (edit_replace_on_next_char_) {
                edit_buffer_.clear();
                edit_replace_on_next_char_ = false;
            }
            if (edit_buffer_.size() < limit) {
                edit_buffer_.push_back(static_cast<wchar_t>(key));
            }
        }
    }

    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SwapsWindow::reset_edits() {
    if (editing_number_ != nullptr) {
        commit_number_edit();
    }
    if (editing_text_ != nullptr) {
        commit_text_edit();
    }
    capture_loadout_ = -1;
    capture_watch_point_ = false;
    capture_target_ = nullptr;
    pending_swap_combo_.clear();
    bulk_capture_armed_ = false;
    bulk_capture_active_ = false;
    bulk_capture_index_ = 0;
    bulk_capture_wait_for_mouse_release_ = false;
    sync_editing_topmost();
}

void SwapsWindow::on_click(int x, int y) {
    RECT client{};
    GetClientRect(hwnd_, &client);
    if (!popup::embedded(hwnd_) && point_in({client.right - 42, 8, client.right - 12, 38}, x, y)) {
        DestroyWindow(hwnd_);
        return;
    }

    // A click dismisses the tooltip until the mouse rests on another control.
    hint_visible_ = false;
    hint_since_ = std::chrono::steady_clock::now() + std::chrono::hours(1);

    const auto controls = layout(client);
    const int index = hit_control(controls, client, x, y);
    const Control* hit = index >= 0 ? &controls[static_cast<std::size_t>(index)] : nullptr;

    // Any click ends an inline edit; clicking the field being edited just
    // keeps it open.
    if (editing_number_ != nullptr || editing_text_ != nullptr) {
        const bool same_number = hit != nullptr && hit->action == Action::Number && hit->number == editing_number_ &&
                                 editing_number_ != nullptr;
        const bool same_text = hit != nullptr && editing_text_ != nullptr &&
                               hit->action == Action::OrderText && editing_order_text_;
        if (same_number || same_text) {
            return;
        }
        if (editing_number_ != nullptr) {
            commit_number_edit();
        } else {
            commit_text_edit();
        }
    }

    if (hit != nullptr) {
        activate(*hit, x, y);
    } else if (!popup::embedded(hwnd_)) {
        ReleaseCapture();
        SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SwapsWindow::activate(const Control& control, int x, int y) {
    auto& profile = active_profile();
    const RECT rect = screen_rect(control);
    switch (control.action) {
    case Action::None:
        break;
    case Action::ProfileTab:
        reset_edits();
        active_profile_index_ = std::clamp(control.arg, 0, static_cast<int>(config_.swap_profiles.size()) - 1);
        scroll_y_ = 0;
        break;
    case Action::Page: {
        const int segment = widgets::segment_hit(rect, static_cast<int>(control.options.size()), x, y);
        if (segment >= 0 && segment != static_cast<int>(page_)) {
            reset_edits();
            page_ = static_cast<Page>(segment);
            scroll_y_ = 0;
        }
        break;
    }
    case Action::SwapBind:
        reset_edits();
        capture_target_ = &profile.keybind;
        SetFocus(hwnd_);
        break;
    case Action::Number:
        start_number_edit(control.number, control.number_min, control.number_max);
        break;
    case Action::Flag:
        if (control.flag != nullptr) {
            profile.*control.flag = !(profile.*control.flag);
            save();
        }
        break;
    case Action::EndMode: {
        const int segment = widgets::segment_hit(rect, 2, x, y);
        if (segment >= 0 && (segment == 1) != profile.vanilla_mode) {
            profile.vanilla_mode = segment == 1;
            profile.swap_count = profile.vanilla_mode ? std::clamp(profile.swap_count, 1, 60000)
                                                      : std::clamp(profile.swap_count, 1, 999);
            save();
        }
        break;
    }
    case Action::OrderMode: {
        const int segment = widgets::segment_hit(rect, 2, x, y);
        if (segment >= 0 && (segment == 1) != profile.custom_order) {
            profile.custom_order = segment == 1;
            if (profile.custom_order && profile.order.empty()) {
                // Seed the text with the current slot selection.
                for (std::size_t i = 0; i < profile.loadout_enabled.size(); ++i) {
                    if (profile.loadout_enabled[i]) {
                        profile.order += (profile.order.empty() ? "" : ",") + std::to_string(i + 1);
                    }
                }
            }
            save();
        }
        break;
    }
    case Action::OrderText:
        start_text_edit(&profile.order, true);
        break;
    case Action::TunerApply: {
        run::TunerResult tuned;
        if (run::swap_frame_history().latest(profile.name, tuned) && tuned.suggestion.click_delay_ms > 0) {
            const auto& suggestion = tuned.suggestion;
            profile.swap_delay_ms = std::clamp(suggestion.click_delay_ms, 1, 5000);
            if (profile.per_click_delays) {
                for (std::size_t p = 0; p < suggestion.position_delays.size() &&
                                        p < static_cast<std::size_t>(config::kSwapClickPositions);
                     ++p) {
                    if (suggestion.position_delays[p] > 0) {
                        profile.click_delays[p] = std::min(suggestion.position_delays[p], 5000);
                    }
                }
                if (suggestion.ending_ms > 0 && profile.ending_loadout > 0 && !profile.custom_ending) {
                    profile.click_delays[config::kSwapEndingDelayIndex] = std::min(suggestion.ending_ms, 5000);
                }
            }
            save();
        }
        break;
    }
    case Action::TunerClear:
        run::swap_frame_history().clear(profile.name);
        break;
    case Action::TunerOpenLog: {
        auto folder = tuning::app_folder();
        if (folder.empty()) {
            wchar_t exe[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            folder = std::filesystem::path(exe).parent_path();
        }
        const auto file = folder / "BobLimt.swap-timing.txt";
        std::error_code ec;
        if (!std::filesystem::exists(file, ec)) {
            std::ofstream out(file, std::ios::app);
            out << "BobLimt swap timing log. Each Time swap with Measure from FPS on adds an entry here.\n\n";
        }
        ShellExecuteW(hwnd_, L"open", file.wstring().c_str(), nullptr, folder.wstring().c_str(), SW_SHOWNORMAL);
        break;
    }
    case Action::BulkEdit:
        bulk_capture_armed_ = !bulk_capture_armed_;
        bulk_capture_active_ = false;
        bulk_capture_index_ = 0;
        bulk_capture_wait_for_mouse_release_ = false;
        capture_loadout_ = -1;
        capture_watch_point_ = false;
        sync_editing_topmost();
        break;
    case Action::LoadoutToggle: {
        const auto slot = static_cast<std::size_t>(control.arg);
        if (slot < profile.loadout_enabled.size()) {
            profile.loadout_enabled[slot] = !profile.loadout_enabled[slot];
            save();
        }
        break;
    }
    case Action::LoadoutCapture:
        capture_loadout_ = control.arg;
        capture_watch_point_ = false;
        SetFocus(hwnd_);
        break;
    case Action::WatchCapture:
        capture_loadout_ = -1;
        capture_watch_point_ = true;
        SetFocus(hwnd_);
        break;
    }
}

void SwapsWindow::capture_key(WPARAM key) {
    if (capture_target_ == nullptr) {
        return;
    }

    if (key == VK_ESCAPE) {
        finalize_swap_capture({});
    } else {
        pending_swap_combo_ = capture_combo_from_key(key);
        pending_swap_combo_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SwapsWindow::finalize_swap_capture(const std::vector<core::KeyCode>& combo) {
    if (capture_target_ != nullptr) {
        *capture_target_ = combo;
    }
    capture_target_ = nullptr;
    suppress_combo_until_released(combo);
    pending_swap_combo_.clear();
    save();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SwapsWindow::save() {
    config_.save(config_path_);
    config::note_swap_profiles_changed();
}

void SwapsWindow::start_number_edit(int* target, int min_value, int max_value) {
    if (editing_text_ != nullptr) {
        commit_text_edit();
    }
    editing_number_ = target;
    editing_number_min_ = min_value;
    editing_number_max_ = max_value;
    edit_buffer_ = std::to_wstring(*target);
    edit_replace_on_next_char_ = true;
    SetFocus(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SwapsWindow::commit_number_edit() {
    if (editing_number_ != nullptr) {
        *editing_number_ = parse_number_text(edit_buffer_, *editing_number_, editing_number_min_, editing_number_max_);
        save();
    }
    editing_number_ = nullptr;
    edit_buffer_.clear();
    edit_replace_on_next_char_ = false;
}

void SwapsWindow::start_text_edit(std::string* target, bool order_text) {
    if (editing_number_ != nullptr) {
        commit_number_edit();
    }
    editing_text_ = target;
    editing_order_text_ = order_text;
    edit_buffer_ = widen_ascii(*target);
    edit_replace_on_next_char_ = !order_text;
    SetFocus(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SwapsWindow::commit_text_edit() {
    if (editing_text_ != nullptr) {
        std::string value = narrow_ascii(edit_buffer_);
        if (editing_order_text_ || !value.empty()) {
            *editing_text_ = std::move(value);
            save();
        }
    }
    editing_text_ = nullptr;
    editing_order_text_ = false;
    edit_buffer_.clear();
    edit_replace_on_next_char_ = false;
}

void SwapsWindow::cancel_edits() {
    editing_number_ = nullptr;
    editing_text_ = nullptr;
    editing_order_text_ = false;
    edit_buffer_.clear();
    edit_replace_on_next_char_ = false;
    InvalidateRect(hwnd_, nullptr, FALSE);
}

std::wstring SwapsWindow::number_text(const int* value, const wchar_t* suffix) const {
    if (editing_number_ == value) {
        return edit_buffer_ + L"|";
    }
    return std::to_wstring(*value) + suffix;
}

AhkManagerWindow::AhkManagerWindow() = default;

bool AhkManagerWindow::create(HINSTANCE instance, HWND owner) {
    instance_ = instance;
    ahk_directory();
    refresh();

    WNDCLASSW wc{};
    wc.lpfnWndProc = AhkManagerWindow::window_proc;
    wc.hInstance = instance_;
    wc.lpszClassName = L"BobLimtAhkManager";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"AHK Manager",
                            WS_CHILD | WS_CLIPSIBLINGS,
                            CW_USEDEFAULT, CW_USEDEFAULT, 430, 460,
                            owner, nullptr, instance_, this);
    if (!hwnd_) {
        return false;
    }

    show();
    return true;
}

void AhkManagerWindow::show() {
    show_popup_window(hwnd_);
}

HWND AhkManagerWindow::hwnd() const {
    return hwnd_;
}

LRESULT CALLBACK AhkManagerWindow::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<AhkManagerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = reinterpret_cast<AhkManagerWindow*>(create->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }
    return self ? self->handle_message(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT AhkManagerWindow::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_NCHITTEST: {
        POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        ScreenToClient(hwnd_, &point);
        RECT client{};
        GetClientRect(hwnd_, &client);
        // Always embedded in practice (WS_CHILD): the top strip must never
        // report HTCAPTION here, or a click-drag there moves this child
        // window inside its parent instead of reaching on_click().
        if (!popup::embedded(hwnd_) && point.y >= 0 && point.y < 52 && !(point.x >= client.right - 232 && point.x < client.right - 12 && point.y >= 10 && point.y < 40)) {
            return HTCAPTION;
        }
        return HTCLIENT;
    }
    case WM_PAINT:
        paint();
        return 0;
    case WM_LBUTTONDOWN: {
        on_click(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
    }
    case WM_MOUSEWHEEL:
        on_mouse_wheel(GET_WHEEL_DELTA_WPARAM(wparam));
        return 0;
    case WM_DESTROY:
        hwnd_ = nullptr;
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
}

void AhkManagerWindow::refresh() {
    scripts_ = load_ahk_scripts();
    clamp_scroll();
    if (hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void AhkManagerWindow::paint() {
    BufferedPaint buffered(hwnd_);
    HDC dc = buffered.dc();
    RECT client = buffered.client();

    if (dx::init()) {
        dx::Canvas canvas(dc, client);
        if (canvas) {
            POINT cursor{};
            GetCursorPos(&cursor);
            ScreenToClient(hwnd_, &cursor);
            popup::shell(canvas, client, L"AHK scripts", cursor, popup::embedded(hwnd_));

            const RECT folder = popup::action_rect(client, 1);
            const RECT refresh = popup::action_rect(client, 0);
            widgets::icon_button(canvas, folder, widgets::Icon::Folder, L"Folder", widgets::ButtonKind::Normal,
                                 point_in(folder, cursor.x, cursor.y));
            widgets::icon_button(canvas, refresh, widgets::Icon::Refresh, L"Refresh", widgets::ButtonKind::Normal,
                                 point_in(refresh, cursor.x, cursor.y));
            canvas.text(RECT{popup::kPad + 2, 0, folder.left - 12, popup::kTitlebar},
                        L"Start and stop the AutoHotkey scripts in your Ahk folder.",
                        dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted});

            const RECT area = popup::body_below_actions(client);
            const RECT inner = popup::card(canvas, area, L"SCRIPTS");

            if (scripts_.empty()) {
                canvas.text(RECT{inner.left + 14, inner.top + 20, inner.right - 14, inner.top + 60},
                            L"Drop .ahk files into the Ahk folder",
                            dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted},
                            dx::HAlign::Center);
            } else {
                canvas.push_clip(RECT{inner.left, inner.top, inner.right, area.bottom - 8});
                int y = inner.top - scroll_y_;
                bool first = true;
                for (const auto& script : scripts_) {
                    const RECT row{inner.left, y, inner.right, y + kAhkRowHeight};
                    if (row.bottom >= inner.top && row.top <= area.bottom) {
                        if (!first) {
                            canvas.hairline(row.left + 14, row.right - 14, row.top);
                        }
                        const bool running = script.pid != 0;
                        widgets::status_dot(canvas, row.left + 17, (row.top + row.bottom) / 2,
                                            running ? theme::accent() : RGB(0x3F, 0x44, 0x4A));

                        auto display = script.name;
                        if (display.size() > 4 &&
                            wide_equals_ignore_case(display.substr(display.size() - 4), L".ahk")) {
                            display.resize(display.size() - 4);
                        }
                        canvas.text(RECT{row.left + 30, row.top, row.right - 150, row.bottom},
                                    display,
                                    dx::TextStyle{dx::Face::Mono, 12.0f,
                                                  running ? theme::kText : theme::kText2});
                        canvas.text(RECT{row.right - 148, row.top, row.right - 62, row.bottom},
                                    running ? L"running" : L"stopped",
                                    dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted},
                                    dx::HAlign::Right);

                        const RECT toggle = widgets::toggle_rect(row, row.right - 14);
                        widgets::toggle(canvas, toggle, running,
                                        point_in(toggle, cursor.x, cursor.y));
                    }
                    y += kAhkRowHeight;
                    first = false;
                }
                canvas.pop_clip();
            }

            if (feedback_until_ > std::chrono::steady_clock::now() && !feedback_.empty()) {
                popup::footer(canvas, client, feedback_, theme::accent());
            }
            return;
        }
    }

    draw_window_shell(dc, client, 22);

    draw_popup_titlebar(dc, client, L"AHK Manager");

    HFONT font = make_font(10, FW_SEMIBOLD);
    HGDIOBJ old_font = SelectObject(dc, font);
    const auto button = [&](RECT rect, const std::wstring& label, bool active = false) {
        draw_popup_button(dc, rect, label, active, false);
    };

    button({client.right - 232, 10, client.right - 146, 40}, L"Folder");
    button({client.right - 138, 10, client.right - 50, 40}, L"Refresh");

    RECT list{16, 58, client.right - 16, client.bottom - 18};
    draw_popup_card(dc, list);
    draw_section_label(dc, {list.left + 14, list.top + 8, list.right - 14, list.top + 28}, L"SCRIPTS");

    HRGN clip = CreateRectRgn(list.left + 1, list.top + 1, list.right - 1, list.bottom - 1);
    SelectClipRgn(dc, clip);
    const int row_height = 42;
    int y = list.top + 34 - scroll_y_;
    if (scripts_.empty()) {
        HFONT empty_font = make_font(10, FW_NORMAL);
        SelectObject(dc, empty_font);
        text(dc, {list.left + 14, list.top + 20, list.right - 14, list.top + 76},
             L"Drop .ahk files into the Ahk folder.", kMuted, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        SelectObject(dc, font);
        DeleteObject(empty_font);
    } else {
        for (const auto& script : scripts_) {
            RECT row{list.left + 10, y, list.right - 10, y + 34};
            if (row.bottom >= list.top && row.top <= list.bottom) {
                const bool active = script.pid != 0;
                draw_popup_card(dc, row, active, false, 8);
                auto display = script.name;
                if (display.size() > 4 && wide_equals_ignore_case(display.substr(display.size() - 4), L".ahk")) {
                    display.resize(display.size() - 4);
                }
                text(dc, {row.left + 14, row.top, row.right - 90, row.bottom}, display, kText, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                draw_popup_switch(dc, {row.right - 68, row.top + 5, row.right - 16, row.top + 29}, active);
            }
            y += row_height;
        }
    }
    SelectClipRgn(dc, nullptr);
    DeleteObject(clip);

    if (feedback_until_ > std::chrono::steady_clock::now() && !feedback_.empty()) {
        text(dc, {22, client.bottom - 18, client.right - 22, client.bottom - 2}, feedback_, g_ui_accent, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    SelectObject(dc, old_font);
    DeleteObject(font);
}

void AhkManagerWindow::on_click(int x, int y) {
    RECT client{};
    GetClientRect(hwnd_, &client);

    if (dx::available()) {
        if (point_in(popup::action_rect(client, 1), x, y)) {
            open_folder();
            return;
        }
        if (point_in(popup::action_rect(client, 0), x, y)) {
            refresh();
            feedback_ = L"Refreshed";
            feedback_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        const RECT inner = popup::card_body_for_hit(popup::body_below_actions(client));
        if (point_in(RECT{inner.left, inner.top, inner.right, client.bottom - popup::kPad}, x, y)) {
            const int relative = y - inner.top + scroll_y_;
            const int index = relative >= 0 ? relative / kAhkRowHeight : -1;
            if (index >= 0 && index < static_cast<int>(scripts_.size())) {
                toggle_script(static_cast<std::size_t>(index));
            }
            return;
        }
        if ((GetWindowLongPtrW(hwnd_, GWL_STYLE) & WS_CHILD) == 0) {
            ReleaseCapture();
            SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        }
        return;
    }

    if (point_in({client.right - 42, 10, client.right - 12, 40}, x, y)) {
        DestroyWindow(hwnd_);
        return;
    }
    if (point_in({client.right - 232, 10, client.right - 146, 40}, x, y)) {
        open_folder();
        return;
    }
    if (point_in({client.right - 138, 10, client.right - 50, 40}, x, y)) {
        refresh();
        feedback_ = L"Refreshed";
        feedback_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    RECT list{16, 58, client.right - 16, client.bottom - 18};
    if (point_in(list, x, y)) {
        const int relative_y = y - list.top - 34 + scroll_y_;
        const int index = relative_y >= 0 ? relative_y / 42 : -1;
        if (index >= 0 && index < static_cast<int>(scripts_.size())) {
            toggle_script(static_cast<std::size_t>(index));
        }
        return;
    }

    if ((GetWindowLongPtrW(hwnd_, GWL_STYLE) & WS_CHILD) == 0) {
        if ((GetWindowLongPtrW(hwnd_, GWL_STYLE) & WS_CHILD) == 0) {
            ReleaseCapture();
            SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        }
    }
}

void AhkManagerWindow::on_mouse_wheel(short delta) {
    scroll_y_ -= (delta / WHEEL_DELTA) * 45;
    clamp_scroll();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void AhkManagerWindow::open_folder() {
    const auto directory = ahk_directory();
    ShellExecuteW(hwnd_, L"open", L"explorer.exe", directory.c_str(), nullptr, SW_SHOWNORMAL);
}

void AhkManagerWindow::toggle_script(std::size_t index) {
    if (index >= scripts_.size()) {
        return;
    }

    auto& script = scripts_[index];
    bool ok = false;
    if (script.pid != 0) {
        ok = stop_ahk_script(script.pid);
        if (ok) {
            feedback_ = L"Stopped " + script.name;
            script.pid = 0;
        }
    } else {
        DWORD pid = 0;
        ok = start_ahk_script(script.name, pid);
        if (ok) {
            feedback_ = L"Started " + script.name;
            script.pid = pid;
        }
    }
    if (!ok) {
        feedback_ = L"Could not toggle " + script.name;
    }
    feedback_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    refresh();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void AhkManagerWindow::clamp_scroll() {
    scroll_y_ = std::clamp(scroll_y_, 0, max_scroll());
}

int AhkManagerWindow::max_scroll() const {
    if (!hwnd_) {
        return 0;
    }
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int visible = std::max(0, static_cast<int>(client.bottom - 18 - 58 - 44));
    const int content = static_cast<int>(scripts_.size()) * 42;
    return std::max(0, content - visible);
}

// ---- Crosshair page --------------------------------------------------------

namespace {

constexpr std::array<std::uint32_t, 6> kCrosshairSwatches{
    0x00FF7F, 0xFF3B3B, 0x00E5FF, 0xFFE600, 0xFF4DFF, 0xFFFFFF};
constexpr int kCrosshairImageCardHeight = 112;
// Rows per group card: Crosshair, Look, Size.
constexpr std::array<int, 3> kCrosshairGroupRows{3, 3, 4};
// Message the shell uses to carry a drop's HDROP across the elevation boundary.
constexpr UINT kCopyGlobalData = 0x0049;

COLORREF crosshair_color(std::uint32_t rgb) {
    return RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
}

std::uint32_t crosshair_rgb(COLORREF color) {
    return (static_cast<std::uint32_t>(GetRValue(color)) << 16) |
           (static_cast<std::uint32_t>(GetGValue(color)) << 8) | GetBValue(color);
}

crosshair::Settings crosshair_look(const config::Config& config) {
    crosshair::Settings look{};
    look.style = static_cast<crosshair::Style>(std::clamp(config.crosshair_style, 0, 2));
    look.color = crosshair_color(config.crosshair_rgb);
    look.size = config.crosshair_size;
    look.thickness = config.crosshair_thickness;
    look.gap = config.crosshair_gap;
    look.opacity = config.crosshair_opacity;
    look.outline = config.crosshair_outline;
    look.image_scale = config.crosshair_image_scale;
    look.image_recolor = config.crosshair_image_recolor;
    look.image_fill = config.crosshair_image_fill;
    return look;
}

int snap(int value, int step) {
    return static_cast<int>(std::lround(static_cast<double>(value) / step)) * step;
}

}  // namespace

CrosshairPage::CrosshairPage(config::Config& config, std::filesystem::path config_path)
    : config_(config),
      config_path_(std::move(config_path)) {}

bool CrosshairPage::create(HINSTANCE instance, HWND owner) {
    instance_ = instance;

    WNDCLASSW wc{};
    wc.lpfnWndProc = CrosshairPage::window_proc;
    wc.hInstance = instance_;
    wc.lpszClassName = L"BobLimtCrosshair";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    hwnd_ = CreateWindowExW(WS_EX_ACCEPTFILES, wc.lpszClassName, L"Crosshair",
                            WS_CHILD | WS_CLIPSIBLINGS, CW_USEDEFAULT, CW_USEDEFAULT, 640, 700,
                            owner, nullptr, instance_, this);
    if (!hwnd_) {
        return false;
    }

    // The app runs elevated and Explorer doesn't, so UIPI drops file drops
    // unless these three messages are let through.
    ChangeWindowMessageFilterEx(hwnd_, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hwnd_, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hwnd_, kCopyGlobalData, MSGFLT_ALLOW, nullptr);
    DragAcceptFiles(hwnd_, TRUE);

    show();
    return true;
}

void CrosshairPage::show() {
    show_popup_window(hwnd_);
}

HWND CrosshairPage::hwnd() const {
    return hwnd_;
}

LRESULT CALLBACK CrosshairPage::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<CrosshairPage*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = reinterpret_cast<CrosshairPage*>(create->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }
    return self ? self->handle_message(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
}

std::wstring CrosshairPage::hint_at(int x, int y) const {
    RECT client{};
    GetClientRect(hwnd_, &client);
    const Layout l = layout(client);
    const bool custom = config_.crosshair_style == static_cast<int>(crosshair::Style::Custom);
    const std::pair<const RECT*, const wchar_t*> hints[] = {
        {&l.enabled_row, L"Draws a crosshair in the middle of the screen while Destiny is the focused window."},
        {&l.menus_row, L"Hides the crosshair while a game menu is open (inventory, director, pause), detected by "
                       L"the mouse cursor showing."},
        {&l.bind_row, L"A key that shows or hides the crosshair. Click, then press the key; Esc clears it."},
        {&l.style_row, L"The crosshair shape. Custom uses your own image (drop one in the box below)."},
        {&l.color_row, L"Crosshair colour: pick a swatch, or Custom for any colour."},
        {&l.outline_row, custom ? L"Draws your image's lines in the colour above instead of its own colours."
                                : L"A thin dark edge around the crosshair so it stays visible on bright scenes."},
        {&l.size_row, custom ? L"How big your image is drawn." : L"How long the crosshair's lines are."},
        {&l.thickness_row, custom ? L"Fills the enclosed areas of your image with the colour above. 0 = no fill."
                                  : L"How thick the crosshair's lines are."},
        {&l.gap_row, L"Empty space between the centre and where the lines start."},
        {&l.opacity_row, L"How see-through the crosshair is."},
        {&l.drop_zone, L"Drop a PNG here (or Browse) to use your own crosshair image. Plain backgrounds are removed "
                       L"automatically."},
    };
    for (const auto& [rect, hint] : hints) {
        if (point_in(*rect, x, y)) {
            return hint;
        }
    }
    return {};
}

LRESULT CrosshairPage::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint();
        return 0;
    case WM_LBUTTONDOWN:
        tip_.dismiss();
        on_click(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
    case WM_MOUSEMOVE: {
        if (dragging_ != Slider::None) {
            drag_slider(GET_X_LPARAM(lparam));
            return 0;
        }
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&track);
        tip_.track(hwnd_, hint_at(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)));
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSELEAVE:
        tip_.reset();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP:
        if (dragging_ != Slider::None) {
            dragging_ = Slider::None;
            if (GetCapture() == hwnd_) {
                ReleaseCapture();
            }
            save();
        }
        return 0;
    case WM_CAPTURECHANGED:
        if (dragging_ != Slider::None) {
            dragging_ = Slider::None;
            save();
        }
        return 0;
    case WM_DROPFILES: {
        auto* drop = reinterpret_cast<HDROP>(wparam);
        wchar_t file[MAX_PATH] = {};
        if (DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0) > 0 &&
            DragQueryFileW(drop, 0, file, MAX_PATH) > 0) {
            import_image(file);
        }
        DragFinish(drop);
        return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        // F10 and Alt combos arrive as WM_SYSKEYDOWN, so both are captured.
        if (capturing_bind_) {
            if (wparam == VK_ESCAPE) {
                finish_bind_capture({});
            } else if (const auto combo = capture_combo_from_key(wparam); !combo.empty()) {
                pending_bind_ = combo;
                pending_bind_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    case WM_TIMER:
        if (wparam == kComboCaptureTimerId) {
            // Mouse buttons raise no key message, so poll them while armed.
            if (capturing_bind_) {
                if (const int mb = pressed_mouse_button()) {
                    pending_bind_ = capture_combo_from_key(static_cast<WPARAM>(mb));
                    pending_bind_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
                }
                if (!pending_bind_.empty() && std::chrono::steady_clock::now() >= pending_bind_until_) {
                    finish_bind_capture(pending_bind_);
                }
            }
            return 0;
        }
        // Clears the footer once the feedback expires.
        KillTimer(hwnd_, 1);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd_, kComboCaptureTimerId);
        DragAcceptFiles(hwnd_, FALSE);
        hwnd_ = nullptr;
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
}

CrosshairPage::Layout CrosshairPage::layout(const RECT& client) const {
    Layout l{};
    const RECT body = popup::body(client);
    const int width = body.right - body.left;
    const int list_width = std::max(300, (width - 14) * 3 / 5);
    l.list = RECT{body.left, body.top, body.left + list_width, body.bottom};

    const std::vector<int> counts(kCrosshairGroupRows.begin(), kCrosshairGroupRows.end());
    const auto row = [&](int group, int index) { return popup::row_rect(l.list, counts, group, index); };
    const auto centred = [](const RECT& r, int right, int w, int h) {
        const int cy = (r.top + r.bottom) / 2;
        return RECT{right - w, cy - h / 2, right, cy + h / 2 + (h & 1)};
    };

    l.enabled_row = row(0, 0);
    l.enabled_toggle = widgets::toggle_rect(l.enabled_row, l.enabled_row.right - 14);
    l.menus_row = row(0, 1);
    l.menus_toggle = widgets::toggle_rect(l.menus_row, l.menus_row.right - 14);
    l.bind_row = row(0, 2);

    l.style_row = row(1, 0);
    l.style_segment = centred(l.style_row, l.style_row.right - 14, 180, 26);
    l.color_row = row(1, 1);
    l.color_pick = centred(l.color_row, l.color_row.right - 14, 64, 24);
    int swatch_right = l.color_pick.left - 10;
    for (int i = static_cast<int>(l.swatches.size()) - 1; i >= 0; --i) {
        l.swatches[static_cast<std::size_t>(i)] = centred(l.color_row, swatch_right, 18, 18);
        swatch_right -= 24;
    }
    l.outline_row = row(1, 2);
    l.outline_toggle = widgets::toggle_rect(l.outline_row, l.outline_row.right - 14);

    const auto slider_track = [](const RECT& r) {
        return RECT{r.left + 104, r.top, r.right - 58, r.bottom};
    };
    l.size_row = row(2, 0);
    l.size_slider = slider_track(l.size_row);
    l.thickness_row = row(2, 1);
    l.thickness_slider = slider_track(l.thickness_row);
    l.gap_row = row(2, 2);
    l.gap_slider = slider_track(l.gap_row);
    l.opacity_row = row(2, 3);
    l.opacity_slider = slider_track(l.opacity_row);

    // Preview sits beside the lists, spanning the same height as their cards.
    const RECT first_card = popup::group_card_rect(l.list, counts, 0);
    const RECT last_card = popup::group_card_rect(l.list, counts, 2);
    l.preview = RECT{l.list.right + 14, first_card.top, body.right, last_card.bottom};
    const RECT preview_inner = popup::card_body_for_hit(l.preview);
    l.preview_stage = RECT{preview_inner.left + 14, preview_inner.top, preview_inner.right - 14,
                           preview_inner.bottom - 4};

    const int image_top = last_card.bottom + 16;
    l.image_card = RECT{body.left, image_top, body.right, image_top + kCrosshairImageCardHeight};
    l.browse = RECT{l.image_card.right - 14 - 76, l.image_card.top + 8, l.image_card.right - 14,
                    l.image_card.top + 32};
    l.remove = RECT{l.browse.left - 8 - 76, l.browse.top, l.browse.left - 8, l.browse.bottom};
    const RECT image_inner = popup::card_body_for_hit(l.image_card);
    l.drop_zone = RECT{image_inner.left + 14, image_inner.top + 4, image_inner.right - 14,
                       image_inner.bottom - 4};
    return l;
}

void CrosshairPage::paint() {
    BufferedPaint buffered(hwnd_);
    HDC dc = buffered.dc();
    const RECT client = buffered.client();
    const Layout l = layout(client);
    const crosshair::Style style = static_cast<crosshair::Style>(std::clamp(config_.crosshair_style, 0, 2));
    const bool plus = style == crosshair::Style::Plus;
    const bool custom = style == crosshair::Style::Custom;
    const bool has_image = crosshair::has_image();

    if (!dx::init()) {
        static HBRUSH ground = CreateSolidBrush(theme::kWindow);
        FillRect(dc, &client, ground);
        return;
    }

    {
        dx::Canvas canvas(dc, client);
        if (!canvas) {
            return;
        }
        POINT cursor{};
        GetCursorPos(&cursor);
        ScreenToClient(hwnd_, &cursor);
        const auto hovered = [&](const RECT& r) { return point_in(r, cursor.x, cursor.y); };
        popup::shell(canvas, client, L"Crosshair", cursor, popup::embedded(hwnd_));

        const std::vector<int> counts(kCrosshairGroupRows.begin(), kCrosshairGroupRows.end());
        popup::draw_group_cards(canvas, l.list, counts, {L"CROSSHAIR", L"LOOK", L"SIZE"});

        // ---- Crosshair ------------------------------------------------------
        widgets::row_label(canvas, l.enabled_row, L"Show crosshair", L"only over Destiny");
        widgets::toggle(canvas, l.enabled_toggle, config_.crosshair_enabled, hovered(l.enabled_row));

        widgets::row_label(canvas, l.menus_row, L"Hide in menus", L"inventory, director, pause");
        widgets::toggle(canvas, l.menus_toggle, config_.crosshair_hide_in_menus, hovered(l.menus_row));

        widgets::row_label(canvas, l.bind_row, L"Toggle bind", capturing_bind_ ? L"Esc clears" : L"click to set");
        const int bind_cy = (l.bind_row.top + l.bind_row.bottom) / 2;
        const bool bound = !config_.keybinds.crosshair_toggle.empty();
        widgets::chip(canvas,
                      RECT{l.bind_row.right - 14 - 120, bind_cy - 12, l.bind_row.right - 14, bind_cy + 12},
                      capturing_bind_ ? (pending_bind_.empty() ? std::wstring(L"press combo…") : combo_name(pending_bind_))
                      : bound         ? combo_name(config_.keybinds.crosshair_toggle)
                                      : std::wstring(L"Not set"),
                      capturing_bind_);

        // ---- Look -----------------------------------------------------------
        widgets::row_label(canvas, l.style_row, L"Style");
        widgets::segmented(canvas, l.style_segment, {L"Dot", L"Plus", L"Custom"},
                           static_cast<int>(style),
                           widgets::segment_hit(l.style_segment, 3, cursor.x, cursor.y));

        const COLORREF color = crosshair_color(config_.crosshair_rgb);
        // On an image the colour only matters once it's recoloured or filled.
        const bool color_used = !custom || config_.crosshair_image_recolor || config_.crosshair_image_fill > 0;
        widgets::row_label(canvas, l.color_row, L"Color",
                           color_used ? hex_from_color(color) : std::wstring(L"image's own colors"));
        for (std::size_t i = 0; i < kCrosshairSwatches.size(); ++i) {
            const RECT swatch = l.swatches[i];
            const bool selected = kCrosshairSwatches[i] == config_.crosshair_rgb;
            if (selected || hovered(swatch)) {
                const RECT ring{swatch.left - 3, swatch.top - 3, swatch.right + 3, swatch.bottom + 3};
                canvas.stroke_ellipse(ring, selected ? theme::kText : theme::kText2, 1.4f);
            }
            canvas.fill_ellipse(swatch, crosshair_color(kCrosshairSwatches[i]), color_used ? 1.0f : 0.35f);
        }
        widgets::button(canvas, l.color_pick, L"Custom", widgets::ButtonKind::Normal, hovered(l.color_pick));

        // The third Look row is Outline for the drawn shapes and Recolor for
        // an image, which an outline doesn't apply to.
        if (custom) {
            widgets::row_label(canvas, l.outline_row, L"Recolor lines", L"draw the image in the color above");
            widgets::toggle(canvas, l.outline_toggle, config_.crosshair_image_recolor, hovered(l.outline_row));
        } else {
            widgets::row_label(canvas, l.outline_row, L"Outline", L"dark edge for bright scenes");
            widgets::toggle(canvas, l.outline_toggle, config_.crosshair_outline, hovered(l.outline_row));
        }

        // ---- Size -----------------------------------------------------------
        const auto slider_row = [&](const RECT& row, const RECT& track, const std::wstring& label,
                                    int value, int lo, int hi, const std::wstring& unit, bool disabled) {
            canvas.text(RECT{row.left + 14, row.top, track.left - 6, row.bottom}, label,
                        dx::TextStyle{dx::Face::Ui, theme::kSizeBody, disabled ? theme::kFaint : theme::kText});
            widgets::slider(canvas, track, static_cast<double>(value - lo) / std::max(1, hi - lo), disabled);
            canvas.text(RECT{track.right + 4, row.top, row.right - 14, row.bottom},
                        std::to_wstring(value) + unit,
                        dx::TextStyle{dx::Face::Mono, theme::kSizeCaption, disabled ? theme::kFaint : theme::kText2},
                        dx::HAlign::Right);
        };
        if (custom) {
            slider_row(l.size_row, l.size_slider, L"Scale", config_.crosshair_image_scale,
                       crosshair::kImageScaleMin, crosshair::kImageScaleMax, L"%", false);
        } else {
            slider_row(l.size_row, l.size_slider, L"Size", config_.crosshair_size, crosshair::kSizeMin,
                       crosshair::kSizeMax, L"px", false);
        }
        // Thickness has no meaning for an image; there the row is its fill.
        if (custom) {
            slider_row(l.thickness_row, l.thickness_slider, L"Fill", config_.crosshair_image_fill, 0, 100,
                       L"%", false);
        } else {
            slider_row(l.thickness_row, l.thickness_slider, L"Thickness", config_.crosshair_thickness,
                       crosshair::kThicknessMin, crosshair::kThicknessMax, L"px", !plus);
        }
        slider_row(l.gap_row, l.gap_slider, L"Gap", config_.crosshair_gap, crosshair::kGapMin,
                   crosshair::kGapMax, L"px", !plus);
        slider_row(l.opacity_row, l.opacity_slider, L"Opacity", config_.crosshair_opacity,
                   crosshair::kOpacityMin, crosshair::kOpacityMax, L"%", false);

        // ---- Preview --------------------------------------------------------
        popup::card(canvas, l.preview, L"PREVIEW");
        // Half dark, half bright, so both ends of what the game shows are covered.
        const int mid = (l.preview_stage.left + l.preview_stage.right) / 2;
        canvas.fill_round(l.preview_stage, RGB(0x1A, 0x1D, 0x21), theme::kRadiusButton);
        canvas.fill_rect(RECT{mid, l.preview_stage.top + 1, l.preview_stage.right - 8, l.preview_stage.bottom - 1},
                         RGB(0xC9, 0xCD, 0xD2));
        canvas.fill_round(RECT{l.preview_stage.right - 16, l.preview_stage.top, l.preview_stage.right,
                               l.preview_stage.bottom},
                          RGB(0xC9, 0xCD, 0xD2), theme::kRadiusButton);
        if (custom && !has_image) {
            canvas.text(RECT{l.preview_stage.left, l.preview_stage.bottom - 30, l.preview_stage.right,
                             l.preview_stage.bottom - 8},
                        L"No image yet", dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted},
                        dx::HAlign::Center);
        }
        canvas.text(RECT{l.preview.left + 14, l.preview.top + 12, l.preview.right - 14, l.preview.top + 26},
                    L"actual size", dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted},
                    dx::HAlign::Right);

        // ---- Custom image ---------------------------------------------------
        popup::card(canvas, l.image_card, L"CUSTOM IMAGE");
        widgets::button(canvas, l.browse, L"Browse", widgets::ButtonKind::Normal, hovered(l.browse));
        widgets::button(canvas, l.remove, L"Remove",
                        has_image ? widgets::ButtonKind::Normal : widgets::ButtonKind::Disabled,
                        has_image && hovered(l.remove));
        canvas.stroke_round(l.drop_zone, hovered(l.drop_zone) ? theme::accent() : theme::kFaint,
                            theme::kRadiusButton, 1.2f, hovered(l.drop_zone) ? 0.9f : 0.6f);
        const int zone_cy = (l.drop_zone.top + l.drop_zone.bottom) / 2;
        canvas.text(RECT{l.drop_zone.left, zone_cy - 20, l.drop_zone.right, zone_cy},
                    has_image ? L"crosshair.png loaded \x2014 drop another to replace"
                              : L"Drag and drop an image here",
                    dx::TextStyle{dx::Face::UiMedium, theme::kSizeBody, theme::kText2}, dx::HAlign::Center);
        canvas.text(RECT{l.drop_zone.left, zone_cy + 2, l.drop_zone.right, zone_cy + 20},
                    L"PNG with transparency works best \x00B7 JPG, WEBP, BMP, GIF also work",
                    dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted}, dx::HAlign::Center);

        if (feedback_until_ > std::chrono::steady_clock::now() && !feedback_.empty()) {
            popup::footer(canvas, client, feedback_, theme::accent());
        }
    }

    paint_preview(dc, l.preview_stage);
}

void CrosshairPage::paint_preview(HDC dc, const RECT& stage) const {
    // Same renderer the overlay uses, blended over the stage at 1:1.
    const crosshair::Settings look = crosshair_look(config_);
    const int stage_w = stage.right - stage.left;
    const int stage_h = stage.bottom - stage.top;
    int side = std::min({crosshair::extent(look) + 4, stage_w, stage_h});
    side -= side & 1;
    if (side <= 0) {
        return;
    }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = side;
    bi.bmiHeader.biHeight = -side;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap || !bits) {
        if (bitmap) {
            DeleteObject(bitmap);
        }
        return;
    }
    crosshair::render(look, bits, side, side);
    GdiFlush();

    HDC source = CreateCompatibleDC(dc);
    HGDIOBJ old = SelectObject(source, bitmap);
    const int left = (stage.left + stage.right) / 2 - side / 2;
    const int top = (stage.top + stage.bottom) / 2 - side / 2;
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    GdiAlphaBlend(dc, left, top, side, side, source, 0, 0, side, side, blend);
    SelectObject(source, old);
    DeleteDC(source);
    DeleteObject(bitmap);
}

void CrosshairPage::on_click(int x, int y) {
    RECT client{};
    GetClientRect(hwnd_, &client);
    const Layout l = layout(client);
    const bool custom = config_.crosshair_style == static_cast<int>(crosshair::Style::Custom);
    const bool plus = config_.crosshair_style == static_cast<int>(crosshair::Style::Plus);

    const auto start_drag = [&](Slider slider) {
        dragging_ = slider;
        SetCapture(hwnd_);
        drag_slider(x);
    };

    if (point_in(l.bind_row, x, y)) {
        capturing_bind_ = true;
        pending_bind_.clear();
        SetFocus(hwnd_);
        SetTimer(hwnd_, kComboCaptureTimerId, 40, nullptr);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (capturing_bind_) {
        // Clicking elsewhere keeps the bind as it was.
        capturing_bind_ = false;
        pending_bind_.clear();
        KillTimer(hwnd_, kComboCaptureTimerId);
    }
    if (point_in(l.enabled_row, x, y)) {
        config_.crosshair_enabled = !config_.crosshair_enabled;
        save();
        return;
    }
    if (point_in(l.menus_row, x, y)) {
        config_.crosshair_hide_in_menus = !config_.crosshair_hide_in_menus;
        save();
        return;
    }
    if (const int segment = widgets::segment_hit(l.style_segment, 3, x, y); segment >= 0) {
        config_.crosshair_style = segment;
        save();
        if (segment == static_cast<int>(crosshair::Style::Custom) && !crosshair::has_image()) {
            flash(L"Drop an image below to use Custom");
        }
        return;
    }
    for (std::size_t i = 0; i < kCrosshairSwatches.size(); ++i) {
        const RECT s = l.swatches[i];
        if (point_in(RECT{s.left - 3, s.top - 3, s.right + 3, s.bottom + 3}, x, y)) {
            set_color(kCrosshairSwatches[i]);
            return;
        }
    }
    if (point_in(l.color_pick, x, y)) {
        pick_color();
        return;
    }
    if (point_in(l.outline_row, x, y)) {
        if (custom) {
            config_.crosshair_image_recolor = !config_.crosshair_image_recolor;
        } else {
            config_.crosshair_outline = !config_.crosshair_outline;
        }
        save();
        return;
    }
    if (point_in(l.size_slider, x, y)) {
        start_drag(Slider::Size);
        return;
    }
    if (point_in(l.thickness_slider, x, y) && (plus || custom)) {
        start_drag(Slider::Thickness);
        return;
    }
    if (point_in(l.gap_slider, x, y) && plus) {
        start_drag(Slider::Gap);
        return;
    }
    if (point_in(l.opacity_slider, x, y)) {
        start_drag(Slider::Opacity);
        return;
    }
    if (point_in(l.browse, x, y) || point_in(l.drop_zone, x, y)) {
        browse_image();
        return;
    }
    if (point_in(l.remove, x, y) && crosshair::has_image()) {
        remove_image();
        return;
    }
}

void CrosshairPage::drag_slider(int x) {
    RECT client{};
    GetClientRect(hwnd_, &client);
    const Layout l = layout(client);
    const auto value_at = [&](const RECT& track, int lo, int hi) {
        return lo + static_cast<int>(std::lround(widgets::slider_value_at(track, x) * (hi - lo)));
    };
    const bool custom = config_.crosshair_style == static_cast<int>(crosshair::Style::Custom);

    switch (dragging_) {
        case Slider::Size:
            if (custom) {
                config_.crosshair_image_scale = std::clamp(
                    snap(value_at(l.size_slider, crosshair::kImageScaleMin, crosshair::kImageScaleMax), 5),
                    crosshair::kImageScaleMin, crosshair::kImageScaleMax);
            } else {
                config_.crosshair_size = value_at(l.size_slider, crosshair::kSizeMin, crosshair::kSizeMax);
            }
            break;
        case Slider::Thickness:
            if (custom) {
                config_.crosshair_image_fill = std::clamp(snap(value_at(l.thickness_slider, 0, 100), 5), 0, 100);
            } else {
                config_.crosshair_thickness =
                    value_at(l.thickness_slider, crosshair::kThicknessMin, crosshair::kThicknessMax);
            }
            break;
        case Slider::Gap:
            config_.crosshair_gap = value_at(l.gap_slider, crosshair::kGapMin, crosshair::kGapMax);
            break;
        case Slider::Opacity:
            config_.crosshair_opacity = std::clamp(
                snap(value_at(l.opacity_slider, crosshair::kOpacityMin, crosshair::kOpacityMax), 5),
                crosshair::kOpacityMin, crosshair::kOpacityMax);
            break;
        case Slider::None:
            return;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void CrosshairPage::pick_color() {
    static COLORREF custom_colors[16]{};
    CHOOSECOLORW chooser{};
    chooser.lStructSize = sizeof(chooser);
    chooser.hwndOwner = GetAncestor(hwnd_, GA_ROOT);
    chooser.lpCustColors = custom_colors;
    chooser.rgbResult = crosshair_color(config_.crosshair_rgb);
    chooser.Flags = CC_FULLOPEN | CC_RGBINIT;
    if (ChooseColorW(&chooser)) {
        set_color(crosshair_rgb(chooser.rgbResult));
    }
}

void CrosshairPage::set_color(std::uint32_t rgb) {
    config_.crosshair_rgb = rgb;
    // Picking a colour on an image that uses neither recolor nor fill would
    // otherwise do nothing visible, so turn recolor on.
    if (config_.crosshair_style == static_cast<int>(crosshair::Style::Custom) &&
        !config_.crosshair_image_recolor && config_.crosshair_image_fill == 0) {
        config_.crosshair_image_recolor = true;
    }
    save();
}

void CrosshairPage::browse_image() {
    wchar_t file[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetAncestor(hwnd_, GA_ROOT);
    ofn.lpstrFilter = L"Images\0*.png;*.jpg;*.jpeg;*.jpe;*.jfif;*.webp;*.bmp;*.gif;*.tif;*.tiff;*.ico\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        import_image(file);
    }
}

void CrosshairPage::import_image(const std::filesystem::path& path) {
    bool background_removed = false;
    if (!import_crosshair_file(path, background_removed)) {
        flash(L"That file couldn't be read as an image");
        return;
    }
    config_.crosshair_style = static_cast<int>(crosshair::Style::Custom);
    save();
    flash(background_removed ? L"Custom crosshair loaded \x2014 background removed"
                             : L"Custom crosshair loaded");
}

void CrosshairPage::remove_image() {
    std::error_code ec;
    crosshair::reset_image_cache();
    std::filesystem::remove(crosshair::image_path(), ec);
    crosshair::reset_image_cache();
    if (config_.crosshair_style == static_cast<int>(crosshair::Style::Custom)) {
        config_.crosshair_style = static_cast<int>(crosshair::Style::Plus);
    }
    save();
    flash(L"Custom image removed");
}

void CrosshairPage::save() {
    config_.save(config_path_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void CrosshairPage::flash(const std::wstring& text) {
    feedback_ = text;
    feedback_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    SetTimer(hwnd_, 1, 3100, nullptr);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void CrosshairPage::finish_bind_capture(const std::vector<core::KeyCode>& combo) {
    capturing_bind_ = false;
    pending_bind_.clear();
    KillTimer(hwnd_, kComboCaptureTimerId);
    config_.keybinds.crosshair_toggle = combo;
    // A loaded keybind profile tracks live edits, as on the Binds page.
    if (config_.active_keybind_profile >= 0 &&
        config_.active_keybind_profile < static_cast<int>(config_.keybind_profiles.size())) {
        config_.keybind_profiles[static_cast<std::size_t>(config_.active_keybind_profile)].binds = config_.keybinds;
    }
    suppress_combo_until_released(combo);
    save();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

// ---- Main window ------------------------------------------------------------

std::wstring bind_label(const std::vector<core::KeyCode>& keys) {
    return keys.empty() ? std::wstring{} : combo_name(keys);
}

MainWindow::MainWindow(interception::InterceptionManager& manager, OverlayWindow& overlay,
                       bungie::ClearTracker& clear_tracker, bungie::PresenceTracker& presence_tracker,
                       run::RunTimer& run_timer, run::FirstInputTimer& first_input, config::Config& config,
                       std::filesystem::path config_path)
    : manager_(manager),
      overlay_(overlay),
      clear_tracker_(clear_tracker),
      presence_tracker_(presence_tracker),
      run_timer_(run_timer),
      first_input_(first_input),
      config_(config),
      config_path_(std::move(config_path)) {}

bool MainWindow::create(HINSTANCE instance) {
    instance_ = instance;
    WNDCLASSW wc{};
    wc.lpfnWndProc = MainWindow::window_proc;
    wc.hInstance = instance_;
    wc.lpszClassName = L"BobLimtMain";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = load_app_icon(instance_, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
    RegisterClassW(&wc);

    // Centred on the primary work area.
    RECT work{0, 0, 1280, 720};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int width = layout::kWindowWidth;
    const int height = std::min<int>(layout::kWindowHeight, std::max<int>(560, work.bottom - work.top));
    const int x = work.left + std::max(0, static_cast<int>(work.right - work.left - width) / 2);
    const int y = work.top + std::max(0, static_cast<int>(work.bottom - work.top - height) / 2);

    hwnd_ = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"BobLimt", WS_POPUP | WS_CLIPCHILDREN,
                            x, y, width, height, nullptr, nullptr, instance_, this);
    if (!hwnd_) {
        return false;
    }

    if (auto* big_icon = load_app_icon(instance_, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON))) {
        SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big_icon));
    }
    if (auto* small_icon = load_app_icon(instance_, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON))) {
        SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(small_icon));
    }

    // CreateRoundRectRgn takes the corner ellipse size: 2x the drawn radius.
    apply_rounded_window_region(hwnd_, static_cast<int>(theme::kRadiusWindow * 2));
    install_keyboard_hook();
    applied_runtime_config_sig_ = config_.serialize();
    packet_log::set_enabled(config_.packet_log_enabled);
    g_hotkey_wake_window.store(hwnd_, std::memory_order_release);
    pad::input().set_wake(hwnd_, kHotkeyWakeMsg);
    if (config_.controller_binds_enabled) {
        pad::input().start();
    }
    ShowWindow(hwnd_, SW_SHOW);
    SetTimer(hwnd_, kMainHotkeyTimerId, 50, nullptr);
    // Not fatal if it fails: everything else works, the crosshair never shows.
    crosshair_.create(instance_);
    if (!config_.interception_active) {
        manager_.disable_all_ports();
    }
    return true;
}

HWND MainWindow::hwnd() const {
    return hwnd_;
}

LRESULT CALLBACK MainWindow::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = reinterpret_cast<MainWindow*>(create->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }
    return self ? self->handle_message(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT MainWindow::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_NCHITTEST: {
        POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        ScreenToClient(hwnd_, &point);
        RECT client{};
        GetClientRect(hwnd_, &client);
        return is_drag_area(client, point.x, point.y) ? HTCAPTION : HTCLIENT;
    }
    case WM_PAINT:
        paint();
        return 0;
    case WM_LBUTTONDOWN:
        tip_.dismiss();
        SetFocus(hwnd_);
        on_click_shell(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
    case WM_MOUSEMOVE: {
        const POINT next{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const int target = hover_target(next.x, next.y);
        hover_point_ = next;
        if (target != hover_target_) {
            hover_target_ = target;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        tip_.track(hwnd_, hint_at(next.x, next.y));
        if (!tracking_mouse_) {
            TRACKMOUSEEVENT event{sizeof(event), TME_LEAVE, hwnd_, 0};
            TrackMouseEvent(&event);
            tracking_mouse_ = true;
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        hover_point_ = {-1000, -1000};
        hover_target_ = -1;
        tracking_mouse_ = false;
        tip_.reset();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_MOUSEWHEEL: {
        // The pages are child windows, and Windows delivers the wheel to
        // whoever holds focus, which is the shell until the user clicks inside
        // a page. Hand it to the page under the cursor so its lists scroll.
        const POINT screen{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        if (active_view_ != layout::kViewHome) {
            HWND child = view_hwnd(active_view_);
            RECT bounds{};
            if (child != nullptr && IsWindowVisible(child) && GetWindowRect(child, &bounds) &&
                PtInRect(&bounds, screen)) {
                return SendMessageW(child, WM_MOUSEWHEEL, wparam, lparam);
            }
        }
        return 0;
    }
    case bungie::kPresenceUpdatedMessage:
        if (IsWindowVisible(hwnd_) && active_view_ == layout::kViewHome) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_TIMER:
        if (wparam == widgets::anim::kTimerId) {
            widgets::anim::tick(hwnd_);
            return 0;
        }
        if (wparam == kFirstInputArmTimerId) {
            // Fast poll while the first-input timer is armed, so the start
            // lands within a few ms of the press rather than one 50ms tick.
            tick_first_input();
            return 0;
        }
        on_tick();
        return 0;
    case WM_SYSCOMMAND:
        if ((wparam & 0xFFF0) == SC_MINIMIZE) {
            minimize_to_tray();
            return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    case WM_SIZE:
        if (wparam == SIZE_MINIMIZED) {
            minimize_to_tray();
            return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    case kMainOpenViewMsg:
        open_view(static_cast<int>(wparam));
        return 0;
    case kHotkeyWakeMsg:
        // A key or controller button changed: run the binds now rather than
        // up to 50ms later on the timer.
        g_hotkey_wake_pending.store(false, std::memory_order_release);
        handle_hotkeys();
        return 0;
    case kTrayMessage:
        if (lparam == WM_LBUTTONUP || lparam == WM_LBUTTONDBLCLK) {
            restore_from_tray();
        }
        return 0;
    case WM_DESTROY:
        g_hotkey_wake_window.store(nullptr, std::memory_order_release);
        pad::input().set_wake(nullptr, 0);
        KillTimer(hwnd_, kMainHotkeyTimerId);
        KillTimer(hwnd_, kFirstInputArmTimerId);
        crosshair_.destroy();
        config_.save(config_path_);
        uninstall_keyboard_hook();
        pad::input().stop();
        remove_tray_icon();
        widgets::anim::forget(this);
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }
}

void MainWindow::paint() {
    BufferedPaint buffered(hwnd_);
    HDC dc = buffered.dc();
    const RECT client = buffered.client();
    if (!dx::init()) {
        // Direct2D ships with every supported Windows; without it there is
        // nothing to draw with, so say so plainly.
        HBRUSH brush = CreateSolidBrush(theme::kWindow);
        FillRect(dc, &client, brush);
        DeleteObject(brush);
        RECT text_rect = client;
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, theme::kText);
        DrawTextW(dc, L"Direct2D is unavailable on this PC.", -1, &text_rect,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    dx::Canvas canvas(dc, client);
    if (!canvas) {
        return;
    }
    paint_shell(canvas, client);
}

void MainWindow::on_tick() {
    // Config is the source of truth for whether the timers run; push it
    // before the binds so a switched-off timer ignores them.
    run_timer_.set_enabled(config_.run_timer_enabled);
    first_input_.set_enabled(config_.first_input_timer_enabled);
    handle_hotkeys();
    overlay_.maintain_visibility();
    // The timers tick from here rather than the overlay so they keep working
    // with the overlay switched off or hidden.
    run_timer_.tick();
    tick_first_input();
    // Config is the crosshair's source of truth too: the page and the bind
    // only edit config, and this pushes it in.
    crosshair_.set_settings(crosshair_look(config_));
    {
        // Crosshair shows over any game, not just Destiny: exclude only
        // BobLimt's own windows so it doesn't appear over its own UI.
        bool crosshair_active = config_.crosshair_enabled;
        if (crosshair_active) {
            HWND fg = GetForegroundWindow();
            if (fg) {
                DWORD fg_pid = 0;
                GetWindowThreadProcessId(fg, &fg_pid);
                crosshair_active = fg_pid != GetCurrentProcessId();
            }
            else {
                crosshair_active = false;
            }
        }
        crosshair_.tick(crosshair_active &&
            !(config_.crosshair_hide_in_menus && crosshair::cursor_visible()));
    }
    ++main_tick_;

    // The dashboard shows live module state and timers: 5 repaints a second
    // while you're looking at it, once a second while you're in the game (a
    // bind still repaints it at once, from handle_hotkeys).
    if (IsWindowVisible(hwnd_)) {
        const unsigned period = active_view_ == layout::kViewHome && !destiny_is_foreground() ? 4u : 20u;
        if (main_tick_ % period == 0) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
    if (main_tick_ % 20 == 0) {
        apply_runtime_config_if_changed();
        presence_tracker_.settings_changed();
        // The controller reader only runs while something needs it.
        const bool want_pad = config_.controller_binds_enabled ||
                              (keybinds_window_ != nullptr && keybinds_window_->hwnd() != nullptr &&
                               active_view_ == layout::kViewBinds);
        if (want_pad) {
            pad::input().start();
        } else {
            pad::input().stop();
        }
    }
}

void MainWindow::apply_runtime_config_if_changed() {
    std::string signature = config_.serialize();
    if (signature == applied_runtime_config_sig_) {
        return;
    }
    applied_runtime_config_sig_ = std::move(signature);

    auto overlay_settings = from_config(config_.overlay_ui);
    overlay_settings.show_raid_clears = config_.show_raid_clears;
    overlay_settings.show_dungeon_clears = config_.show_dungeon_clears;
    overlay_settings.raid_clears_position = {config_.raid_clears_x, config_.raid_clears_y};
    overlay_.set_settings(overlay_settings);
    clear_tracker_.settings_changed();
    presence_tracker_.settings_changed();
    packet_log::set_enabled(config_.packet_log_enabled);

    // Behaviour settings only. Whether a module is ticked is live state owned
    // by the binds; this runs after any saved setting changes, so touching
    // on/off here would untick ports mid-game.
    if (auto* pve = manager_.pve()) {
        pve->set_buffer(config_.pve.buffer);
        pve->set_auto_resync(config_.pve.auto_resync);
    }
    if (auto* pvp = manager_.pvp()) {
        pvp->set_buffer(config_.pvp.buffer);
        pvp->set_auto_resync(config_.pvp.auto_resync);
    }
    if (auto* module = dynamic_cast<modules::InstanceModule*>(manager_.module("30k"))) {
        module->set_buffer(config_.instance.buffer);
    }
    if (!config_.interception_active) {
        manager_.disable_all_ports();
    }
    overlay_.refresh_now();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::set_limiter_active(bool active) {
    config_.interception_active = active;
    if (!active) {
        manager_.disable_all_ports();
    }
    config_.save(config_path_);
    applied_runtime_config_sig_ = config_.serialize();
    overlay_.refresh_now();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

modules::PacketModuleBase* MainWindow::action_module(binds::Action action) const {
    using binds::Action;
    switch (action) {
        case Action::PveInbound:
        case Action::PveOutbound:
        case Action::PveSlowInbound:
        case Action::PveSlowOutbound:
            return manager_.pve();
        case Action::PvpInbound:
        case Action::PvpOutbound:
            return manager_.pvp();
        case Action::Reinject: return manager_.module("Reinject");
        case Action::ApiBlock: return manager_.module("API Block");
        case Action::ApiReset: return manager_.module("Weasel");
        case Action::Instance30k: return manager_.module("30k");
        case Action::InstanceSlow: return manager_.module("30k Slow");
        case Action::InstanceSuper: return manager_.module("Super 30k");
        case Action::Reconnect: return manager_.module("Reconnect");
        case Action::LoadManipulation: return manager_.module("Load Manipulation");
        case Action::WitnessButtons: return manager_.module("WitnessButtons");
        case Action::Shot7500: return manager_.module("Shot7500");
        case Action::GamePause: return manager_.module("GamePauser");
        case Action::FpsCap: return manager_.module("FpsCap");
        default: return nullptr;
    }
}

bool MainWindow::action_active(binds::Action action) const {
    using binds::Action;
    switch (action) {
        case Action::PveInbound: return manager_.pve() && manager_.pve()->inbound();
        case Action::PveOutbound: return manager_.pve() && manager_.pve()->outbound();
        case Action::PveSlowInbound: return manager_.pve() && manager_.pve()->slow_inbound();
        case Action::PveSlowOutbound: return manager_.pve() && manager_.pve()->slow_outbound();
        case Action::PvpInbound: return manager_.pvp() && manager_.pvp()->inbound();
        case Action::PvpOutbound: return manager_.pvp() && manager_.pvp()->outbound();
        default: {
            const auto* module = action_module(action);
            return module != nullptr && module->activated();
        }
    }
}

bool MainWindow::run_action(binds::Action action) {
    using binds::Action;
    const auto& entry = binds::info(action);
    // The master switch locks every port action and Game Pause (the timers
    // and the crosshair stay usable).
    if (entry.port && !config_.interception_active) {
        return false;
    }
    switch (action) {
        case Action::PveInbound:
            if (auto* pve = manager_.pve()) {
                pve->toggle_inbound(!pve->inbound());
                return true;
            }
            return false;
        case Action::PveOutbound:
            if (auto* pve = manager_.pve()) {
                pve->toggle_outbound(!pve->outbound());
                return true;
            }
            return false;
        case Action::PveSlowInbound:
            if (auto* pve = manager_.pve()) {
                pve->toggle_slow_inbound(!pve->slow_inbound());
                return true;
            }
            return false;
        case Action::PveSlowOutbound:
            if (auto* pve = manager_.pve()) {
                pve->toggle_slow_outbound(!pve->slow_outbound());
                return true;
            }
            return false;
        case Action::PvpInbound:
            if (auto* pvp = manager_.pvp()) {
                pvp->toggle_inbound(!pvp->inbound());
                return true;
            }
            return false;
        case Action::PvpOutbound:
            if (auto* pvp = manager_.pvp()) {
                pvp->toggle_outbound(!pvp->outbound());
                return true;
            }
            return false;
        case Action::TimerArm:
            if (!first_input_.enabled()) {
                return false;
            }
            first_input_.toggle_arm();
            tick_first_input();
            return true;
        case Action::TimerPause:
            if (!first_input_.enabled()) {
                return false;
            }
            first_input_.toggle_pause();
            return true;
        case Action::TimerReset:
            if (!first_input_.enabled()) {
                return false;
            }
            first_input_.reset();
            return true;
        case Action::CrosshairToggle:
            config_.crosshair_enabled = !config_.crosshair_enabled;
            config_.save(config_path_);
            if (crosshair_page_ && crosshair_page_->hwnd()) {
                InvalidateRect(crosshair_page_->hwnd(), nullptr, FALSE);
            }
            return false;
        default:
            if (auto* module = action_module(action)) {
                module->toggle();
                return true;
            }
            return false;
    }
}

void MainWindow::tick_first_input() {
    const bool was_armed = first_input_.armed();
    first_input_.tick(any_user_input_down(), destiny_is_foreground());
    const bool armed = first_input_.armed();

    if (armed != first_input_fast_poll_ && hwnd_) {
        if (armed) {
            SetTimer(hwnd_, kFirstInputArmTimerId, kFirstInputArmPollMs, nullptr);
        } else {
            KillTimer(hwnd_, kFirstInputArmTimerId);
        }
        first_input_fast_poll_ = armed;
    }
    if (was_armed && !armed) {
        // Armed -> Running: show the clock now, not on the next overlay tick.
        overlay_.refresh_now();
    }
}

bool MainWindow::passes_double_press(int index) {
    if (index < 0 || index >= binds::kActionCount ||
        !config_.is_double_press(config::keybind_name(binds::info(index).key))) {
        return true;
    }
    using Clock = std::chrono::steady_clock;
    auto& first = first_press_[static_cast<std::size_t>(index)];
    const auto now = Clock::now();
    if (first != Clock::time_point{} && now - first <= std::chrono::milliseconds(config_.double_press_ms)) {
        first = {};  // second press in time: run it, and the next pair starts over
        return true;
    }
    first = now;  // first press (or too slow): wait for the second
    return false;
}

bool MainWindow::trigger_combo(const std::vector<core::KeyCode>& keys, int slot) {
    if (slot < 0 || slot >= static_cast<int>(hotkey_down_.size())) {
        return false;
    }

    if (keys.empty()) {
        hotkey_down_[static_cast<std::size_t>(slot)] = false;
        return false;
    }

    if (combo_suppressed(keys)) {
        hotkey_down_[static_cast<std::size_t>(slot)] = true;
        return false;
    }

    const bool down = combo_down(keys);
    const bool fired = down && !hotkey_down_[static_cast<std::size_t>(slot)];
    hotkey_down_[static_cast<std::size_t>(slot)] = down;
    return fired;
}

void MainWindow::handle_hotkeys() {
    struct PulseClear {
        ~PulseClear() { clear_keyboard_pulses(); }
    } pulse_clear;

    bool changed = false;
    auto* load = manager_.module("Load Manipulation");
    auto update_auto_load_manipulation = [&] {
        // Consume the newest generation unconditionally, even while auto is
        // off or a hold is running, so enabling auto mid-session (or a bump we
        // chose to skip) can never fire retroactively on a later tick.
        auto* provider = manager_.tcp_30000();
        const auto generation = provider ? provider->instance_generation() : 0;
        const bool new_load = generation != auto_load_manipulation_generation_;
        auto_load_manipulation_generation_ = generation;

        if (!new_load || !load || !config_.load_manipulation_auto || !config_.interception_active) {
            return;
        }
        if (load->activated()) {
            return;
        }
        // One hold per load: a generation bump right after a hold ended is
        // teardown noise from the same load, not the next one.
        const auto deactivated_at = load->deactivated_at();
        if (deactivated_at != core::TimePoint{} &&
            core::Clock::now() - deactivated_at < std::chrono::seconds(20)) {
            return;
        }
        load->force_enable();
        changed = true;
    };
    auto update_load_timeout = [&] {
        if (!load) {
            return;
        }
        const auto duration = std::chrono::milliseconds(std::max(0, config_.load_manipulation_duration_ms));
        if (load->activated() && load->active_duration() >= duration) {
            load->force_disable();
            changed = true;
        }
    };
    // Per-module auto-disable timers (0 = off): untick once the module has
    // been on this long.
    auto update_auto_disable = [&] {
        const std::pair<const char*, int> timers[] = {
            {"API Block", config_.api_auto_disable_ms},
            {"30k", config_.instance_auto_disable_ms},
            {"30k Slow", config_.instance_slow_auto_disable_ms},
            {"Super 30k", config_.instance_super_auto_disable_ms},
        };
        for (const auto& [name, limit_ms] : timers) {
            if (limit_ms <= 0) {
                continue;
            }
            auto* module = manager_.module(name);
            if (module && module->activated() && module->active_duration() >= std::chrono::milliseconds(limit_ms)) {
                module->force_disable();
                changed = true;
            }
        }
    };

    update_auto_load_manipulation();

    // The ship skip runs its swap on a background thread, so it works from a
    // copy of the profiles; refresh that copy here, on the thread that edits
    // them, when they have been saved since.
    if (auto* swap = dynamic_cast<modules::SwapModule*>(manager_.module("Swap"))) {
        swap->sync_profiles();
    }

    // Slot order: every bind action, then the swap profiles. Both passes
    // below walk it in the same order.
    const bool sample_only = config_.app.alt_tab_suppress_keybinds && !destiny_is_foreground();
    int slot = 0;
    if (sample_only) {
        // Binds are off while Destiny is unfocused: only track key state, so
        // a combo still held when Destiny comes back doesn't fire.
        auto sample = [&](const std::vector<core::KeyCode>& keys) {
            if (slot < static_cast<int>(hotkey_down_.size())) {
                hotkey_down_[static_cast<std::size_t>(slot++)] = combo_down(keys);
            }
        };
        for (int i = 0; i < binds::kActionCount; ++i) {
            sample(config_.keybinds.*(binds::info(i).key));
        }
        for (const auto& profile : config_.swap_profiles) {
            sample(profile.keybind);
        }
    } else {
        for (int i = 0; i < binds::kActionCount; ++i) {
            const auto& entry = binds::info(i);
            if (trigger_combo(config_.keybinds.*(entry.key), slot++) && passes_double_press(i)) {
                changed = run_action(entry.action) || changed;
            }
        }

        auto* swap = dynamic_cast<modules::SwapModule*>(manager_.module("Swap"));
        for (std::size_t i = 0; i < config_.swap_profiles.size(); ++i) {
            if (trigger_combo(config_.swap_profiles[i].keybind, slot++) && swap) {
                swap->execute_swap(i);
                changed = true;
            }
        }
    }

    handle_controller_binds(changed);

    update_auto_disable();
    update_load_timeout();

    if (changed) {
        overlay_.refresh_now();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::handle_controller_binds(bool& changed) {
    auto& pad = pad::input();
    // Presses are detected on the reader thread, so nothing here depends on
    // having seen the release in between: a quick second tap fires again, and
    // a tap shorter than this tick still counts. Always taken, also while
    // binds are off, so nothing fires late.
    const std::uint32_t presses = pad.take_presses();
    const std::uint32_t state = pad.held() | presses;
    const bool recording = keybinds_window_ != nullptr && keybinds_window_->hwnd() != nullptr &&
                           keybinds_window_->capturing_pad();
    const bool live = config_.controller_binds_enabled && !recording &&
                      (!config_.app.alt_tab_suppress_keybinds || destiny_is_foreground());

    if (!live || presses == 0) {
        return;
    }

    // A bind triggers when every button of it is down and one of them was
    // just pressed. When one press completes several binds (A, and LB + A),
    // only the one with the most buttons fires, so a combo never also
    // triggers its parts. Binds merely still held don't take part, so holding
    // a combo doesn't block other binds.
    std::array<bool, binds::kActionCount> triggered{};
    int widest = 0;
    for (int i = 0; i < binds::kActionCount; ++i) {
        const std::uint32_t mask = config_.pad_binds.*(binds::info(i).pad);
        const bool hit = mask != 0 && (state & mask) == mask && (presses & mask) != 0;
        triggered[static_cast<std::size_t>(i)] = hit;
        if (hit) {
            widest = std::max(widest, pad::button_count(mask));
        }
    }
    for (int i = 0; i < binds::kActionCount; ++i) {
        const auto& entry = binds::info(i);
        if (triggered[static_cast<std::size_t>(i)] &&
            pad::button_count(config_.pad_binds.*(entry.pad)) == widest && passes_double_press(i)) {
            changed = run_action(entry.action) || changed;
        }
    }
}

void MainWindow::minimize_to_tray() {
    if (!tray_icon_added_) {
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = hwnd_;
        data.uID = kTrayIconId;
        data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        data.uCallbackMessage = kTrayMessage;
        data.hIcon = load_app_icon(instance_, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON));
        if (!data.hIcon) {
            data.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        }
        wcscpy_s(data.szTip, L"BobLimt");
        if (Shell_NotifyIconW(NIM_ADD, &data)) {
            tray_icon_added_ = true;
        }
    }
    ShowWindow(hwnd_, SW_HIDE);
}

void MainWindow::restore_from_tray() {
    ShowWindow(hwnd_, SW_SHOW);
    ShowWindow(hwnd_, SW_RESTORE);
    SetForegroundWindow(hwnd_);
    remove_tray_icon();
}

void MainWindow::remove_tray_icon() {
    if (!tray_icon_added_) {
        return;
    }
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd_;
    data.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &data);
    tray_icon_added_ = false;
}

void MainWindow::launch_destiny() const {
    const auto exe_dir = executable_directory();
    const auto script = exe_dir / L"steamfix.bat";
    if (std::filesystem::exists(script)) {
        // Runs the bundled fix script (Steam overlay-hook block + launch). The
        // app already runs elevated, so the script inherits that.
        ShellExecuteW(hwnd_, L"open", script.c_str(), nullptr, exe_dir.c_str(), SW_SHOWNORMAL);
        return;
    }
    ShellExecuteW(hwnd_, L"open", L"steam://rungameid/1085660", nullptr, nullptr, SW_SHOWNORMAL);
}

void MainWindow::toggle_overlay_visible() {
    overlay_visible_ = !overlay_visible_;
    overlay_.set_enabled(overlay_visible_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

HWND MainWindow::view_hwnd(int view) const {
    switch (view) {
        case layout::kViewModules: return modules_page_ ? modules_page_->hwnd() : nullptr;
        case layout::kViewBinds: return keybinds_window_ ? keybinds_window_->hwnd() : nullptr;
        case layout::kViewSwaps: return swaps_window_ ? swaps_window_->hwnd() : nullptr;
        case layout::kViewOverlay: return overlay_page_ ? overlay_page_->hwnd() : nullptr;
        case layout::kViewCrosshair: return crosshair_page_ ? crosshair_page_->hwnd() : nullptr;
        case layout::kViewSettings: return general_page_ ? general_page_->hwnd() : nullptr;
        case layout::kViewScripts: return ahk_window_ ? ahk_window_->hwnd() : nullptr;
        default: return nullptr;  // the dashboard is painted by this window
    }
}

void MainWindow::ensure_view(int view) {
    if (view_hwnd(view) != nullptr) {
        return;
    }
    switch (view) {
        case layout::kViewModules:
            delete modules_page_;
            modules_page_ = new ModulesPage(manager_, config_, config_path_);
            modules_page_->create(instance_, hwnd_);
            break;
        case layout::kViewBinds:
            delete keybinds_window_;
            keybinds_window_ = new KeybindsWindow(config_, config_path_);
            keybinds_window_->create(instance_, hwnd_);
            break;
        case layout::kViewSwaps:
            swaps_window_ = new SwapsWindow(config_, config_path_);
            swaps_window_->create(instance_, hwnd_);
            break;
        case layout::kViewOverlay:
            delete overlay_page_;
            overlay_page_ = new OverlayPage(overlay_, config_, config_path_);
            overlay_page_->create(instance_, hwnd_);
            break;
        case layout::kViewCrosshair:
            crosshair_page_ = new CrosshairPage(config_, config_path_);
            crosshair_page_->create(instance_, hwnd_);
            break;
        case layout::kViewSettings:
            delete general_page_;
            general_page_ = new GeneralPage(overlay_, clear_tracker_, config_, config_path_);
            general_page_->create(instance_, hwnd_);
            break;
        case layout::kViewScripts:
            ahk_window_ = new AhkManagerWindow();
            ahk_window_->create(instance_, hwnd_);
            break;
        default:
            break;
    }
}

void MainWindow::open_view(int view) {
    if (view < 0 || view >= layout::kViewCount) {
        return;
    }
    active_view_ = view;
    ensure_view(view);
    if (view == layout::kViewBinds) {
        pad::input().start();  // the Binds page shows controller status
    }
    HWND shown = layout_active_view();
    if (shown != nullptr) {
        InvalidateRect(shown, nullptr, FALSE);
    } else {
        SetFocus(hwnd_);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

HWND MainWindow::layout_active_view() {
    RECT client{};
    GetClientRect(hwnd_, &client);
    const RECT area = layout::view_area(client);

    HWND active = nullptr;
    for (int view = 1; view < layout::kViewCount; ++view) {
        HWND child = view_hwnd(view);
        if (child == nullptr) {
            continue;
        }
        if (view != active_view_) {
            ShowWindow(child, SW_HIDE);
            continue;
        }
        SetWindowPos(child, HWND_TOP, area.left, area.top, area.right - area.left, area.bottom - area.top,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        active = child;
    }
    // A page whose window failed to open drops back to the dashboard.
    if (active_view_ != layout::kViewHome && active == nullptr) {
        active_view_ = layout::kViewHome;
    }
    return active;
}

} // namespace vermillion::ui
