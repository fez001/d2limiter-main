// The crosshair's own layered window. Drawing goes through GDI+ straight into
// a premultiplied DIB, then one UpdateLayeredWindow call moves and blits it,
// the same shape as KeyDisplayWindow::present().

#include "ui/Crosshair.h"

#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace vermillion::ui::crosshair {
namespace {

constexpr wchar_t kClassName[] = L"BobLimtCrosshair";
// Longest side a custom image is drawn at, so a huge PNG can't cover the screen.
constexpr int kImageMaxSide = 512;
// Transparent margin around the shape inside the window.
constexpr int kMargin = 2;

void ensure_gdiplus() {
    static ULONG_PTR token = 0;
    if (token == 0) {
        Gdiplus::GdiplusStartupInput input;
        Gdiplus::GdiplusStartup(&token, &input, nullptr);
    }
}

std::unique_ptr<Gdiplus::Bitmap>& image_cache() {
    static std::unique_ptr<Gdiplus::Bitmap> cache;
    return cache;
}

bool& image_loaded() {
    static bool loaded = false;
    return loaded;
}

Gdiplus::Bitmap* image() {
    if (image_loaded()) {
        return image_cache().get();
    }
    image_loaded() = true;
    std::error_code ec;
    const auto path = image_path();
    if (!std::filesystem::exists(path, ec)) {
        return nullptr;
    }
    ensure_gdiplus();
    Gdiplus::Bitmap source(path.c_str());
    if (source.GetLastStatus() != Gdiplus::Ok || source.GetWidth() == 0 || source.GetHeight() == 0) {
        return nullptr;
    }
    std::unique_ptr<Gdiplus::Bitmap> clone(source.Clone(
        0, 0, static_cast<INT>(source.GetWidth()), static_cast<INT>(source.GetHeight()),
        PixelFormat32bppPARGB));
    if (clone && clone->GetLastStatus() == Gdiplus::Ok) {
        image_cache() = std::move(clone);
    }
    return image_cache().get();
}

std::unique_ptr<Gdiplus::Bitmap>& fill_cache() {
    static std::unique_ptr<Gdiplus::Bitmap> cache;
    return cache;
}

bool& fill_loaded() {
    static bool loaded = false;
    return loaded;
}

// Gaps up to twice this wide in a hand-drawn outline are bridged, so a
// sketchy circle still has an inside to fill.
constexpr int kGapClose = 3;

// Square max filter, done as a horizontal then a vertical pass.
std::vector<std::uint8_t> dilate(const std::vector<std::uint8_t>& in, int width, int height, int r) {
    std::vector<std::uint8_t> across(in.size(), 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t row = static_cast<std::size_t>(y) * width;
            for (int dx = std::max(0, x - r); dx <= std::min(width - 1, x + r); ++dx) {
                if (in[row + dx]) {
                    across[row + x] = 1;
                    break;
                }
            }
        }
    }
    std::vector<std::uint8_t> out(in.size(), 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            for (int dy = std::max(0, y - r); dy <= std::min(height - 1, y + r); ++dy) {
                if (across[static_cast<std::size_t>(dy) * width + x]) {
                    out[static_cast<std::size_t>(y) * width + x] = 1;
                    break;
                }
            }
        }
    }
    return out;
}

