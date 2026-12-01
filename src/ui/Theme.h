#pragma once

// Design tokens. A cool, near-black dark theme kept compact: the top bar and
// the content share one ground, cards lift off it with a slightly lighter fill
// and only a whisper of an outline, and the user's accent colour carries every
// "on" state. Values are px at 96dpi.

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

namespace vermillion::ui::theme {

// ---- Color ---------------------------------------------------------------

inline constexpr COLORREF kWindow    = RGB(0x0D, 0x0F, 0x13);  // content ground
inline constexpr COLORREF kTopbar    = RGB(0x10, 0x12, 0x17);  // navigation bar
inline constexpr COLORREF kSurface   = RGB(0x16, 0x19, 0x1F);  // card
inline constexpr COLORREF kSurfaceHi = RGB(0x1B, 0x1F, 0x26);  // card hover
inline constexpr COLORREF kRaised    = RGB(0x21, 0x25, 0x2D);  // chip / button / input
inline constexpr COLORREF kRaisedHi  = RGB(0x2A, 0x2F, 0x39);  // hover
inline constexpr COLORREF kBorder    = RGB(0x24, 0x28, 0x31);  // card outline
inline constexpr COLORREF kHairline  = RGB(0x21, 0x25, 0x2D);  // 1px separator
inline constexpr COLORREF kRailOn    = RGB(0x1D, 0x21, 0x29);  // selected nav item

inline constexpr COLORREF kText      = RGB(0xEE, 0xF0, 0xF4);
inline constexpr COLORREF kText2     = RGB(0xA4, 0xAA, 0xB5);
inline constexpr COLORREF kMuted     = RGB(0x74, 0x7B, 0x87);
inline constexpr COLORREF kFaint     = RGB(0x56, 0x5C, 0x67);
inline constexpr COLORREF kDisabled  = RGB(0x3C, 0x41, 0x4B);

// Default accent. The user picks their own on the Overlay page, so the UI
// reads accent() rather than this constant; kAccent is only the fallback
// before a config has been applied.
inline constexpr COLORREF kAccent    = RGB(0x4C, 0xA6, 0xFF);
inline constexpr COLORREF kAccentDim = RGB(0x1C, 0x34, 0x4D);

// Live accent, fed from config (OverlayUiSettings::accent_rgb).
void set_accent(COLORREF color);
[[nodiscard]] COLORREF accent();
// The accent sunk toward the window ground: selected segments, filled cells.
[[nodiscard]] COLORREF accent_dim();
// Mid step between accent_dim() and the accent itself.
[[nodiscard]] COLORREF accent_mid();
// The accent sunk almost to the ground.
[[nodiscard]] COLORREF accent_deep();
// The accent lifted toward white, for the top step of a ramp.
[[nodiscard]] COLORREF accent_bright();
// Text colour that reads on an accent fill (dark on light accents).
[[nodiscard]] COLORREF on_accent();

// Linear blend between two colours, t = 0..1.
[[nodiscard]] COLORREF mix(COLORREF a, COLORREF b, float t);

inline constexpr COLORREF kSuccess   = RGB(0x3D, 0xD6, 0x8C);
inline constexpr COLORREF kDanger    = RGB(0xF0, 0x6E, 0x6E);
inline constexpr COLORREF kWarning   = RGB(0xF2, 0xB8, 0x4B);

inline constexpr COLORREF kTrackOff  = RGB(0x2B, 0x30, 0x3A);
inline constexpr COLORREF kKnobOff   = RGB(0xB8, 0xBE, 0xC8);

// Overlay: legibility is carried by a soft dark scrim, never a stroke.
inline constexpr COLORREF kScrim       = RGB(0x08, 0x09, 0x0B);
inline constexpr float    kScrimAlpha  = 0.62f;
inline constexpr float    kPopupAlpha  = 0.72f;
inline constexpr COLORREF kOverlayText = RGB(0xF0, 0xF1, 0xF2);
inline constexpr COLORREF kOverlayDim  = RGB(0x7D, 0x83, 0x8A);
inline constexpr COLORREF kOverlayIdle = RGB(0x7B, 0x80, 0x87);

// ---- Radius --------------------------------------------------------------

inline constexpr float kRadiusChip   = 6.0f;
inline constexpr float kRadiusButton = 7.0f;
inline constexpr float kRadiusRail   = 8.0f;
inline constexpr float kRadiusCard   = 10.0f;
inline constexpr float kRadiusWindow = 12.0f;
inline constexpr float kRadiusPill   = 999.0f;

// ---- Spacing -------------------------------------------------------------

inline constexpr int kSpace1 = 4;
inline constexpr int kSpace2 = 8;
inline constexpr int kSpace3 = 12;
inline constexpr int kSpace4 = 16;
inline constexpr int kSpace5 = 24;
inline constexpr int kSpace6 = 32;

// ---- Metrics -------------------------------------------------------------

inline constexpr int kTitlebarHeight = 50;  // top bar: title, nav icons, window buttons
inline constexpr int kNavItem        = 34;  // one icon button in the top bar
inline constexpr int kRowHeight      = 38;
inline constexpr int kKeybindRow     = 36;
inline constexpr int kToggleWidth    = 34;
inline constexpr int kToggleHeight   = 20;
inline constexpr int kToggleKnob     = 14;
inline constexpr int kContentPadX    = 20;
inline constexpr int kCardPad        = 14;

// Compact module badges on the overlay.
inline constexpr int kOverlayBadgeWidth  = 104;
inline constexpr int kOverlayBadgeHeight = 38;
inline constexpr int kOverlayBadgeGap    = 6;

// ---- Type ----------------------------------------------------------------

inline constexpr float kSizeDisplay = 22.0f;
inline constexpr float kSizePage    = 15.0f;  // page title in the top bar
inline constexpr float kSizeTitle   = 14.0f;
inline constexpr float kSizeHeading = 13.0f;
inline constexpr float kSizeBody    = 12.5f;
inline constexpr float kSizeCaption = 11.0f;
inline constexpr float kSizeSection = 10.0f;
inline constexpr float kSizeTiny    = 9.0f;

// Letter-spacing for the tiny uppercase group labels, in em.
inline constexpr float kTrackSection = 0.12f;
inline constexpr float kTrackOverlay = 0.18f;

}  // namespace vermillion::ui::theme
