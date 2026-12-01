#include "ui/SettingsList.h"

#include "ui/Theme.h"
#include "ui/Widgets.h"

#include <algorithm>

namespace vermillion::ui::settings_list {
namespace {

constexpr int kRowHeight = 38;
constexpr int kCaptionHeight = 30;
constexpr int kGroupHeight = 22;  // label strip above a card
constexpr int kGroupGap = 12;     // space above every group but the first
constexpr int kChipWidth = 100;
constexpr int kButtonWidth = 84;
constexpr int kButtonGap = 6;
constexpr int kSegmentWidth = 78;
constexpr int kSliderLabel = 150;
constexpr int kSliderReadout = 52;

bool inside(const RECT& rect, int x, int y) {
    return x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom;
}

int row_height(const Row& row) {
    if (row.height > 0) {
        return row.height;
    }
    switch (row.kind) {
    case Kind::Group:
        return kGroupHeight;
    case Kind::Caption:
        return kCaptionHeight;
    default:
        return kRowHeight;
    }
}

// Left edge of a row's control, so the label and caption can be clipped to
// stop short of it.
int control_left(const Row& row, const RECT& rect) {
    switch (row.kind) {
    case Kind::Toggle:
    case Kind::Number:
    case Kind::Segmented:
    case Kind::Slider:
        return control_rect(row, rect).left;
    case Kind::Buttons:
        return row.options.empty() ? rect.right - theme::kCardPad
                                   : control_rect(row, rect, static_cast<int>(row.options.size()) - 1).left;
    default:
        return rect.right - theme::kCardPad;
    }
}

}  // namespace

std::vector<RECT> place(const std::vector<Row>& rows, const RECT& area, int scroll, int* content_height) {
    std::vector<RECT> rects;
    rects.reserve(rows.size());
    int y = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].kind == Kind::Group && i > 0) {
            y += kGroupGap;
        }
        const int height = row_height(rows[i]);
        rects.push_back(RECT{area.left, area.top + y - scroll, area.right, area.top + y - scroll + height});
        y += height;
    }
    if (content_height != nullptr) {
        *content_height = y;
    }
    return rects;
}

RECT control_rect(const Row& row, const RECT& rect, int part) {
    const int right = rect.right - theme::kCardPad;
    const int cy = (rect.top + rect.bottom) / 2;
    switch (row.kind) {
    case Kind::Toggle:
        return widgets::toggle_rect(rect, right);
    case Kind::Number:
        return RECT{right - (row.control_width > 0 ? row.control_width : kChipWidth), cy - 12, right, cy + 12};
    case Kind::Segmented: {
        const int count = std::max(1, static_cast<int>(row.options.size()));
        const int width = std::min(static_cast<int>(rect.right - rect.left) / 2, kSegmentWidth * count);
        const RECT box{right - width, cy - 12, right, cy + 12};
        return part >= 0 ? widgets::segment_rect(box, count, part) : box;
    }
    case Kind::Buttons: {
        // Buttons run right to left from the row's edge, in option order
        // reversed, so option 0 is the leftmost.
        const int count = static_cast<int>(row.options.size());
        const int index = std::clamp(part, 0, std::max(0, count - 1));
        const int from_right = count - 1 - index;
        const int b_right = right - from_right * (kButtonWidth + kButtonGap);
        return RECT{b_right - kButtonWidth, cy - 13, b_right, cy + 13};
    }
    case Kind::Slider:
        return RECT{rect.left + kSliderLabel, rect.top, right - kSliderReadout, rect.bottom};
    default:
        return rect;
    }
}

