#include "ui/Dx.h"

#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

using Microsoft::WRL::ComPtr;

namespace vermillion::ui::dx {
namespace {

ComPtr<ID2D1Factory> g_d2d;
ComPtr<IDWriteFactory> g_dwrite;
ComPtr<IDWriteFontCollection> g_private_fonts;  // faces shipped in assets/

// The render target is rebound per paint but the object itself is expensive to
// create, so it lives for the process. Brushes are cached against it and must
// be dropped whenever it is recreated.
ComPtr<ID2D1DCRenderTarget> g_rt_opaque;
ComPtr<ID2D1DCRenderTarget> g_rt_alpha;
ID2D1DCRenderTarget* g_rt_dc = nullptr;   // DC target currently bound, not owned
ID2D1RenderTarget* g_rt_borrowed = nullptr;  // offscreen target, when one is active
ID2D1RenderTarget* g_rt = nullptr;        // whichever target draw calls go to

// Brushes belong to the render target that made them, so each target keeps
// its own cache. Kept across frames: the overlay used to clear and rebuild
// every brush twice per frame. A target's cache is dropped when the target
// is recreated (see ensure_alpha_surface and the device-loss path).
using BrushCache = std::unordered_map<std::uint64_t, ComPtr<ID2D1SolidColorBrush>>;
std::unordered_map<ID2D1RenderTarget*, BrushCache> g_brush_caches;
std::unordered_map<std::uint64_t, ComPtr<IDWriteTextFormat>> g_formats;

std::wstring g_ui_family = L"Segoe UI";
std::wstring g_mono_family = L"Consolas";
bool g_ready = false;
bool g_tried = false;

std::filesystem::path executable_directory() {
    std::array<wchar_t, MAX_PATH> buffer{};
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length == buffer.size()) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(buffer.data()).parent_path();
}

// Registers every .ttf/.otf sitting in assets/ as a private collection, so the
// designed faces can be shipped alongside the exe without installing them.
void load_private_fonts() {
    ComPtr<IDWriteFactory5> factory5;
    if (FAILED(g_dwrite.As(&factory5))) {
        return;
    }

    ComPtr<IDWriteInMemoryFontFileLoader> loader;
    if (FAILED(factory5->CreateInMemoryFontFileLoader(&loader))) {
        return;
    }
    if (FAILED(factory5->RegisterFontFileLoader(loader.Get()))) {
        return;
    }

    ComPtr<IDWriteFontSetBuilder1> builder;
    if (FAILED(factory5->CreateFontSetBuilder(&builder))) {
        return;
    }

    const std::array<std::filesystem::path, 2> roots{
        executable_directory() / L"assets",
        std::filesystem::current_path() / L"assets"
    };

    bool added = false;
    for (const auto& root : roots) {
        std::error_code ec;
        if (!std::filesystem::is_directory(root, ec)) {
            continue;
        }
        for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
            if (ec) {
                break;
            }
            if (!entry.is_regular_file()) {
                continue;
            }
            auto ext = entry.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
            if (ext != L".ttf" && ext != L".otf") {
                continue;
            }

            std::ifstream stream(entry.path(), std::ios::binary);
            if (!stream) {
                continue;
            }
            std::vector<char> bytes((std::istreambuf_iterator<char>(stream)),
                                    std::istreambuf_iterator<char>());
            if (bytes.empty()) {
                continue;
            }

            ComPtr<IDWriteFontFile> file;
            if (FAILED(loader->CreateInMemoryFontFileReference(
                    factory5.Get(), bytes.data(), static_cast<UINT32>(bytes.size()), nullptr,
                    &file))) {
                continue;
            }
            if (SUCCEEDED(builder->AddFontFile(file.Get()))) {
                added = true;
            }
        }
        if (added) {
            break;
        }
    }

    if (!added) {
        return;
    }

    ComPtr<IDWriteFontSet> set;
    if (FAILED(builder->CreateFontSet(&set))) {
        return;
    }
    ComPtr<IDWriteFontCollection1> collection;
    if (FAILED(factory5->CreateFontCollectionFromFontSet(set.Get(), &collection))) {
        return;
    }
    g_private_fonts = collection;
}

bool family_exists(IDWriteFontCollection* collection, const wchar_t* name) {
    if (collection == nullptr) {
        return false;
    }
    UINT32 index = 0;
    BOOL exists = FALSE;
    return SUCCEEDED(collection->FindFamilyName(name, &index, &exists)) && exists;
}

