#include "ui/Screens.h"

#include "ui/Widgets.h"

namespace vermillion::ui::popup {
namespace {

bool hit(const RECT& rect, POINT point) {
    return point.x >= rect.left && point.x < rect.right && point.y >= rect.top &&
           point.y < rect.bottom;
}

}  // namespace

RECT close_rect(const RECT& client) {
    const int size = 28;
    const int top = (kTitlebar - size) / 2;
    return RECT{client.right - 14 - size, top, client.right - 14, top + size};
}

RECT action_rect(const RECT& client, int slot, int width) {
    // Pages are embedded (no close button of their own), so actions run right
    // to left from the content's right edge.
    const int height = 26;
    const int top = (kTitlebar - height) / 2;
    const int right = client.right - kPad - slot * (width + 8);
    return RECT{right - width, top, right, top + height};
}

RECT body(const RECT& client) {
    return RECT{kPad, 4, client.right - kPad, client.bottom - kPad};
}

RECT body_below_actions(const RECT& client) {
    return RECT{kPad, kTitlebar, client.right - kPad, client.bottom - kPad};
}

bool embedded(HWND hwnd) {
    return hwnd != nullptr && (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) != 0;
}

void shell(dx::Canvas& canvas, const RECT& client, const std::wstring& title, POINT hover,
           bool embedded_view) {
    canvas.clear(theme::kWindow);

    // Embedded: the shell already carries the mark, the title and the window
    // controls, so the view paints content only.
    if (embedded_view) {
        return;
    }

    const RECT mark{18, (kTitlebar - 14) / 2, 32, (kTitlebar - 14) / 2 + 14};
    widgets::icon(canvas, mark, widgets::Icon::Mark, theme::accent());

    canvas.text(RECT{40, 0, client.right - 140, kTitlebar}, title,
                dx::TextStyle{dx::Face::UiSemi, theme::kSizeTitle, theme::kText});

    const RECT close = close_rect(client);
    const bool hovered = hit(close, hover);
    if (hovered) {
        canvas.fill_round(close, theme::kRaised, theme::kRadiusButton);
    }
    const int cx = (close.left + close.right) / 2;
    const int cy = (close.top + close.bottom) / 2;
    widgets::icon(canvas, RECT{cx - 7, cy - 7, cx + 7, cy + 7}, widgets::Icon::Close,
                  hovered ? theme::kText : theme::kText2, 1.8f);
}

RECT card(dx::Canvas& canvas, const RECT& bounds, const std::wstring& label) {
    widgets::card(canvas, bounds);
    if (label.empty()) {
        return RECT{bounds.left, bounds.top + 12, bounds.right, bounds.bottom - 12};
    }
    widgets::section_label(
        canvas, RECT{bounds.left + 16, bounds.top + 14, bounds.right - 16, bounds.top + 28}, label);
    return RECT{bounds.left, bounds.top + 34, bounds.right, bounds.bottom - 10};
}

namespace {

int group_top(const RECT& area, const std::vector<int>& counts, int group, ListMetrics m) {
    int y = area.top;
    for (int i = 0; i < group && i < static_cast<int>(counts.size()); ++i) {
        y += m.label_h + counts[static_cast<std::size_t>(i)] * m.row_h + m.gap;
    }
    return y;
}

}  // namespace

RECT group_label_rect(const RECT& area, const std::vector<int>& counts, int group,
                      ListMetrics metrics) {
    const int y = group_top(area, counts, group, metrics);
    return RECT{area.left + 2, y, area.right - 2, y + metrics.label_h - 6};
}

RECT group_card_rect(const RECT& area, const std::vector<int>& counts, int group,
                     ListMetrics metrics) {
    const int y = group_top(area, counts, group, metrics) + metrics.label_h;
    const int rows = group < static_cast<int>(counts.size()) ? counts[static_cast<std::size_t>(group)] : 0;
    return RECT{area.left, y, area.right, y + rows * metrics.row_h};
}

RECT row_rect(const RECT& area, const std::vector<int>& counts, int group, int row,
              ListMetrics metrics) {
    const RECT card = group_card_rect(area, counts, group, metrics);
    const int top = card.top + row * metrics.row_h;
    return RECT{card.left, top, card.right, top + metrics.row_h};
}

int list_height(const std::vector<int>& counts, ListMetrics metrics) {
    int total = 0;
    for (int n : counts) {
        total += metrics.label_h + n * metrics.row_h + metrics.gap;
    }
    return total > 0 ? total - metrics.gap : 0;
}

void draw_group_cards(dx::Canvas& canvas, const RECT& area, const std::vector<int>& counts,
                      const std::vector<std::wstring>& labels, ListMetrics metrics) {
    for (int g = 0; g < static_cast<int>(counts.size()); ++g) {
        if (g < static_cast<int>(labels.size())) {
            widgets::section_label(canvas, group_label_rect(area, counts, g, metrics),
                                   labels[static_cast<std::size_t>(g)]);
        }
        const RECT card = group_card_rect(area, counts, g, metrics);
        widgets::card(canvas, card);
        for (int r = 1; r < counts[static_cast<std::size_t>(g)]; ++r) {
            const RECT row = row_rect(area, counts, g, r, metrics);
            canvas.hairline(row.left + 16, row.right - 16, row.top);
        }
    }
}

RECT card_body_for_hit(const RECT& bounds) {
    return RECT{bounds.left, bounds.top + 34, bounds.right, bounds.bottom - 10};
}

void footer(dx::Canvas& canvas, const RECT& client, const std::wstring& text, COLORREF color) {
    if (text.empty()) {
        return;
    }
    canvas.text(RECT{kPad, client.bottom - 20, client.right - kPad, client.bottom - 4}, text,
                dx::TextStyle{dx::Face::Ui, theme::kSizeCaption, color}, dx::HAlign::Right);
}

}  // namespace vermillion::ui::popup