void paint(dx::Canvas& canvas, const std::vector<Row>& rows, const std::vector<RECT>& rects, const RECT& clip,
           POINT cursor, const void* anim_owner) {
    canvas.push_clip(clip);

    // Cards first: each group's card spans the rows up to the next group.
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].kind != Kind::Group) {
            continue;
        }
        std::size_t last = i;
        for (std::size_t j = i + 1; j < rows.size() && rows[j].kind != Kind::Group; ++j) {
            last = j;
        }
        if (last > i) {
            widgets::card(canvas, RECT{rects[i + 1].left, rects[i + 1].top, rects[last].right, rects[last].bottom});
            for (std::size_t j = i + 2; j <= last; ++j) {
                canvas.hairline(rects[j].left + theme::kCardPad, rects[j].right - theme::kCardPad, rects[j].top);
            }
        }
    }

    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Row& row = rows[i];
        const RECT& rect = rects[i];
        if (rect.bottom < clip.top || rect.top > clip.bottom) {
            continue;
        }
        const bool hovered = inside(rect, cursor.x, cursor.y) && !row.disabled;
        // Interactive rows light up softly under the cursor.
        const bool interactive = row.kind != Kind::Group && row.kind != Kind::Caption && row.kind != Kind::Custom;
        if (interactive) {
            const float glow = anim_owner != nullptr
                                   ? widgets::anim::value(anim_owner, 0x100000ull + static_cast<std::uint64_t>(i),
                                                          hovered ? 1.0f : 0.0f, 120.0f)
                                   : (hovered ? 1.0f : 0.0f);
            if (glow > 0.01f) {
                canvas.fill_round(RECT{rect.left + 4, rect.top + 3, rect.right - 4, rect.bottom - 3}, theme::kRaised,
                                  theme::kRadiusButton, 0.55f * glow);
            }
        }

        if (row.kind == Kind::Group) {
            widgets::section_label(canvas, RECT{rect.left + 2, rect.top + 4, rect.right - 2, rect.bottom - 4},
                                   row.label);
            continue;
        }
        if (row.kind == Kind::Caption) {
            canvas.text_wrapped(RECT{rect.left + theme::kCardPad, rect.top + 6, rect.right - theme::kCardPad,
                                     rect.bottom - 4},
                                row.label, dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted});
            continue;
        }
        if (row.kind == Kind::Custom) {
            continue;  // the page draws it
        }

        // Label, then the caption, clipped so neither runs under the control.
        const int text_right = control_left(row, rect) - theme::kSpace3;
        const int left = rect.left + theme::kCardPad;
        const dx::TextStyle label_style{dx::Face::UiMedium, theme::kSizeBody,
                                        row.disabled ? theme::kMuted : theme::kText};
        const SIZE label_size = canvas.measure(row.label, label_style);
        canvas.push_clip(RECT{left, rect.top, std::max(left, text_right), rect.bottom});
        canvas.text(RECT{left, rect.top, left + label_size.cx + 2, rect.bottom}, row.label, label_style,
                    dx::HAlign::Left, dx::VAlign::Middle);
        if (!row.caption.empty()) {
            const int caption_left = left + label_size.cx + theme::kSpace3;
            canvas.text(RECT{caption_left, rect.top, std::max(caption_left, text_right), rect.bottom}, row.caption,
                        dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, theme::kMuted}, dx::HAlign::Left,
                        dx::VAlign::Middle);
        }
        canvas.pop_clip();

        switch (row.kind) {
        case Kind::Toggle: {
            const float t = anim_owner != nullptr
                                ? widgets::anim::value(anim_owner, static_cast<std::uint64_t>(row.id) & 0xFFFFF,
                                                       row.on ? 1.0f : 0.0f, 150.0f)
                                : (row.on ? 1.0f : 0.0f);
            widgets::toggle_at(canvas, control_rect(row, rect), t, hovered, row.disabled);
            break;
        }
        case Kind::Number:
            widgets::chip(canvas, control_rect(row, rect), row.value, row.editing);
            break;
        case Kind::Segmented: {
            const RECT box = control_rect(row, rect);
            const int count = static_cast<int>(row.options.size());
            const int hover = inside(box, cursor.x, cursor.y) ? widgets::segment_hit(box, count, cursor.x, cursor.y)
                                                              : -1;
            widgets::segmented(canvas, box, row.options, row.selected, hover);
            break;
        }
        case Kind::Buttons:
            for (int b = 0; b < static_cast<int>(row.options.size()); ++b) {
                const RECT button = control_rect(row, rect, b);
                const bool primary = b < static_cast<int>(row.option_on.size()) && row.option_on[static_cast<std::size_t>(b)];
                widgets::button(canvas, button, row.options[static_cast<std::size_t>(b)],
                                row.disabled ? widgets::ButtonKind::Disabled
                                : primary    ? widgets::ButtonKind::Primary
                                             : widgets::ButtonKind::Normal,
                                inside(button, cursor.x, cursor.y));
            }
            break;
        case Kind::Slider: {
            const RECT track = control_rect(row, rect);
            widgets::slider(canvas, track, std::clamp(row.fraction, 0.0, 1.0), row.disabled);
            canvas.text(RECT{track.right + 6, rect.top, rect.right - theme::kCardPad, rect.bottom}, row.value,
                        dx::TextStyle{dx::Face::Mono, theme::kSizeCaption, theme::kText2}, dx::HAlign::Right,
                        dx::VAlign::Middle);
            break;
        }
        default:
            break;
        }
    }

    canvas.pop_clip();
}

Hit hit(const std::vector<Row>& rows, const std::vector<RECT>& rects, const RECT& clip, int x, int y) {
    if (!inside(clip, x, y)) {
        return {};
    }
    for (std::size_t i = 0; i < rows.size() && i < rects.size(); ++i) {
        const Row& row = rows[i];
        if (!inside(rects[i], x, y) || row.disabled || row.kind == Kind::Group || row.kind == Kind::Caption) {
            continue;
        }
        Hit result{static_cast<int>(i), -1};
        if (row.kind == Kind::Segmented) {
            const RECT box = control_rect(row, rects[i]);
            if (!inside(box, x, y)) {
                return {};  // only the picker itself responds
            }
            result.part = widgets::segment_hit(box, static_cast<int>(row.options.size()), x, y);
        } else if (row.kind == Kind::Buttons) {
            for (int b = 0; b < static_cast<int>(row.options.size()); ++b) {
                if (inside(control_rect(row, rects[i], b), x, y)) {
                    result.part = b;
                }
            }
            if (result.part < 0) {
                return {};
            }
        } else if (row.kind == Kind::Number || row.kind == Kind::Slider) {
            if (!inside(control_rect(row, rects[i]), x, y) && row.kind == Kind::Slider) {
                return {};
            }
        }
        return result;
    }
    return {};
}

double slider_fraction(const Row& row, const RECT& rect, int x) {
    return widgets::slider_value_at(control_rect(row, rect), x);
}

int max_scroll(int content_height, const RECT& area) {
    return std::max(0, content_height - static_cast<int>(area.bottom - area.top));
}

void paint_scrollbar(dx::Canvas& canvas, const RECT& area, int scroll, int content_height) {
    const int range = max_scroll(content_height, area);
    if (range <= 0) {
        return;
    }
    const int track = area.bottom - area.top;
    const int thumb = std::max(28, track * track / std::max(1, content_height));
    const int top = area.top + static_cast<int>(static_cast<long long>(track - thumb) * scroll / range);
    canvas.fill_round(RECT{area.right + 5, top, area.right + 9, top + thumb}, theme::kRaisedHi, theme::kRadiusPill);
}

}  // namespace vermillion::ui::settings_list