bool system_family_exists(const wchar_t* name) {
    ComPtr<IDWriteFontCollection> system;
    if (FAILED(g_dwrite->GetSystemFontCollection(&system, FALSE))) {
        return false;
    }
    return family_exists(system.Get(), name);
}

// Prefers the designed face, then a shipped brand face, then a system stand-in.
std::wstring pick_family(const std::vector<const wchar_t*>& preference, const wchar_t* fallback) {
    for (const wchar_t* name : preference) {
        if (family_exists(g_private_fonts.Get(), name) || system_family_exists(name)) {
            return name;
        }
    }
    return fallback;
}

D2D1_COLOR_F to_color(COLORREF color, float alpha) {
    return D2D1::ColorF(GetRValue(color) / 255.0f, GetGValue(color) / 255.0f,
                        GetBValue(color) / 255.0f, alpha);
}

D2D1_RECT_F to_rect(const RECT& rect) {
    return D2D1::RectF(static_cast<float>(rect.left), static_cast<float>(rect.top),
                       static_cast<float>(rect.right), static_cast<float>(rect.bottom));
}

// Half-pixel inset keeps a 1px stroke crisp instead of straddling two rows.
D2D1_RECT_F to_stroke_rect(const RECT& rect, float width) {
    const float inset = width * 0.5f;
    return D2D1::RectF(rect.left + inset, rect.top + inset, rect.right - inset,
                       rect.bottom - inset);
}

// Fades and colour blends mint a new key per step, so a cache that is never
// emptied would keep growing. Called before a frame starts drawing (never
// mid-frame, when the target may still need a brush it was handed).
void trim_brush_cache(ID2D1RenderTarget* target) {
    const auto found = g_brush_caches.find(target);
    if (found != g_brush_caches.end() && found->second.size() >= 512) {
        found->second.clear();
    }
}

ID2D1SolidColorBrush* brush(COLORREF color, float alpha) {
    if (g_rt == nullptr) {
        return nullptr;
    }
    const auto quantized = static_cast<std::uint64_t>(std::clamp(alpha, 0.0f, 1.0f) * 1000.0f);
    const std::uint64_t key = (static_cast<std::uint64_t>(color) << 20) | quantized;

    auto& cache = g_brush_caches[g_rt];
    auto it = cache.find(key);
    if (it != cache.end()) {
        return it->second.Get();
    }

    ComPtr<ID2D1SolidColorBrush> created;
    if (FAILED(g_rt->CreateSolidColorBrush(to_color(color, alpha), &created))) {
        return nullptr;
    }
    auto* raw = created.Get();
    cache.emplace(key, std::move(created));
    return raw;
}

const wchar_t* family_for(Face face) {
    switch (face) {
        case Face::Mono:
        case Face::MonoMed:
            return g_mono_family.c_str();
        default:
            return g_ui_family.c_str();
    }
}

DWRITE_FONT_WEIGHT weight_for(Face face) {
    switch (face) {
        case Face::UiMedium:
        case Face::MonoMed:
            return DWRITE_FONT_WEIGHT_MEDIUM;
        case Face::UiSemi:
            return DWRITE_FONT_WEIGHT_SEMI_BOLD;
        default:
            return DWRITE_FONT_WEIGHT_NORMAL;
    }
}

IDWriteTextFormat* format_for(Face face, float size) {
    const auto key = (static_cast<std::uint64_t>(face) << 32) |
                     static_cast<std::uint64_t>(size * 100.0f);
    auto it = g_formats.find(key);
    if (it != g_formats.end()) {
        return it->second.Get();
    }

    ComPtr<IDWriteTextFormat> created;
    IDWriteFontCollection* collection =
        family_exists(g_private_fonts.Get(), family_for(face)) ? g_private_fonts.Get() : nullptr;
    if (FAILED(g_dwrite->CreateTextFormat(family_for(face), collection, weight_for(face),
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                          size, L"", &created))) {
        return nullptr;
    }
    created->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    auto* raw = created.Get();
    g_formats.emplace(key, std::move(created));
    return raw;
}

