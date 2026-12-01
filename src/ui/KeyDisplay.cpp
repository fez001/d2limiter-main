// The key display's own layered window. Rendering follows the same shape as
// OverlayWindow::present(): draw into a premultiplied D2D surface, copy it into
// a top-down 32-bit DIB, then move/resize/blit in one UpdateLayeredWindow call
// so a resize can never expose an unpainted frame.

#include "ui/KeyDisplay.h"

#include "ui/Dx.h"
#include "ui/Theme.h"

#include <algorithm>
#include <string>
#include <vector>

namespace vermillion::ui {
namespace {

constexpr wchar_t kClassName[] = L"BobLimtKeyDisplay";
constexpr COLORREF kTransparentKey = RGB(0xFF, 0x00, 0xFF);

using KeyCell = KeyDisplayCell;

// A compact cluster rather than a full keyboard: movement, the neighbouring
// ability keys, the two modifiers, and the mouse buttons. That is what a
// Destiny clip actually needs to show, and it keeps the window small.
constexpr KeyCell kKeys[] = {
    {'Q', L"Q", 0, 0, 1},
    {'W', L"W", 1, 0, 1},
    {'E', L"E", 2, 0, 1},
    {'R', L"R", 3, 0, 1},

    {'A', L"A", 0, 1, 1},
    {'S', L"S", 1, 1, 1},
    {'D', L"D", 2, 1, 1},
    {'F', L"F", 3, 1, 1},

    {VK_LSHIFT, L"SHIFT", 0, 2, 2},
    {VK_LCONTROL, L"CTRL", 2, 2, 2},

    {VK_SPACE, L"SPACE", 0, 3, 4},

    {VK_LBUTTON, L"M1", 0, 4, 2},
    {VK_RBUTTON, L"M2", 2, 4, 2},
};

constexpr int kKeyCount = static_cast<int>(sizeof(kKeys) / sizeof(kKeys[0]));
static_assert(kKeyCount <= 64, "the down-state mask is 64 bits wide");

constexpr int kGridCols = 4;
constexpr int kGridRows = 5;
constexpr int kCellBase = 34;  // keycap edge at 100%
constexpr int kGapBase = 4;
constexpr int kPadBase = 8;

int scaled(int base, int scale) {
    return std::max(1, (base * scale) / 100);
}

// SHIFT and CTRL are reported by the low-level hook as the left/right variants,
// but a user who rebinds to the right-hand key still expects the cap to light.
bool cell_is_down(int vk) {
    switch (vk) {
    case VK_LSHIFT:
        return key_display_key_down(VK_LSHIFT) || key_display_key_down(VK_RSHIFT) ||
               key_display_key_down(VK_SHIFT);
    case VK_LCONTROL:
        return key_display_key_down(VK_LCONTROL) || key_display_key_down(VK_RCONTROL) ||
               key_display_key_down(VK_CONTROL);
    default:
        return key_display_key_down(vk);
    }
}

// A visible key's slot in the packed (gap-free) grid: `key_index` is its
// position in kKeys, `col`/`row`/`span` are where it lands once hidden keys
// are squeezed out. Row grouping and within-row order both come straight from
// kKeys, so keys are never freely reordered — only compacted.
struct PackedCell {
    int key_index;
    int col;
    int row;
    int span;
};

std::vector<PackedCell> pack_visible_keys(unsigned long long mask, int& grid_cols, int& grid_rows) {
    bool row_has_visible[kGridRows] = {};
    for (int i = 0; i < kKeyCount; ++i) {
        if (mask & (1ull << i)) {
            row_has_visible[kKeys[i].row] = true;
        }
    }

    int packed_row_of[kGridRows];
    int next_row = 0;
    for (int r = 0; r < kGridRows; ++r) {
        packed_row_of[r] = row_has_visible[r] ? next_row++ : -1;
    }
    grid_rows = next_row;

    std::vector<PackedCell> out;
    out.reserve(kKeyCount);
    int col_cursor = 0;
    int current_row = -1;
    int row_width[kGridRows] = {};
    for (int i = 0; i < kKeyCount; ++i) {
        const KeyCell& key = kKeys[i];
        if (key.row != current_row) {
            current_row = key.row;
            col_cursor = 0;
        }
        if (!(mask & (1ull << i))) {
            continue;
        }
        out.push_back(PackedCell{i, col_cursor, packed_row_of[key.row], key.span});
        col_cursor += key.span;
        row_width[key.row] = col_cursor;
    }

    grid_cols = 0;
    for (int r = 0; r < kGridRows; ++r) {
        grid_cols = std::max(grid_cols, row_width[r]);
    }
    return out;
}

}  // namespace

std::span<const KeyDisplayCell> key_display_cells() {
    return {kKeys, static_cast<std::size_t>(kKeyCount)};
}

RECT key_display_cell_rect(int index, int scale_percent) {
    const int scale = std::clamp(scale_percent, 50, 200);
    const int cell = scaled(kCellBase, scale);
    const int gap = scaled(kGapBase, scale);
    const int pad = scaled(kPadBase, scale);
    if (index < 0 || index >= kKeyCount) {
        return RECT{0, 0, 0, 0};
    }
    const KeyCell& key = kKeys[index];
    const int left = pad + key.col * (cell + gap);
    const int top = pad + key.row * (cell + gap);
    return RECT{left, top, left + key.span * cell + (key.span - 1) * gap, top + cell};
}

KeyDisplayWindow::~KeyDisplayWindow() {
    destroy();
}

SIZE key_display_size(int scale_percent, unsigned long long visible_mask) {
    const int scale = std::clamp(scale_percent, 50, 200);
    const int cell = scaled(kCellBase, scale);
    const int gap = scaled(kGapBase, scale);
    const int pad = scaled(kPadBase, scale);
    int grid_cols = 0;
    int grid_rows = 0;
    pack_visible_keys(visible_mask, grid_cols, grid_rows);
    const int width = grid_cols > 0 ? grid_cols * cell + (grid_cols - 1) * gap + pad * 2 : pad * 2;
    const int height = grid_rows > 0 ? grid_rows * cell + (grid_rows - 1) * gap + pad * 2 : pad * 2;
    return SIZE{width, height};
}

int key_display_scale_for_width(int width, unsigned long long visible_mask) {
    const int base = key_display_size(100, visible_mask).cx;
    return std::clamp((std::max(1, width) * 100) / base, 50, 200);
}

SIZE KeyDisplayWindow::surface_size() const {
    return key_display_size(settings_.scale, settings_.visible_mask);
}

POINT KeyDisplayWindow::placement_origin() const {
    if (settings_.visibility != KeyDisplayVisibility::CaptureOnly) {
        return settings_.position;
    }

    // Park it clear of every monitor. The window stays visible as far as the
    // window manager is concerned — which is what a capture source needs — but
    // no pixel of it lands on a display.
    const int virtual_right = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    return POINT{virtual_right + 64, GetSystemMetrics(SM_YVIRTUALSCREEN)};
}

bool KeyDisplayWindow::create(HINSTANCE instance) {
    instance_ = instance;

    WNDCLASSW wc{};
    wc.lpfnWndProc = KeyDisplayWindow::window_proc;
    wc.hInstance = instance_;
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    const SIZE size = surface_size();
    const POINT origin = placement_origin();

    // Click-through and never activated: the display is decoration, so it must
    // not steal a click or the foreground from the game.
    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kClassName, L"BobLimt Key Display", WS_POPUP, origin.x, origin.y, size.cx, size.cy,
        nullptr, nullptr, instance_, this);