// The enclosed inside of the custom image as a white mask: everything the
// outside can't reach once small gaps in the lines are closed. Null when the
// image encloses nothing.
Gdiplus::Bitmap* fill_mask() {
    if (fill_loaded()) {
        return fill_cache().get();
    }
    fill_loaded() = true;
    Gdiplus::Bitmap* bitmap = image();
    if (!bitmap) {
        return nullptr;
    }
    const int width = static_cast<int>(bitmap->GetWidth());
    const int height = static_cast<int>(bitmap->GetHeight());
    const std::size_t count = static_cast<std::size_t>(width) * height;

    std::vector<std::uint8_t> solid(count, 0);
    {
        Gdiplus::Rect rect(0, 0, width, height);
        Gdiplus::BitmapData data{};
        if (bitmap->LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok) {
            return nullptr;
        }
        const auto* base = static_cast<const std::uint8_t*>(data.Scan0);
        for (int y = 0; y < height; ++y) {
            const auto* row = reinterpret_cast<const std::uint32_t*>(base + static_cast<std::ptrdiff_t>(y) * data.Stride);
            for (int x = 0; x < width; ++x) {
                solid[static_cast<std::size_t>(y) * width + x] = (row[x] >> 24) >= 96 ? 1 : 0;
            }
        }
        bitmap->UnlockBits(&data);
    }

    // Flood the outside through everything that isn't (thickened) line, then
    // grow it back by the same amount so the fill meets the lines exactly.
    const std::vector<std::uint8_t> barrier = dilate(solid, width, height, kGapClose);
    std::vector<std::uint8_t> outside(count, 0);
    std::vector<int> stack;
    const auto visit = [&](int x, int y) {
        const std::size_t i = static_cast<std::size_t>(y) * width + x;
        if (!outside[i] && !barrier[i]) {
            outside[i] = 1;
            stack.push_back(static_cast<int>(i));
        }
    };
    for (int x = 0; x < width; ++x) {
        visit(x, 0);
        visit(x, height - 1);
    }
    for (int y = 0; y < height; ++y) {
        visit(0, y);
        visit(width - 1, y);
    }
    while (!stack.empty()) {
        const int i = stack.back();
        stack.pop_back();
        const int x = i % width;
        const int y = i / width;
        if (x > 0) visit(x - 1, y);
        if (x + 1 < width) visit(x + 1, y);
        if (y > 0) visit(x, y - 1);
        if (y + 1 < height) visit(x, y + 1);
    }
    const std::vector<std::uint8_t> reach = dilate(outside, width, height, kGapClose);

    auto mask = std::make_unique<Gdiplus::Bitmap>(width, height, PixelFormat32bppARGB);
    Gdiplus::Rect rect(0, 0, width, height);
    Gdiplus::BitmapData data{};
    if (!mask || mask->LockBits(&rect, Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &data) != Gdiplus::Ok) {
        return nullptr;
    }
    bool any = false;
    auto* base = static_cast<std::uint8_t*>(data.Scan0);
    for (int y = 0; y < height; ++y) {
        auto* row = reinterpret_cast<std::uint32_t*>(base + static_cast<std::ptrdiff_t>(y) * data.Stride);
        for (int x = 0; x < width; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * width + x;
            const bool inside = !reach[i] && !solid[i];
            row[x] = inside ? 0xFFFFFFFFu : 0u;
            any = any || inside;
        }
    }
    mask->UnlockBits(&data);
    if (any) {
        fill_cache() = std::move(mask);
    }
    return fill_cache().get();
}

// Draws `bitmap` with every pixel's colour replaced by `color` and its alpha
// scaled by `alpha`; the shape and soft edges are kept.
void draw_tinted(Gdiplus::Graphics& g, Gdiplus::Bitmap* bitmap, const Gdiplus::Rect& dest, COLORREF color,
                 float alpha) {
    Gdiplus::ColorMatrix matrix{};
    matrix.m[3][3] = alpha;
    matrix.m[4][0] = GetRValue(color) / 255.0f;
    matrix.m[4][1] = GetGValue(color) / 255.0f;
    matrix.m[4][2] = GetBValue(color) / 255.0f;
    matrix.m[4][4] = 1.0f;
    Gdiplus::ImageAttributes attributes;
    attributes.SetColorMatrix(&matrix);
    g.DrawImage(bitmap, dest, 0, 0, static_cast<INT>(bitmap->GetWidth()), static_cast<INT>(bitmap->GetHeight()),
                Gdiplus::UnitPixel, &attributes);
}