// Tracking (letter-spacing) needs a layout rather than a bare format, so all
// text goes through one. Returns null when the layout could not be built.
ComPtr<IDWriteTextLayout> make_layout(const std::wstring& value, const TextStyle& style,
                                      float max_width, float max_height) {
    IDWriteTextFormat* format = format_for(style.face, style.size);
    if (format == nullptr) {
        return nullptr;
    }

    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(g_dwrite->CreateTextLayout(value.c_str(), static_cast<UINT32>(value.size()), format,
                                          max_width, max_height, &layout))) {
        return nullptr;
    }

    if (style.tracking != 0.0f) {
        ComPtr<IDWriteTextLayout1> layout1;
        if (SUCCEEDED(layout.As(&layout1))) {
            const float spacing = style.tracking * style.size;
            const DWRITE_TEXT_RANGE range{0, static_cast<UINT32>(value.size())};
            layout1->SetCharacterSpacing(0.0f, spacing, 0.0f, range);
        }
    }
    return layout;
}

}  // namespace

bool init() {
    if (g_tried) {
        return g_ready;
    }
    g_tried = true;

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2d.GetAddressOf()))) {
        return false;
    }
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(g_dwrite.GetAddressOf())))) {
        g_d2d.Reset();
        return false;
    }

    load_private_fonts();

    // Designed faces first; the brand mono already shipping in assets/ is the
    // fallback before a system face.
    g_ui_family = pick_family({L"Inter", L"Manrope", L"Segoe UI Variable Text", L"Segoe UI"}, L"Segoe UI");
    g_mono_family =
        pick_family({L"JetBrains Mono", L"Maple Mono", L"Cascadia Mono", L"Consolas"}, L"Consolas");

    const D2D1_RENDER_TARGET_PROPERTIES opaque = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    const D2D1_RENDER_TARGET_PROPERTIES alpha = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);

    if (FAILED(g_d2d->CreateDCRenderTarget(&opaque, &g_rt_opaque)) ||
        FAILED(g_d2d->CreateDCRenderTarget(&alpha, &g_rt_alpha))) {
        g_rt_opaque.Reset();
        g_rt_alpha.Reset();
        g_dwrite.Reset();
        g_d2d.Reset();
        return false;
    }

    g_rt_opaque->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    // ClearType cannot resolve against per-pixel alpha, so the overlay uses
    // grayscale AA instead of picking up colour fringes over the game.
    g_rt_alpha->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    g_ready = true;
    return true;
}

bool available() {
    return g_ready;
}

const wchar_t* resolved_ui_family() {
    return g_ui_family.c_str();
}

const wchar_t* resolved_mono_family() {
    return g_mono_family.c_str();
}

namespace {

// Offscreen premultiplied surface, kept for the process and resized on demand.
ComPtr<IWICImagingFactory> g_wic;
ComPtr<IWICBitmap> g_alpha_bitmap;
ComPtr<ID2D1RenderTarget> g_alpha_rt;
int g_alpha_width = 0;
int g_alpha_height = 0;

// The surface only has to hold the region being drawn (it is drawn with an
// offset), and it is shared by the overlay and the key display, whose sizes
// differ. So it only grows (in 128 px steps) instead of being recreated
// whenever the requested size changes: it used to be a full-screen bitmap,
// rebuilt each time the two windows took turns.
bool ensure_alpha_surface(int needed_width, int needed_height) {
    if (g_alpha_rt && g_alpha_width >= needed_width && g_alpha_height >= needed_height) {
        return true;
    }
    const auto round_up = [](int value) { return ((std::max(1, value) + 127) / 128) * 128; };
    const int width = std::max(round_up(needed_width), g_alpha_rt ? g_alpha_width : 0);
    const int height = std::max(round_up(needed_height), g_alpha_rt ? g_alpha_height : 0);

    if (!g_wic) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&g_wic)))) {
            return false;
        }
    }

    if (g_alpha_rt) {
        g_brush_caches.erase(g_alpha_rt.Get());
    }
    g_alpha_rt.Reset();
    g_alpha_bitmap.Reset();

    if (FAILED(g_wic->CreateBitmap(static_cast<UINT>(width), static_cast<UINT>(height),
                                   GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad,
                                   &g_alpha_bitmap))) {
        return false;
    }

    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    if (FAILED(g_d2d->CreateWicBitmapRenderTarget(g_alpha_bitmap.Get(), &props, &g_alpha_rt))) {
        g_alpha_bitmap.Reset();
        return false;
    }
    // ClearType cannot resolve against per-pixel alpha.
    g_alpha_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    g_alpha_width = width;
    g_alpha_height = height;
    return true;
}

}  // namespace