    if (!hwnd_) {
        return false;
    }

    apply_placement();
    return true;
}

void KeyDisplayWindow::destroy() {
    if (back_dc_) {
        SelectObject(back_dc_, back_old_bitmap_);
        DeleteObject(back_bitmap_);
        DeleteDC(back_dc_);
        back_dc_ = nullptr;
        back_bitmap_ = nullptr;
        back_bits_ = nullptr;
        back_width_ = 0;
        back_height_ = 0;
    }
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    shown_ = false;
    placement_valid_ = false;
}

HWND KeyDisplayWindow::hwnd() const {
    return hwnd_;
}

void KeyDisplayWindow::set_settings(const KeyDisplaySettings& settings) {
    settings_ = settings;
    settings_.scale = std::clamp(settings_.scale, 50, 200);
    settings_.opacity = std::clamp(settings_.opacity, 35, 100);
    apply_placement();
    // Force the next tick to repaint even if no key changed, so a scale or
    // colour edit shows up immediately.
    down_mask_ = ~0ull;
}

void KeyDisplayWindow::apply_placement() {
    if (!hwnd_) {
        return;
    }

    // Capture affinity is per-window and sticky, so it is re-applied whenever
    // the mode changes. WDA_EXCLUDEFROMCAPTURE needs Windows 10 2004; on older
    // builds the call fails and the window simply stays capturable.
    const DWORD affinity = settings_.visibility == KeyDisplayVisibility::HiddenFromCapture
                               ? WDA_EXCLUDEFROMCAPTURE
                               : WDA_NONE;
    SetWindowDisplayAffinity(hwnd_, affinity);

    const SIZE size = surface_size();
    const POINT origin = placement_origin();
    placed_ = RECT{origin.x, origin.y, origin.x + size.cx, origin.y + size.cy};
    placement_valid_ = true;
}