// Drawn size of the custom image at the current scale, capped to kImageMaxSide.
SIZE image_size(const Settings& settings) {
    Gdiplus::Bitmap* bitmap = image();
    if (!bitmap) {
        return SIZE{0, 0};
    }
    const double scale = std::clamp(settings.image_scale, kImageScaleMin, kImageScaleMax) / 100.0;
    double w = bitmap->GetWidth() * scale;
    double h = bitmap->GetHeight() * scale;
    const double longest = std::max(w, h);
    if (longest > kImageMaxSide) {
        w *= kImageMaxSide / longest;
        h *= kImageMaxSide / longest;
    }
    return SIZE{std::max(1L, static_cast<LONG>(std::lround(w))),
                std::max(1L, static_cast<LONG>(std::lround(h)))};
}

Settings clamped(Settings s) {
    s.size = std::clamp(s.size, kSizeMin, kSizeMax);
    s.thickness = std::clamp(s.thickness, kThicknessMin, kThicknessMax);
    s.gap = std::clamp(s.gap, kGapMin, kGapMax);
    s.opacity = std::clamp(s.opacity, kOpacityMin, kOpacityMax);
    s.image_scale = std::clamp(s.image_scale, kImageScaleMin, kImageScaleMax);
    s.image_fill = std::clamp(s.image_fill, 0, 100);
    return s;
}