AlphaFrame::~AlphaFrame() {
    if (active_ && g_rt != nullptr) {
        g_rt->PopAxisAlignedClip();
        g_rt->EndDraw();
        g_rt = nullptr;
    }
}

bool AlphaFrame::begin(int width, int height, const RECT& region) {
    if (!init() || active_ || width <= 0 || height <= 0) {
        return false;
    }
    // Only the region (clamped to the target) is backed by the surface.
    const RECT clamped{std::max<LONG>(0, region.left), std::max<LONG>(0, region.top),
                       std::min<LONG>(width, region.right), std::min<LONG>(height, region.bottom)};
    if (clamped.right <= clamped.left || clamped.bottom <= clamped.top) {
        return false;
    }
    if (!ensure_alpha_surface(clamped.right - clamped.left, clamped.bottom - clamped.top)) {
        return false;
    }

    region_ = clamped;

    trim_brush_cache(g_alpha_rt.Get());
    g_alpha_rt->BeginDraw();
    // Callers draw in their own (screen / window) coordinates; shift them so
    // the region's top-left lands at the surface's (0, 0).
    g_alpha_rt->SetTransform(D2D1::Matrix3x2F::Translation(static_cast<float>(-clamped.left),
                                                           static_cast<float>(-clamped.top)));
    g_alpha_rt->PushAxisAlignedClip(
        D2D1::RectF(static_cast<float>(clamped.left), static_cast<float>(clamped.top),
                    static_cast<float>(clamped.right), static_cast<float>(clamped.bottom)),
        D2D1_ANTIALIAS_MODE_ALIASED);
    g_alpha_rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // Route Canvas drawing at this target.
    g_rt_borrowed = g_alpha_rt.Get();
    g_rt = g_alpha_rt.Get();
    active_ = true;
    return true;
}

bool AlphaFrame::end(void* dib_bits, int dib_width, int dib_height, const RECT& /*region*/) {
    if (!active_) {
        return false;
    }
    active_ = false;

    g_rt->PopAxisAlignedClip();
    g_rt->SetTransform(D2D1::Matrix3x2F::Identity());
    const HRESULT drawn = g_rt->EndDraw();
    g_rt = nullptr;
    g_rt_borrowed = nullptr;

    if (FAILED(drawn) || dib_bits == nullptr) {
        return false;
    }

    // region_ was clamped to the size begin() was given, which is the DIB's.
    const int left = region_.left;
    const int top = region_.top;
    const int right = std::min<int>(dib_width, region_.right);
    const int bottom = std::min<int>(dib_height, region_.bottom);
    if (right <= left || bottom <= top) {
        return false;
    }

    WICRect lock_rect{0, 0, right - left, bottom - top};
    ComPtr<IWICBitmapLock> lock;
    if (FAILED(g_alpha_bitmap->Lock(&lock_rect, WICBitmapLockRead, &lock))) {
        return false;
    }
    UINT stride = 0;
    UINT buffer_size = 0;
    BYTE* source = nullptr;
    if (FAILED(lock->GetStride(&stride)) ||
        FAILED(lock->GetDataPointer(&buffer_size, &source)) || source == nullptr) {
        return false;
    }

    auto* dest = static_cast<BYTE*>(dib_bits);
    const int dest_stride = dib_width * 4;
    const int row_bytes = (right - left) * 4;
    for (int y = 0; y < (bottom - top); ++y) {
        std::memcpy(dest + static_cast<std::size_t>(top + y) * dest_stride + left * 4,
                    source + static_cast<std::size_t>(y) * stride, row_bytes);
    }
    return true;
}

Canvas::Canvas(AlphaFrame& frame) {
    if (frame) {
        ok_ = true;
        owns_draw_ = false;  // the frame owns BeginDraw/EndDraw
    }
}

Canvas::Canvas(HDC dc, const RECT& bounds, bool premultiplied) {
    if (!init()) {
        return;
    }

    ID2D1DCRenderTarget* target = premultiplied ? g_rt_alpha.Get() : g_rt_opaque.Get();
    if (target == nullptr || FAILED(target->BindDC(dc, &bounds))) {
        return;
    }

    trim_brush_cache(target);
    g_rt_dc = target;
    g_rt = target;
    g_rt->BeginDraw();
    g_rt->SetTransform(D2D1::Matrix3x2F::Identity());
    ok_ = true;
}

