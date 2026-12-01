#include "ui/Theme.h"

#include <algorithm>

namespace vermillion::ui::theme {
namespace {

COLORREF g_accent = kAccent;

int scale_channel(int value, double factor) {
    return std::clamp(static_cast<int>(value * factor + 0.5), 0, 255);
}

int lift_channel(int value, double t) {
    return std::clamp(static_cast<int>(value + (255 - value) * t + 0.5), 0, 255);
}

}  // namespace

void set_accent(COLORREF color) {
    g_accent = color;
}

COLORREF accent() {
    return g_accent;
}

COLORREF accent_dim() {
    // Sunk toward the window ground rather than toward black, so the step
    // still reads as the accent's hue on the dark grounds.
    return mix(kWindow, g_accent, 0.30f);
}

COLORREF accent_mid() {
    return RGB(scale_channel(GetRValue(g_accent), 0.70), scale_channel(GetGValue(g_accent), 0.70),
               scale_channel(GetBValue(g_accent), 0.70));
}

COLORREF accent_deep() {
    return RGB(scale_channel(GetRValue(g_accent), 0.27), scale_channel(GetGValue(g_accent), 0.27),
               scale_channel(GetBValue(g_accent), 0.27));
}

COLORREF accent_bright() {
    return RGB(lift_channel(GetRValue(g_accent), 0.25), lift_channel(GetGValue(g_accent), 0.25),
               lift_channel(GetBValue(g_accent), 0.25));
}

COLORREF on_accent() {
    // Rec. 601 luma; bright accents (mint, yellow, light blue) get dark text.
    const int luma = (GetRValue(g_accent) * 299 + GetGValue(g_accent) * 587 + GetBValue(g_accent) * 114) / 1000;
    return luma > 150 ? RGB(0x0B, 0x0D, 0x11) : RGB(0xFF, 0xFF, 0xFF);
}

COLORREF mix(COLORREF a, COLORREF b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    const auto channel = [t](int x, int y) {
        return std::clamp(static_cast<int>(x + (y - x) * t + 0.5f), 0, 255);
    };
    return RGB(channel(GetRValue(a), GetRValue(b)), channel(GetGValue(a), GetGValue(b)),
               channel(GetBValue(a), GetBValue(b)));
}

}  // namespace vermillion::ui::theme