// The app itself is DPI-unaware, so at 125%/150% scaling Windows would stretch
// this window's bitmap and blur a 1-2px line. The crosshair window alone is
// created and positioned per-monitor aware, so it works in real pixels.
class PhysicalPixels {
public:
    PhysicalPixels() : previous_(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
    ~PhysicalPixels() {
        if (previous_) {
            SetThreadDpiAwarenessContext(previous_);
        }
    }
    PhysicalPixels(const PhysicalPixels&) = delete;
    PhysicalPixels& operator=(const PhysicalPixels&) = delete;

private:
    DPI_AWARENESS_CONTEXT previous_;
};

std::filesystem::path executable_directory() {
    wchar_t buffer[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    return std::filesystem::path(std::wstring(buffer, length)).parent_path();
}

}  // namespace

std::filesystem::path image_path() {
    return executable_directory() / L"crosshair.png";
}

bool has_image() {
    return image() != nullptr;
}

void reset_image_cache() {
    image_cache().reset();
    image_loaded() = false;
    fill_cache().reset();
    fill_loaded() = false;
}

namespace {

// Colour distances are plain RGB Euclidean, squared. Within kNear counts as
// background (absorbs JPEG noise); past kFar is fully the shape. The band in
// between becomes a soft edge so no coloured halo is left around the shape.
constexpr int kNear = 40;
constexpr int kFar = 110;

int distance_sq(std::uint32_t a, std::uint32_t b) {
    const int dr = static_cast<int>((a >> 16) & 0xFF) - static_cast<int>((b >> 16) & 0xFF);
    const int dg = static_cast<int>((a >> 8) & 0xFF) - static_cast<int>((b >> 8) & 0xFF);
    const int db = static_cast<int>(a & 0xFF) - static_cast<int>(b & 0xFF);
    return dr * dr + dg * dg + db * db;
}

// Most common colour among `colors` (bucketed to 4 bits per channel, then
// averaged within the winning bucket), and how many fell in that bucket.
std::pair<std::uint32_t, int> dominant(const std::vector<std::uint32_t>& colors) {
    std::vector<int> counts(4096, 0);
    const auto bucket = [](std::uint32_t c) {
        return static_cast<int>(((c >> 20) & 0xF) << 8 | ((c >> 12) & 0xF) << 4 | ((c >> 4) & 0xF));
    };
    for (const auto c : colors) {
        ++counts[static_cast<std::size_t>(bucket(c))];
    }
    const auto best = static_cast<int>(std::max_element(counts.begin(), counts.end()) - counts.begin());
    unsigned long long r = 0, g = 0, b = 0, n = 0;
    for (const auto c : colors) {
        if (bucket(c) == best) {
            r += (c >> 16) & 0xFF;
            g += (c >> 8) & 0xFF;
            b += c & 0xFF;
            ++n;
        }
    }
    if (n == 0) {
        return {0, 0};
    }
    const auto avg = static_cast<std::uint32_t>(((r / n) << 16) | ((g / n) << 8) | (b / n));
    return {avg, static_cast<int>(n)};
}

}  // namespace

bool remove_background(std::uint32_t* argb, int width, int height) {
    if (argb == nullptr || width < 3 || height < 3) {
        return false;
    }
    const auto at = [&](int x, int y) -> std::uint32_t& {
        return argb[static_cast<std::size_t>(y) * width + x];
    };

    std::vector<std::uint32_t> border;
    border.reserve(static_cast<std::size_t>(2 * (width + height)));
    for (int x = 0; x < width; ++x) {
        border.push_back(at(x, 0));
        border.push_back(at(x, height - 1));
    }
    for (int y = 1; y < height - 1; ++y) {
        border.push_back(at(0, y));
        border.push_back(at(width - 1, y));
    }

    // Already a real transparent PNG: its border is see-through, so leave it.
    // A few soft-edged pixels don't count; plenty of opaque images have them.
    int transparent = 0;
    for (const auto c : border) {
        if ((c >> 24) < 128) {
            ++transparent;
        }
    }
    if (transparent * 100 >= static_cast<int>(border.size()) * 25) {
        return false;
    }

    // Up to two background colours: the most common border colour, then the
    // most common among what's left (the other half of a checkerboard). The
    // second only counts if it's a real share of the border, not a stray.
    const int near_sq = kNear * kNear;
    std::vector<std::uint32_t> backgrounds{dominant(border).first};
    std::vector<std::uint32_t> rest;
    for (const auto c : border) {
        if (distance_sq(c, backgrounds[0]) > near_sq) {
            rest.push_back(c);
        }
    }
    if (!rest.empty()) {
        const auto [second, count] = dominant(rest);
        if (count * 100 >= static_cast<int>(border.size()) * 15) {
            backgrounds.push_back(second);
        }
    }

    const auto background_distance_sq = [&](std::uint32_t c) {
        int best = distance_sq(c, backgrounds[0]);
        for (std::size_t i = 1; i < backgrounds.size(); ++i) {
            best = std::min(best, distance_sq(c, backgrounds[i]));
        }
        return best;
    };

    // No clear background (a photo, or a shape touching every edge): leave it.
    int covered = 0;
    for (const auto c : border) {
        if (background_distance_sq(c) <= near_sq) {
            ++covered;
        }
    }
    if (covered * 100 < static_cast<int>(border.size()) * 85) {
        return false;
    }

    // Clear the background colour everywhere, enclosed areas included: for
    // line art (a ring, an outline) those are meant to be see-through too.
    std::vector<std::uint8_t> cleared(static_cast<std::size_t>(width) * height, 0);
    for (std::size_t i = 0; i < cleared.size(); ++i) {
        cleared[i] = background_distance_sq(argb[i]) <= near_sq ? 1 : 0;
    }

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t index = static_cast<std::size_t>(y) * width + x;
            std::uint32_t& pixel = argb[index];
            if (cleared[index]) {
                pixel &= 0x00FFFFFFu;
                continue;
            }
            // Pixels bordering the cleared area fade by how background-like
            // they are, which removes the anti-aliased fringe.
            const bool edge = (x > 0 && cleared[index - 1]) || (x + 1 < width && cleared[index + 1]) ||
                              (y > 0 && cleared[index - width]) ||
                              (y + 1 < height && cleared[index + width]);
            if (!edge) {
                continue;
            }
            const double d = std::sqrt(static_cast<double>(background_distance_sq(pixel)));
            const double t = std::clamp((d - kNear) / (kFar - kNear), 0.0, 1.0);
            const auto alpha = static_cast<std::uint32_t>(std::lround(t * ((pixel >> 24) & 0xFF)));
            pixel = (pixel & 0x00FFFFFFu) | (alpha << 24);
        }
    }
    return true;
}