Canvas::~Canvas() {
    if (!ok_ || g_rt == nullptr || !owns_draw_) {
        return;  // a borrowed AlphaFrame ends the draw itself
    }
    while (clips_ > 0) {
        g_rt->PopAxisAlignedClip();
        --clips_;
    }
    if (g_rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        // The device was lost. Drop everything bound to it; the next paint
        // rebuilds from scratch.
        g_brush_caches.clear();
        g_rt_opaque.Reset();
        g_rt_alpha.Reset();
        g_ready = false;
        g_tried = false;
    }
    g_rt = nullptr;
}

void Canvas::clear(COLORREF color, float alpha) {
    if (ok_) {
        g_rt->Clear(to_color(color, alpha));
    }
}

void Canvas::fill_rect(const RECT& rect, COLORREF color, float alpha) {
    if (auto* b = ok_ ? brush(color, alpha) : nullptr) {
        g_rt->FillRectangle(to_rect(rect), b);
    }
}

void Canvas::fill_round(const RECT& rect, COLORREF color, float radius, float alpha) {
    auto* b = ok_ ? brush(color, alpha) : nullptr;
    if (b == nullptr) {
        return;
    }
    const float limit = std::min(static_cast<float>(rect.right - rect.left),
                                 static_cast<float>(rect.bottom - rect.top)) *
                        0.5f;
    const float r = std::min(radius, limit);
    g_rt->FillRoundedRectangle(D2D1::RoundedRect(to_rect(rect), r, r), b);
}

void Canvas::stroke_round(const RECT& rect, COLORREF color, float radius, float width,
                          float alpha) {
    auto* b = ok_ ? brush(color, alpha) : nullptr;
    if (b == nullptr) {
        return;
    }
    const float limit = std::min(static_cast<float>(rect.right - rect.left),
                                 static_cast<float>(rect.bottom - rect.top)) *
                        0.5f;
    const float r = std::min(radius, limit);
    g_rt->DrawRoundedRectangle(D2D1::RoundedRect(to_stroke_rect(rect, width), r, r), b, width);
}

void Canvas::fill_ellipse(const RECT& rect, COLORREF color, float alpha) {
    auto* b = ok_ ? brush(color, alpha) : nullptr;
    if (b == nullptr) {
        return;
    }
    const float rx = (rect.right - rect.left) * 0.5f;
    const float ry = (rect.bottom - rect.top) * 0.5f;
    g_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rect.left + rx, rect.top + ry), rx, ry), b);
}

void Canvas::stroke_ellipse(const RECT& rect, COLORREF color, float width, float alpha) {
    auto* b = ok_ ? brush(color, alpha) : nullptr;
    if (b == nullptr) {
        return;
    }
    const float rx = (rect.right - rect.left) * 0.5f - width * 0.5f;
    const float ry = (rect.bottom - rect.top) * 0.5f - width * 0.5f;
    const float cx = rect.left + (rect.right - rect.left) * 0.5f;
    const float cy = rect.top + (rect.bottom - rect.top) * 0.5f;
    g_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), b, width);
}

void Canvas::line(float x1, float y1, float x2, float y2, COLORREF color, float width,
                  float alpha) {
    if (auto* b = ok_ ? brush(color, alpha) : nullptr) {
        g_rt->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), b, width);
    }
}

void Canvas::polyline(const Pt* points, std::size_t count, bool closed, COLORREF color, float width,
                      float alpha) {
    auto* b = (ok_ && points != nullptr && count >= 2) ? brush(color, alpha) : nullptr;
    if (b == nullptr) {
        return;
    }

    ComPtr<ID2D1PathGeometry> geometry;
    if (FAILED(g_d2d->CreatePathGeometry(&geometry))) {
        return;
    }
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geometry->Open(&sink))) {
        return;
    }

    sink->BeginFigure(D2D1::Point2F(points[0].x, points[0].y), D2D1_FIGURE_BEGIN_HOLLOW);
    for (std::size_t i = 1; i < count; ++i) {
        sink->AddLine(D2D1::Point2F(points[i].x, points[i].y));
    }
    sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close())) {
        return;
    }

    // Round joins and caps keep the 1.6px icon strokes from reading as spiky
    // at small sizes, matching the design's line-icon style.
    ComPtr<ID2D1StrokeStyle> style;
    g_d2d->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                    D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10.0f,
                                    D2D1_DASH_STYLE_SOLID, 0.0f),
        nullptr, 0, &style);

    g_rt->DrawGeometry(geometry.Get(), b, width, style.Get());
}

