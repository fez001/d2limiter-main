#pragma once

// On-screen crosshair: a dot, a plus, or the user's own image, drawn in its own
// click-through layered window centred on Destiny's client area.
//
// Like the key display it gets its own HWND so the main overlay stays no larger
// than its widgets, and so the crosshair never depends on the overlay being on.
// Whether it shows is decided by Config::crosshair_enabled (the page switch and
// the toggle bind), never by an overlay show flag.

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cstdint>
#include <filesystem>

namespace vermillion::ui::crosshair {

enum class Style { Dot = 0, Plus = 1, Custom = 2 };

inline constexpr int kSizeMin = 2;
inline constexpr int kSizeMax = 40;
inline constexpr int kThicknessMin = 1;
inline constexpr int kThicknessMax = 10;
inline constexpr int kGapMin = 0;
inline constexpr int kGapMax = 20;
inline constexpr int kOpacityMin = 10;
inline constexpr int kOpacityMax = 100;
inline constexpr int kImageScaleMin = 10;
inline constexpr int kImageScaleMax = 300;

struct Settings {
    Style style = Style::Plus;
    COLORREF color = RGB(0x00, 0xFF, 0x7F);
    int size = 8;        // dot diameter / plus arm length, px
    int thickness = 2;   // plus line width, px
    int gap = 3;         // plus: empty space around the centre, px
    int opacity = 100;   // percent
    bool outline = true; // 1px dark edge so it reads on bright scenes
    int image_scale = 100;  // custom image size, percent
    bool image_recolor = true;  // custom image lines drawn in `color`
    int image_fill = 0;         // enclosed inside of the image, `color` at this percent
};

// The custom image lives next to the exe, like background.png.
[[nodiscard]] std::filesystem::path image_path();
[[nodiscard]] bool has_image();
// Drops the cached decode so the next render re-reads image_path().
void reset_image_cache();

// Makes an opaque image's background transparent, in place, on a top-down
// 32bpp ARGB buffer (0xAARRGGBB). The background colour is taken from the
// image border and cleared everywhere, enclosed areas included, with up to two
// colours handled (a baked-in "fake transparency" checkerboard). Returns false
// and leaves the image alone when the border is already transparent or isn't
// a clear solid/checker background, e.g. a photo.
bool remove_background(std::uint32_t* argb, int width, int height);

// True while the Windows cursor is on screen. Destiny hides it in gameplay and
// shows it in every menu (inventory, director, pause), so this is how "hide in
// menus" tells them apart without reading screen pixels.
[[nodiscard]] bool cursor_visible();

// Side length of the square the crosshair occupies, outline included.
[[nodiscard]] int extent(const Settings& settings);

// Draws the crosshair centred in a top-down, premultiplied 32bpp BGRA buffer.
// The overlay window and the page preview both go through this, so the preview
// is exactly what shows in game.
void render(const Settings& settings, void* bits, int width, int height);

class Overlay {
public:
    Overlay() = default;
    ~Overlay();

    Overlay(const Overlay&) = delete;
    Overlay& operator=(const Overlay&) = delete;

    bool create(HINSTANCE instance);
    void destroy();
    void set_settings(const Settings& settings);
    // Show it centred on the foreground window while `active`, hide otherwise.
    // Repaints only when the settings or the centre point changed.
    void tick(bool active);

private:
    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    void present(POINT centre);

    HWND hwnd_ = nullptr;
    Settings settings_{};
    bool dirty_ = true;
    bool shown_ = false;
    POINT centre_{-100000, -100000};
};

}  // namespace vermillion::ui::crosshair