bool cursor_visible() {
    CURSORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetCursorInfo(&info)) {
        return false;
    }
    // A game can also "hide" it by setting a null cursor while the show
    // count stays positive, so both have to hold.
    return (info.flags & CURSOR_SHOWING) != 0 && info.hCursor != nullptr;
}

int extent(const Settings& raw) {
    const Settings s = clamped(raw);
    switch (s.style) {
        case Style::Dot:
            return s.size + 2;
        case Style::Plus:
            return std::max(2 * (s.gap + s.size), s.thickness) + 2;
        case Style::Custom: {
            const SIZE size = image_size(s);
            return std::max<int>(std::max(size.cx, size.cy), 1);
        }
    }
    return 1;
}

void render(const Settings& raw, void* bits, int width, int height) {
    if (bits == nullptr || width <= 0 || height <= 0) {
        return;
    }
    const Settings s = clamped(raw);
    auto* pixels = static_cast<std::uint8_t*>(bits);
    std::fill(pixels, pixels + static_cast<std::size_t>(width) * height * 4, std::uint8_t{0});

    ensure_gdiplus();
    {
        Gdiplus::Bitmap target(width, height, width * 4, PixelFormat32bppPARGB, pixels);
        Gdiplus::Graphics g(&target);
        g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

        const int cx = width / 2;
        const int cy = height / 2;
        const Gdiplus::Color fill(255, GetRValue(s.color), GetGValue(s.color), GetBValue(s.color));
        const Gdiplus::Color edge(255, 0, 0, 0);

        switch (s.style) {
            case Style::Dot: {
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                const float d = static_cast<float>(s.size);
                if (s.outline) {
                    Gdiplus::SolidBrush brush(edge);
                    g.FillEllipse(&brush, cx - d / 2 - 1, cy - d / 2 - 1, d + 2, d + 2);
                }
                Gdiplus::SolidBrush brush(fill);
                g.FillEllipse(&brush, cx - d / 2, cy - d / 2, d, d);
                break;
            }
            case Style::Plus: {
                // Pixel-aligned rectangles, no smoothing, so thin lines stay sharp.
                g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
                const int t = s.thickness;
                const int bx = cx - t / 2;
                const int by = cy - t / 2;
                const Gdiplus::Rect arms[4] = {
                    {cx + s.gap, by, s.size, t},           // right
                    {cx - s.gap - s.size, by, s.size, t},  // left
                    {bx, cy + s.gap, t, s.size},           // down
                    {bx, cy - s.gap - s.size, t, s.size},  // up
                };
                // Every outline first, then every fill, so an arm's edge never
                // cuts across a neighbouring arm when the gap is zero.
                if (s.outline) {
                    Gdiplus::SolidBrush brush(edge);
                    for (const auto& arm : arms) {
                        g.FillRectangle(&brush, arm.X - 1, arm.Y - 1, arm.Width + 2, arm.Height + 2);
                    }
                }
                Gdiplus::SolidBrush brush(fill);
                for (const auto& arm : arms) {
                    g.FillRectangle(&brush, arm);
                }
                break;
            }
            case Style::Custom: {
                Gdiplus::Bitmap* bitmap = image();
                if (!bitmap) {
                    break;
                }
                const SIZE size = image_size(s);
                const Gdiplus::Rect dest(static_cast<INT>(cx - size.cx / 2), static_cast<INT>(cy - size.cy / 2),
                                         static_cast<INT>(size.cx), static_cast<INT>(size.cy));
                g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                // Fill goes under the lines, so the lines stay crisp on top.
                if (s.image_fill > 0) {
                    if (Gdiplus::Bitmap* mask = fill_mask()) {
                        draw_tinted(g, mask, dest, s.color, s.image_fill / 100.0f);
                    }
                }
                if (s.image_recolor) {
                    draw_tinted(g, bitmap, dest, s.color, 1.0f);
                } else {
                    g.DrawImage(bitmap, dest);
                }
                break;
            }
        }
        g.Flush(Gdiplus::FlushIntentionSync);
    }

    // Opacity scales the finished frame, so an outline never shows through a
    // translucent fill. Premultiplied, so every channel scales together.
    if (s.opacity < 100) {
        const unsigned factor = static_cast<unsigned>(s.opacity * 255 / 100);
        for (std::size_t i = 0, n = static_cast<std::size_t>(width) * height * 4; i < n; ++i) {
            pixels[i] = static_cast<std::uint8_t>((pixels[i] * factor + 127) / 255);
        }
    }
}