unsigned long long KeyDisplayWindow::sample_keys() const {
    unsigned long long mask = 0;
    for (int i = 0; i < kKeyCount; ++i) {
        if (cell_is_down(kKeys[i].vk)) {
            mask |= 1ull << i;
        }
    }
    return mask;
}

void KeyDisplayWindow::tick(bool active) {
    if (!hwnd_) {
        return;
    }

    const bool want_visible = settings_.enabled && active;

    if (!want_visible) {
        if (shown_) {
            ShowWindow(hwnd_, SW_HIDE);
            shown_ = false;
        }
        return;
    }

    const unsigned long long mask = sample_keys();
    const bool changed = mask != down_mask_;
    down_mask_ = mask;

    if (!shown_ || changed) {
        present();
    }
    if (!shown_) {
        // SW_SHOWNA: show without activating, so the game keeps the foreground.
        ShowWindow(hwnd_, SW_SHOWNA);
        shown_ = true;
    }
}

void KeyDisplayWindow::present() {
    if (!hwnd_) {
        return;
    }
    if (!placement_valid_) {
        apply_placement();
    }

    const SIZE size = surface_size();
    const int width = std::max(1L, size.cx);
    const int height = std::max(1L, size.cy);

    HDC screen_dc = GetDC(nullptr);
    if (!back_dc_ || back_width_ != width || back_height_ != height) {
        if (back_dc_) {
            SelectObject(back_dc_, back_old_bitmap_);
            DeleteObject(back_bitmap_);
            DeleteDC(back_dc_);
        }
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = width;
        bi.bmiHeader.biHeight = -height;  // top-down, required by ULW
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        back_dc_ = CreateCompatibleDC(screen_dc);
        back_bitmap_ = CreateDIBSection(screen_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        back_bits_ = bits;
        back_old_bitmap_ = SelectObject(back_dc_, back_bitmap_);
        back_width_ = width;
        back_height_ = height;
    }

    const RECT surface{0, 0, width, height};

    static HBRUSH transparent = CreateSolidBrush(kTransparentKey);
    FillRect(back_dc_, &surface, transparent);

    const int scale = std::clamp(settings_.scale, 50, 200);
    const int cell = scaled(kCellBase, scale);
    const int gap = scaled(kGapBase, scale);
    const int pad = scaled(kPadBase, scale);
    const float radius = std::max(3.0f, static_cast<float>(cell) * 0.22f);
    const float panel_alpha = static_cast<float>(std::clamp(settings_.opacity, 35, 100)) / 100.0f;
    const COLORREF accent = settings_.accent;

    int packed_cols = 0;
    int packed_rows = 0;
    const std::vector<PackedCell> packed = pack_visible_keys(settings_.visible_mask, packed_cols, packed_rows);

    const auto draw = [&](dx::Canvas& canvas) {
        for (const PackedCell& pc : packed) {
            const KeyCell& key = kKeys[pc.key_index];
            const int left = pad + pc.col * (cell + gap);
            const int top = pad + pc.row * (cell + gap);
            const RECT cap{left, top, left + pc.span * cell + (pc.span - 1) * gap, top + cell};
            const bool down = (down_mask_ & (1ull << pc.key_index)) != 0;

            // Held caps fill with the accent; idle caps are the dark scrim the
            // rest of the overlay uses, so the two read as one system.
            if (down) {
                canvas.fill_round(cap, accent, radius, std::min(1.0f, panel_alpha + 0.25f));
            } else {
                canvas.fill_round(cap, theme::kScrim, radius, panel_alpha * theme::kScrimAlpha);
                canvas.stroke_round(cap, theme::kOverlayIdle, radius, 1.0f, panel_alpha * 0.45f);
            }

            const float text_size = std::max(8.0f, static_cast<float>(cell) * 0.34f);
            canvas.text(cap, key.label,
                        dx::TextStyle{dx::Face::UiSemi, text_size,
                                      down ? theme::kScrim : theme::kOverlayText},
                        dx::HAlign::Center, dx::VAlign::Middle);
        }
    };

    bool drew_with_alpha = false;
    if (dx::init() && back_bits_ != nullptr) {
        dx::AlphaFrame frame;
        if (frame.begin(width, height, surface)) {
            {
                dx::Canvas canvas(frame);
                draw(canvas);
            }
            if (frame.end(back_bits_, width, height, surface)) {
                drew_with_alpha = true;
            }
        }
    }
    if (!drew_with_alpha && dx::init()) {
        // Colour-key fallback: opaque draw, the key colour drops out.
        dx::Canvas canvas(back_dc_, surface);
        if (canvas) {
            draw(canvas);
        }
    }
    GdiFlush();

    POINT dst{placed_.left, placed_.top};
    SIZE window_size{width, height};
    POINT src{0, 0};
    if (drew_with_alpha) {
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(hwnd_, screen_dc, &dst, &window_size, back_dc_, &src, 0, &blend,
                            ULW_ALPHA);
    } else {
        const auto alpha = static_cast<BYTE>((std::clamp(settings_.opacity, 35, 100) * 255) / 100);
        BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, 0};
        UpdateLayeredWindow(hwnd_, screen_dc, &dst, &window_size, back_dc_, &src, kTransparentKey,
                            &blend, ULW_COLORKEY | ULW_ALPHA);
    }

    ReleaseDC(nullptr, screen_dc);
}

LRESULT CALLBACK KeyDisplayWindow::window_proc(HWND hwnd, UINT message, WPARAM wparam,
                                               LPARAM lparam) {
    auto* self = reinterpret_cast<KeyDisplayWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = reinterpret_cast<KeyDisplayWindow*>(create->lpCreateParams);
        if (self) {
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }

    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_DISPLAYCHANGE:
        // A monitor change moves the virtual desktop edge, and CaptureOnly is
        // anchored to it.
        if (self) {
            self->apply_placement();
            self->present();
        }
        return 0;
    case WM_DESTROY:
        if (self) {
            self->hwnd_ = nullptr;
        }
        return 0;
    default:
        break;
    }

    return DefWindowProcW(hwnd, message, wparam, lparam);
}

}  // namespace vermillion::ui
