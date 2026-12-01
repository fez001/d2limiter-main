#pragma once

// Direct2D / DirectWrite drawing layer for the redesign.
//
// Every paint path in this app already funnels through a memory HDC (the
// BufferedPaint helper for windows, back_dc_ for the layered overlay), so a
// DC render target binds straight onto the existing plumbing and the
// conversion can proceed one draw call at a time. The render target is fixed
// at 96 dpi so one DIP is one pixel and the existing pixel layout constants
// stay valid.

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cstddef>
#include <string>

#include "ui/Theme.h"

namespace vermillion::ui::dx {

// Face slots. The concrete family is resolved once at init from what is
// actually installed or shipped in assets/ (see resolved_ui_family below), so
// dropping Manrope.ttf / JetBrainsMono.ttf into assets/ upgrades the app
// without a code change.
enum class Face {
    Ui,        // 400
    UiMedium,  // 500
    UiSemi,    // 600
    Mono,      // 400
    MonoMed    // 500
};

enum class HAlign { Left, Center, Right };
enum class VAlign { Top, Middle, Bottom };

struct Pt {
    float x;
    float y;
};

struct TextStyle {
    Face face = Face::Ui;
    float size = theme::kSizeBody;
    COLORREF color = theme::kText;
    float tracking = 0.0f;  // letter-spacing, em
    float alpha = 1.0f;
};

// Brings up the D2D/DWrite factories and registers any fonts shipped in
// assets/. Idempotent; returns false when Direct2D is unavailable, in which
// case callers keep their GDI path.
bool init();
[[nodiscard]] bool available();

// Family names actually in use, for diagnostics and the about screen.
[[nodiscard]] const wchar_t* resolved_ui_family();
[[nodiscard]] const wchar_t* resolved_mono_family();

// Offscreen premultiplied surface for the layered overlay.
//
// A DC render target blits through GDI on EndDraw, which discards the alpha
// channel — so it can never produce per-pixel alpha. This renders to a WIC
// bitmap instead and copies the result into the caller's top-down 32bpp DIB,
// which is what UpdateLayeredWindow needs for AC_SRC_ALPHA. That is what allows
// a translucent panel behind fully opaque text.
class AlphaFrame {
public:
    AlphaFrame() = default;
    ~AlphaFrame();

    AlphaFrame(const AlphaFrame&) = delete;
    AlphaFrame& operator=(const AlphaFrame&) = delete;

    // Starts drawing for a target of the given size (the DIB end() copies
    // into). Only `region` is backed, cleared and later copied: the shared
    // surface is region-sized and drawn with an offset, so callers keep using
    // target coordinates.
    bool begin(int width, int height, const RECT& region);
    // Finishes drawing and copies `region` into the DIB. Must be called after
    // the Canvas borrowing this frame has gone out of scope.
    bool end(void* dib_bits, int dib_width, int dib_height, const RECT& region);

    explicit operator bool() const { return active_; }

private:
    bool active_ = false;
    RECT region_{};
};

// One bound render target for the duration of a paint. Construct it over the
// buffered DC, draw, let it destruct (which flushes). Falsy when D2D could not
// bind, so a caller can fall back.
class Canvas {
public:
    // premultiplied: true for the layered overlay's per-pixel alpha buffer,
    // false for ordinary opaque window painting.
    Canvas(HDC dc, const RECT& bounds, bool premultiplied = false);
    // Borrows a frame that is already drawing: no BeginDraw/EndDraw of its own.
    explicit Canvas(AlphaFrame& frame);
    ~Canvas();

    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;

    explicit operator bool() const { return ok_; }

    void clear(COLORREF color, float alpha = 1.0f);

    void fill_rect(const RECT& rect, COLORREF color, float alpha = 1.0f);
    void fill_round(const RECT& rect, COLORREF color, float radius, float alpha = 1.0f);
    void stroke_round(const RECT& rect, COLORREF color, float radius, float width = 1.0f,
                      float alpha = 1.0f);
    void fill_ellipse(const RECT& rect, COLORREF color, float alpha = 1.0f);
    void stroke_ellipse(const RECT& rect, COLORREF color, float width = 1.0f, float alpha = 1.0f);
    void line(float x1, float y1, float x2, float y2, COLORREF color, float width = 1.0f,
              float alpha = 1.0f);

    // Stroked polyline with round joins and caps. The icon set is drawn from
    // these rather than from parsed SVG, so it stays crisp at any size.
    void polyline(const Pt* points, std::size_t count, bool closed, COLORREF color,
                  float width = 1.6f, float alpha = 1.0f);
    void fill_contours(const Pt* points, const unsigned* counts, std::size_t contours,
                       bool even_odd, COLORREF color, float alpha = 1.0f);

    // A 1px separator inset from the card edge, the only divider the design uses.
    void hairline(int left, int right, int y, COLORREF color = theme::kHairline);

    void text(const RECT& rect, const std::wstring& value, const TextStyle& style,
              HAlign h = HAlign::Left, VAlign v = VAlign::Middle);
    [[nodiscard]] SIZE measure(const std::wstring& value, const TextStyle& style);
    // Word-wrapped, top-left aligned text (text() never wraps), and the height
    // it takes at a given width.
    void text_wrapped(const RECT& rect, const std::wstring& value, const TextStyle& style);
    [[nodiscard]] int wrapped_height(const std::wstring& value, const TextStyle& style, int width);

    void push_clip(const RECT& rect);
    void pop_clip();

private:
    bool ok_ = false;
    bool owns_draw_ = true;
    int clips_ = 0;
};

}  // namespace vermillion::ui::dx