void Canvas::fill_contours(const Pt* points, const unsigned* counts, std::size_t contours,
                           bool even_odd, COLORREF color, float alpha) {
    auto* b = (ok_ && points && counts && contours) ? brush(color, alpha) : nullptr;
    if (!b) return;
    ComPtr<ID2D1PathGeometry> geometry;
    if (FAILED(g_d2d->CreatePathGeometry(&geometry))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geometry->Open(&sink))) return;
    sink->SetFillMode(even_odd ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING);
    std::size_t offset = 0;
    for (std::size_t c = 0; c < contours; ++c) {
        const unsigned count = counts[c];
        if (count >= 3) {
            sink->BeginFigure(D2D1::Point2F(points[offset].x, points[offset].y), D2D1_FIGURE_BEGIN_FILLED);
            for (unsigned i = 1; i < count; ++i)
                sink->AddLine(D2D1::Point2F(points[offset + i].x, points[offset + i].y));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        }
        offset += count;
    }
    if (SUCCEEDED(sink->Close())) g_rt->FillGeometry(geometry.Get(), b);
}

void Canvas::hairline(int left, int right, int y, COLORREF color) {
    // Offset by half a pixel so the 1px rule lands on one row, not blurred across two.
    line(static_cast<float>(left), y + 0.5f, static_cast<float>(right), y + 0.5f, color, 1.0f);
}

void Canvas::text(const RECT& rect, const std::wstring& value, const TextStyle& style, HAlign h,
                  VAlign v) {
    if (!ok_ || value.empty()) {
        return;
    }
    auto* b = brush(style.color, style.alpha);
    if (b == nullptr) {
        return;
    }

    const float width = static_cast<float>(rect.right - rect.left);
    const float height = static_cast<float>(rect.bottom - rect.top);
    auto layout = make_layout(value, style, width, height);
    if (!layout) {
        return;
    }

    switch (h) {
        case HAlign::Center:
            layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            break;
        case HAlign::Right:
            layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            break;
        default:
            layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            break;
    }
    switch (v) {
        case VAlign::Middle:
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            break;
        case VAlign::Bottom:
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_FAR);
            break;
        default:
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            break;
    }

    g_rt->DrawTextLayout(D2D1::Point2F(static_cast<float>(rect.left), static_cast<float>(rect.top)),
                         layout.Get(), b, D2D1_DRAW_TEXT_OPTIONS_NONE);
}

void Canvas::text_wrapped(const RECT& rect, const std::wstring& value, const TextStyle& style) {
    if (!ok_ || value.empty()) {
        return;
    }
    auto* b = brush(style.color, style.alpha);
    if (b == nullptr) {
        return;
    }
    auto layout = make_layout(value, style, static_cast<float>(rect.right - rect.left),
                              static_cast<float>(rect.bottom - rect.top));
    if (!layout) {
        return;
    }
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    g_rt->DrawTextLayout(D2D1::Point2F(static_cast<float>(rect.left), static_cast<float>(rect.top)),
                         layout.Get(), b, D2D1_DRAW_TEXT_OPTIONS_NONE);
}

int Canvas::wrapped_height(const std::wstring& value, const TextStyle& style, int width) {
    if (!ok_ || value.empty() || width <= 0) {
        return 0;
    }
    auto layout = make_layout(value, style, static_cast<float>(width), 100000.0f);
    if (!layout) {
        return 0;
    }
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) {
        return 0;
    }
    return static_cast<int>(std::ceil(metrics.height));
}

SIZE Canvas::measure(const std::wstring& value, const TextStyle& style) {
    if (!ok_ || value.empty()) {
        return SIZE{0, 0};
    }
    auto layout = make_layout(value, style, 100000.0f, 100000.0f);
    if (!layout) {
        return SIZE{0, 0};
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) {
        return SIZE{0, 0};
    }
    return SIZE{static_cast<LONG>(std::ceil(metrics.widthIncludingTrailingWhitespace)),
                static_cast<LONG>(std::ceil(metrics.height))};
}

void Canvas::push_clip(const RECT& rect) {
    if (ok_) {
        g_rt->PushAxisAlignedClip(to_rect(rect), D2D1_ANTIALIAS_MODE_ALIASED);
        ++clips_;
    }
}

void Canvas::pop_clip() {
    if (ok_ && clips_ > 0) {
        g_rt->PopAxisAlignedClip();
        --clips_;
    }
}

}  // namespace vermillion::ui::dx