// ---- Overlay ---------------------------------------------------------------

Overlay::~Overlay() {
    destroy();
}

bool Overlay::create(HINSTANCE instance) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = Overlay::window_proc;
    wc.hInstance = instance;
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    // Click-through and never activated, so it can't steal input from the game.
    const PhysicalPixels physical;
    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kClassName, L"BobLimt Crosshair", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, this);
    return hwnd_ != nullptr;
}

void Overlay::destroy() {
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    shown_ = false;
}

void Overlay::set_settings(const Settings& settings) {
    const Settings next = clamped(settings);
    if (next.style != settings_.style || next.color != settings_.color || next.size != settings_.size ||
        next.thickness != settings_.thickness || next.gap != settings_.gap ||
        next.opacity != settings_.opacity || next.outline != settings_.outline ||
        next.image_scale != settings_.image_scale || next.image_recolor != settings_.image_recolor ||
        next.image_fill != settings_.image_fill) {
        settings_ = next;
        dirty_ = true;
    }
}

void Overlay::tick(bool active) {
    if (!hwnd_) {
        return;
    }
    HWND target = active ? GetForegroundWindow() : nullptr;
    if (target == nullptr || (settings_.style == Style::Custom && !has_image())) {
        if (shown_) {
            ShowWindow(hwnd_, SW_HIDE);
            shown_ = false;
        }
        return;
    }

    // Centre of the game's client area, so windowed mode lines up too. Read
    // in physical pixels to match the window, whatever the display scaling.
    const PhysicalPixels physical;
    RECT client{};
    GetClientRect(target, &client);
    POINT centre{(client.right - client.left) / 2, (client.bottom - client.top) / 2};
    ClientToScreen(target, &centre);

    if (dirty_ || centre.x != centre_.x || centre.y != centre_.y) {
        present(centre);
        dirty_ = false;
        centre_ = centre;
    }
    if (!shown_) {
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        shown_ = true;
    }
}

void Overlay::present(POINT centre) {
    // Even side so the shape's centre lands exactly on the window's centre.
    int side = extent(settings_) + kMargin * 2;
    side += side & 1;

    HDC screen_dc = GetDC(nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = side;
    bi.bmiHeader.biHeight = -side;  // top-down, required by ULW
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    HBITMAP bitmap = CreateDIBSection(screen_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap && bits) {
        HGDIOBJ old = SelectObject(mem_dc, bitmap);
        render(settings_, bits, side, side);
        GdiFlush();

        POINT dst{centre.x - side / 2, centre.y - side / 2};
        SIZE size{side, side};
        POINT src{0, 0};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(hwnd_, screen_dc, &dst, &size, mem_dc, &src, 0, &blend, ULW_ALPHA);
        SelectObject(mem_dc, old);
    }
    if (bitmap) {
        DeleteObject(bitmap);
    }
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
}

LRESULT CALLBACK Overlay::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<Overlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = reinterpret_cast<Overlay*>(create->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_DISPLAYCHANGE:
        if (self) {
            self->dirty_ = true;
        }
        return 0;
    case WM_DESTROY:
        if (self) {
            self->hwnd_ = nullptr;
            self->shown_ = false;
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

}  // namespace vermillion::ui::crosshair
