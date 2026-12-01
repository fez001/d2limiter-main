// Compact in-game overlay, drawn in Direct2D with real per-pixel alpha.
//
// The legacy path keyed a magic colour out of a GDI bitmap and composited the
// whole overlay at a flat 90% alpha, so nothing could be genuinely translucent
// and an antialiased corner would fringe against the key colour. Here the
// scrim is a true 62% fill, which is what lets the widgets sit softly over the
// game instead of as a uniformly dim layer.

#include "ui/OverlayUi.h"

#include "modules/Modules.h"
#include "ui/Widgets.h"
#include "ui/DestinyIcons.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace vermillion::ui {
namespace {

// Rounded corners on the compact widgets. Small radius: these are little pills,
// not cards.
constexpr float kOverlayRadius = 9.0f;

// Run clock: m:ss.cc under an hour, h:mm:ss over it. Centiseconds rather than
// milliseconds — the last digit of a millisecond readout is unreadable while it
// is moving, and split detection is only tick-accurate anyway.
std::wstring format_run_clock(long long total_ms) {
    const long long ms = std::max<long long>(0, total_ms);
    const long long hours = ms / 3600000;
    const long long minutes = (ms / 60000) % 60;
    const long long seconds = (ms / 1000) % 60;
    const long long centis = (ms / 10) % 100;
    wchar_t buffer[32];
    if (hours > 0) {
        std::swprintf(buffer, 32, L"%lld:%02lld:%02lld", hours, minutes, seconds);
    } else {
        std::swprintf(buffer, 32, L"%lld:%02lld.%02lld", minutes, seconds, centis);
    }
    return buffer;
}

// Signed comparison against the best run, e.g. "-4.2" for four seconds ahead.
std::wstring format_run_delta(long long delta_ms) {
    const wchar_t sign = delta_ms < 0 ? L'-' : L'+';
    const long long ms = delta_ms < 0 ? -delta_ms : delta_ms;
    wchar_t buffer[32];
    if (ms >= 60000) {
        std::swprintf(buffer, 32, L"%c%lld:%02lld", sign, ms / 60000, (ms / 1000) % 60);
    } else {
        std::swprintf(buffer, 32, L"%c%lld.%01lld", sign, ms / 1000, (ms / 100) % 10);
    }
    return buffer;
}

std::wstring format_rate_compact(double bytes_per_second) {
    const double value = std::max(0.0, bytes_per_second);
    wchar_t buffer[32];
    if (value >= 1024.0 * 1024.0) {
        std::swprintf(buffer, 32, L"%.2f", value / (1024.0 * 1024.0));
    } else if (value >= 1024.0) {
        std::swprintf(buffer, 32, L"%.0f", value / 1024.0);
    } else {
        std::swprintf(buffer, 32, L"%.0f", value);
    }
    return buffer;
}

const wchar_t* rate_unit(double bytes_per_second) {
    const double value = std::max(0.0, bytes_per_second);
    if (value >= 1024.0 * 1024.0) {
        return L"M";
    }
    if (value >= 1024.0) {
        return L"K";
    }
    return L"B";
}

// Largest size that fits the box on both axes. Widgets are user-resizable, so
// a fixed cap would stop the text growing with the box — which is exactly what
// a resize is for.
float fit_size(dx::Canvas& canvas, const std::wstring& text, dx::Face face, const RECT& box,
               float height_ratio, int pad_x) {
    const float height = static_cast<float>(box.bottom - box.top);
    const int usable = std::max(8, static_cast<int>(box.right - box.left) - pad_x * 2);
    float size = std::max(8.0f, height * height_ratio);
    for (int guard = 0; guard < 24 && size > 8.0f; ++guard) {
        if (canvas.measure(text, dx::TextStyle{face, size}).cx <= usable) {
            break;
        }
        size -= std::max(1.0f, size * 0.06f);
    }
    return size;
}

void module_glyph(dx::Canvas& canvas, const RECT& bounds, const std::string& name, COLORREF color, float,
                  float alpha = 1.0f) {
    // Destiny symbols from the checked-in SVG collection; preserve their
    // actual silhouettes and interior cutouts, using the overlay's own tint.
    if (name == "PVE") destiny_icons::destiny(canvas,bounds,color,alpha);
    else if (name == "PVP") destiny_icons::crucible(canvas,bounds,color,alpha);
    else if (name == "30k" || name == "30k Slow" || name == "Super 30k") destiny_icons::orbit(canvas,bounds,color,alpha);
    else if (name == "API Block") destiny_icons::engram(canvas,bounds,color,alpha);
    else if (name == "Reconnect") destiny_icons::ghost(canvas,bounds,color,alpha);
    else if (name == "GamePauser" || name == "FpsCap") destiny_icons::stasis(canvas,bounds,color,alpha);
    else if (name == "Load Manipulation") destiny_icons::load(canvas,bounds,color,alpha);
    else if (name == "Weasel") destiny_icons::weasel(canvas,bounds,color,alpha);
    else if (name == "Reinject") destiny_icons::reinject(canvas,bounds,color,alpha);
    else if (name == "WitnessButtons" || name == "Shot7500") destiny_icons::damage(canvas,bounds,color,alpha);
}

}  // namespace

void OverlayWindow::paint_overlay(dx::Canvas& canvas, const RECT& screen) {
    // Independent of the module badges: disabling those must not hide the
    // per-profile swap counter.
    if (swap_counter_visible()) {
        const auto* swap = dynamic_cast<modules::SwapModule*>(manager_.module("Swap"));
        const auto progress = swap->progress();
        const auto box = swap_counter_rect();
        canvas.fill_round(box, theme::kScrim, kOverlayRadius * 1.3f, 1.0f);
        canvas.text(RECT{box.left + 16, box.top + 8, box.right - 16, box.top + 39},
                    progress.active || progress.message.empty()
                        ? std::to_wstring(progress.current) + L"/" + std::to_wstring(progress.target)
                        : std::wstring(L"Swap"),
                    dx::TextStyle{dx::Face::MonoMed, 18.2f, settings_.accent_color});
        wchar_t elapsed[32]{};
        swprintf_s(elapsed, L"%.2fs", progress.elapsed_ms / 1000.0);
        // A swap that stopped early says why instead of its time.
        // Shrunk to fit, so a longer message is never cut off.
        const RECT line{box.left + 16, box.top + 39, box.right - 16, box.bottom - 8};
        const std::wstring bottom = progress.message.empty() ? std::wstring(elapsed) : progress.message;
        const float bottom_size =
            std::min(16.9f, fit_size(canvas, bottom, dx::Face::Mono, RECT{box.left, line.top, box.right, line.top + 30},
                                     0.6f, 16));
        canvas.text(line, bottom, dx::TextStyle{dx::Face::Mono, bottom_size, theme::kText2});
    }
    const bool bare = settings_.transparent_backgrounds;
    const COLORREF accent = settings_.accent_color;

    // Box opacity applies to the panel behind a widget, not to what is written
    // on it: the text stays fully opaque so it never gets harder to read as the
    // background is dialled down.
    const float panel_alpha =
        theme::kScrimAlpha * (std::clamp(settings_.panel_opacity, 0, 100) / 100.0f);
    const auto scrim = [&](const RECT& rect) {
        if (!bare) {
            canvas.fill_round(rect, theme::kScrim, kOverlayRadius, panel_alpha);
        }
    };

    // ---- App badge -------------------------------------------------------
    if (settings_.show_app_icon) {
        const RECT badge = app_badge_box();
        const double s = std::clamp(settings_.app_icon_scale, 0.5, 2.0);
        const int inset = static_cast<int>(std::lround(6.0 * s));
        if (!bare) {
            canvas.fill_ellipse(badge, theme::kScrim, panel_alpha);
        }
        widgets::icon(canvas, RECT{badge.left + inset, badge.top + inset, badge.right - inset, badge.bottom - inset},
                      widgets::Icon::Mark, accent, static_cast<float>(1.8 * s));
    }

    // ---- Timer -----------------------------------------------------------
    if (settings_.show_timer && !module_bar_active()) {
        const RECT rect{settings_.timer_position.x, settings_.timer_position.y,
                        settings_.timer_position.x + std::max(70L, settings_.timer_size.cx),
                        settings_.timer_position.y + std::max(24L, settings_.timer_size.cy)};
        scrim(rect);
        const std::wstring text = timer_text();
        const float size = fit_size(canvas, text, dx::Face::MonoMed, rect, 0.56f, 10);
        canvas.text(rect, text, dx::TextStyle{dx::Face::MonoMed, size, theme::kOverlayText},
                    dx::HAlign::Center, dx::VAlign::Middle);
    }

    // ---- Clears ----------------------------------------------------------
    if (settings_.show_raid_clears || settings_.show_dungeon_clears) {
        const auto snapshot = clear_tracker_.snapshot();
        if (snapshot.configured) {
            const RECT rect{settings_.raid_clears_position.x, settings_.raid_clears_position.y,
                            settings_.raid_clears_position.x +
                                std::max(60L, settings_.raid_clears_size.cx),
                            settings_.raid_clears_position.y +
                                std::max(22L, settings_.raid_clears_size.cy)};
            scrim(rect);

            std::wstring line;
            if (settings_.show_raid_clears) {
                line += snapshot.loading ? L"…"
                        : snapshot.raid_clears >= 0 ? std::to_wstring(snapshot.raid_clears)
                                                    : L"--";
                line += L"R";
            }
            if (settings_.show_dungeon_clears) {
                if (!line.empty()) {
                    line += L"  ";
                }
                line += snapshot.loading ? L"…"
                        : snapshot.dungeon_clears >= 0 ? std::to_wstring(snapshot.dungeon_clears)
                                                       : L"--";
                line += L"D";
            }
            const float size = fit_size(canvas, line, dx::Face::MonoMed, rect, 0.52f, 10);
            canvas.text(rect, line,
                        dx::TextStyle{dx::Face::MonoMed, size, theme::kOverlayText},
                        dx::HAlign::Center, dx::VAlign::Middle);
        }
    }

    // ---- Net monitor -----------------------------------------------------
    if (settings_.show_net_monitor) {
        const RECT rect = net_monitor_rect();
        scrim(rect);

        // One row per monitored port, matching net_rates_ order, with the
        // up/down pair the original readout showed. An aggregate-only readout
        // loses the per-port detail this widget exists for.
        static const wchar_t* const kLabels[3] = {L"3074", L"27K", L"30K"};

        const int pad = 7;
        const int usable = static_cast<int>(rect.bottom - rect.top) - pad * 2;
        const int row_h = std::max(12, usable / 3);

        // Columns: label, then the two rate cells split across what remains.
        const int label_w = std::max(26, static_cast<int>(rect.right - rect.left) / 4);
        const int cell_left = rect.left + pad + label_w;
        const int cell_w = std::max(30, static_cast<int>(rect.right - pad - cell_left) / 2);

        // Size from the row height, then shrink until the widest value still
        // fits its cell. No fixed cap: the widget is user-resizable, so the
        // text has to grow with it.
        std::wstring widest;
        for (const auto& rate : net_rates_) {
            for (double value : {rate.out_rate, rate.in_rate}) {
                const std::wstring candidate = format_rate_compact(value);
                if (candidate.size() > widest.size()) {
                    widest = candidate;
                }
            }
        }
        if (widest.empty()) {
            widest = L"000";
        }
        float number_size = std::max(8.0f, row_h * 0.56f);
        for (int guard = 0; guard < 24 && number_size > 8.0f; ++guard) {
            const int glyph = static_cast<int>(number_size * 0.72f);
            const int avail = cell_w - glyph - 10;
            const int width =
                canvas.measure(widest, dx::TextStyle{dx::Face::Mono, number_size}).cx +
                canvas.measure(L"M", dx::TextStyle{dx::Face::Mono, number_size - 2.5f}).cx;
            if (width <= avail) {
                break;
            }
            number_size -= std::max(1.0f, number_size * 0.06f);
        }
        const float unit_size = std::max(7.0f, number_size - 2.5f);
        const float label_size = std::max(7.5f, number_size - 1.5f);

        for (int i = 0; i < 3; ++i) {
            const int top = rect.top + pad + i * row_h;
            const int bottom = top + row_h;
            const bool live = net_rates_[static_cast<std::size_t>(i)].in_rate > 1.0 ||
                              net_rates_[static_cast<std::size_t>(i)].out_rate > 1.0;

            canvas.text(RECT{rect.left + pad, top, rect.left + pad + label_w, bottom}, kLabels[i],
                        dx::TextStyle{dx::Face::Mono, label_size,
                                      live ? accent : theme::kOverlayDim});

            const auto cell = [&](int left, bool upload, double value) {
                const int cy = (top + bottom) / 2;
                const int glyph = static_cast<int>(number_size * 0.72f);
                widgets::icon(canvas, RECT{left, cy - glyph / 2, left + glyph, cy + glyph / 2},
                              upload ? widgets::Icon::ArrowUp : widgets::Icon::ArrowDown,
                              theme::kOverlayDim, 2.4f);

                const dx::TextStyle number{dx::Face::Mono, number_size,
                                           live ? theme::kOverlayText : theme::kOverlayDim};
                const std::wstring text = format_rate_compact(value);
                const SIZE size = canvas.measure(text, number);
                canvas.text(RECT{left + glyph + 3, top, left + glyph + 3 + size.cx, bottom}, text,
                            number, dx::HAlign::Left, dx::VAlign::Middle);
                canvas.text(RECT{left + glyph + 5 + size.cx, top, left + cell_w, bottom},
                            rate_unit(value),
                            dx::TextStyle{dx::Face::Mono, unit_size, theme::kOverlayDim},
                            dx::HAlign::Left, dx::VAlign::Middle);
            };

            cell(cell_left, true, net_rates_[static_cast<std::size_t>(i)].out_rate);
            cell(cell_left + cell_w, false, net_rates_[static_cast<std::size_t>(i)].in_rate);
        }
    }

    // ---- First-input timer -----------------------------------------------
    // Display only: FirstInputTimer (driven by MainWindow) is the state.
    if (first_input_widget_visible()) {
        const RECT rect = first_input_timer_rect();
        scrim(rect);
        const auto snapshot = first_input_.snapshot();
        const std::wstring text = first_input_timer_text(snapshot);
        const float size = fit_size(canvas, text, dx::Face::MonoMed, rect, 0.56f, 10);
        const bool idle = snapshot.state == run::FirstInputState::Idle ||
                          snapshot.state == run::FirstInputState::Armed;
        canvas.text(rect, text,
                    dx::TextStyle{dx::Face::MonoMed, size,
                                  idle ? theme::kOverlayDim : theme::kOverlayText},
                    dx::HAlign::Center, dx::VAlign::Middle);
    }

    // ---- Run timer -------------------------------------------------------
    if (run_timer_widget_visible()) {
        const RECT rect = run_timer_rect();
        const auto run = run_timer_.snapshot();
        if (run.phase != run::RunPhase::Idle) {
            scrim(rect);
            const int pad = 10;

            // Top line: the clock, big, with the split count beside it.
            const int clock_bottom = rect.top + (rect.bottom - rect.top) * 6 / 10;
            const std::wstring clock = format_run_clock(run.elapsed_ms);
            const bool live = run.phase == run::RunPhase::Running;
            const float clock_size =
                fit_size(canvas, clock, dx::Face::MonoMed,
                         RECT{rect.left + pad, rect.top, rect.right - 46, clock_bottom}, 0.72f, 11);
            canvas.text(RECT{rect.left + pad, rect.top + 2, rect.right - 46, clock_bottom}, clock,
                        dx::TextStyle{dx::Face::MonoMed, clock_size,
                                      live ? theme::kOverlayText : accent},
                        dx::HAlign::Left, dx::VAlign::Middle);

            if (run.split_count > 0) {
                canvas.text(RECT{rect.right - 44, rect.top + 2, rect.right - pad, clock_bottom},
                            L"#" + std::to_wstring(run.split_count),
                            dx::TextStyle{dx::Face::Mono, 10.0f, theme::kOverlayDim},
                            dx::HAlign::Right, dx::VAlign::Middle);
            }

            // Bottom line: what the run is doing, and how it compares.
            std::wstring status;
            COLORREF status_color = theme::kOverlayDim;
            switch (run.phase) {
            case run::RunPhase::Running:
                // No delta until the first split: before then the two runs are
                // not at a comparable point.
                if (run.has_pb && run.split_count > 0) {
                    status = format_run_delta(run.delta_ms);
                    status_color = run.delta_ms <= 0 ? accent : theme::kDanger;
                } else {
                    status = run.has_pb ? L"PB " + format_run_clock(run.pb_ms) : L"no PB yet";
                }
                break;
            case run::RunPhase::Confirming:
                status = L"confirming clear";
                break;
            case run::RunPhase::Finished:
                if (run.is_new_pb) {
                    status = L"NEW PB";
                    status_color = accent;
                } else if (run.has_pb) {
                    status = format_run_delta(run.delta_ms);
                    status_color = run.delta_ms <= 0 ? accent : theme::kDanger;
                } else {
                    status = L"complete";
                }
                break;
            default:
                break;
            }
            canvas.text(RECT{rect.left + pad, clock_bottom - 2, rect.right - pad, rect.bottom - 3},
                        status, dx::TextStyle{dx::Face::Mono, 9.5f, status_color},
                        dx::HAlign::Left, dx::VAlign::Middle);
        }
    }

    // ---- Clear notification ----------------------------------------------
    if (notification_active()) {
        const auto snapshot = clear_tracker_.snapshot();
        const RECT rect{screen.right - 224, screen.bottom - 76, screen.right - 24,
                        screen.bottom - 28};
        if (!bare) {
            canvas.fill_round(rect, theme::kScrim, kOverlayRadius, panel_alpha * 1.15f);
        }
        widgets::status_dot(canvas, rect.left + 15, (rect.top + rect.bottom) / 2, accent, 2.5f);
        canvas.text(RECT{rect.left + 26, rect.top + 8, rect.right - 10, rect.top + 26},
                    snapshot.notification_title,
                    dx::TextStyle{dx::Face::Ui, 11.0f, theme::kOverlayText});
        canvas.text(RECT{rect.left + 26, rect.top + 25, rect.right - 10, rect.bottom - 8},
                    snapshot.notification_time,
                    dx::TextStyle{dx::Face::Mono, 9.0f, theme::kOverlayDim});
    }

    // ---- Module badges ---------------------------------------------------
    if (!settings_.show_modules) {
        return;
    }

    using Item = ModuleBarItem;

    // The bar is permanent: every module keeps its chip (dim when off), so it
    // ignores Icon mode's hide-when-inactive filter. Mirrors
    // visible_module_badge_count.
    const bool bar_style = module_bar_active();
    std::vector<Item> items = bar_style ? module_bar_items() : std::vector<Item>{};
    for (const auto& module : manager_.modules()) {
        if (bar_style) break;
        if (hidden_from_overlay(*module)) {
            continue;
        }
        const bool active = module->activated();
        if (!bar_style && settings_.icon_mode != IconMode::AlwaysShowGlowActive && !active) {
            continue;
        }

        Item item;
        item.active = active;
        item.name = module->name();
        item.label = overlay_module_label(*module);
        if (auto* pve = dynamic_cast<modules::PveModule*>(module.get())) {
            item.upload = pve->outbound() || pve->slow_outbound();
            item.download = pve->inbound() || pve->slow_inbound();
        } else if (auto* pvp = dynamic_cast<modules::PvpModule*>(module.get())) {
            item.upload = pvp->outbound();
            item.download = pvp->inbound();
        }
        if (active) {
            item.active_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(module->active_duration()).count();
        }

        if (settings_.show_badge_directions) {
            if (item.upload && item.download) {
                item.meta = L"↕";
            } else if (item.upload) {
                item.meta = L"↑";
            } else if (item.download) {
                item.meta = L"↓";
            }
        }
        if (settings_.show_badge_seconds && active) {
            const auto seconds = std::max<long long>(1, (item.active_ms + 999) / 1000);
            if (!item.meta.empty()) {
                item.meta += L" ";
            }
            item.meta += std::to_wstring(seconds) + L"s";
        }

        items.push_back(std::move(item));
    }

    if (items.empty()) {
        return;
    }

    // ---- Bar style: compact icons and a shared inline clock ---------------
    if (module_bar_active()) {
        const ModuleBarGeometry g = module_bar_geometry(screen, static_cast<int>(items.size()));
        if (g.visible <= 0) return;
        const float s = static_cast<float>(g.scale);
        const RECT& bar = g.bar;
        if (!bare) {
            const float opacity = std::clamp(settings_.panel_opacity, 0, 100) / 100.0f;
            // Slanted parallel ends, with a symmetric fade into the game.
            const float skew = std::max(1.0f, 12.0f * s);
            const float fade = std::max(1.0f, 6.0f * s);
            const LONG background_bottom = std::min<LONG>(bar.bottom, bar.top + g.pad * 2 + g.icon_height);
            const float height = static_cast<float>(background_bottom - bar.top);
            for (int x = bar.left; x < bar.right; x += 2) {
                const float left_distance = static_cast<float>(x - bar.left) + 1.0f;
                const float right_distance = static_cast<float>(bar.right - x) - 1.0f;
                const float edge = std::clamp(std::min(left_distance, right_distance) / fade, 0.0f, 1.0f);
                const float alpha = edge * edge * (3.0f - 2.0f * edge);
                const LONG top = bar.top + static_cast<LONG>(std::lround(height * std::clamp(1.0f - left_distance / skew, 0.0f, 1.0f)));
                const LONG bottom = bar.top + static_cast<LONG>(std::lround(height * std::clamp(right_distance / skew, 0.0f, 1.0f)));
                if (bottom > top) canvas.fill_rect(RECT{x, top, std::min<LONG>(x + 2, bar.right), bottom},
                                                 theme::kScrim, 0.46f * opacity * alpha);
            }
        }
        const int step = g.chip + g.gap;
        const float stroke = std::max(0.9f, 1.15f * s);
        for (int i = 0; i < g.visible; ++i) {
            const Item& item = items[static_cast<std::size_t>(i)];
            const RECT chip{bar.left + g.lead + i * step, bar.top + g.pad,
                            bar.left + g.lead + i * step + g.chip, bar.top + g.pad + g.icon_height};
            // Every symbol uses the same square, whether or not its arrow is on.
            const int icon_edge = std::max(1, static_cast<int>(std::lround(12.0f * s)));
            const int icon_left = chip.left + static_cast<int>(std::lround(1.0f * s));
            const int icon_top = chip.top + (g.icon_height - icon_edge) / 2;
            const RECT icon{icon_left, icon_top, icon_left + icon_edge, icon_top + icon_edge};
            const COLORREF color = item.active ? accent : RGB(88, 91, 98);
            if (settings_.show_module_icons) {
                if (item.active) {
                    // A bright silhouette halo follows the user's accent; no box
                    // around the icon, and no movement when its state changes.
                    const LONG halo = std::max(1L, static_cast<LONG>(std::lround(s)));
                    for (const POINT offset : {POINT{-halo,0}, POINT{halo,0}, POINT{0,-halo}, POINT{0,halo}, POINT{-halo,-halo}, POINT{halo,-halo}, POINT{-halo,halo}, POINT{halo,halo}}) {
                        RECT glow = icon;
                        OffsetRect(&glow, offset.x, offset.y);
                        module_glyph(canvas, glow, item.name, accent, stroke, 0.24f);
                    }
                }
                module_glyph(canvas, icon, item.name, color, stroke);
            } else {
                canvas.text(chip, item.label, dx::TextStyle{dx::Face::MonoMed, 8.0f * s, color},
                            dx::HAlign::Center, dx::VAlign::Middle);
            }
            if (item.active && (item.upload || item.download)) {
                // Draw clear arrow shapes instead of tiny font glyphs.
                const float right = static_cast<float>(chip.right) - 1.0f * s;
                const float cy = (chip.top + chip.bottom) * 0.5f;
                const float arrow_stroke = std::max(1.2f, 1.45f * s);
                const auto arrow = [&](float cx, bool up) {
                    const float tip = cy + (up ? -5.0f : 5.0f) * s;
                    const float base = cy + (up ? 4.0f : -4.0f) * s;
                    const float shoulder = tip + (up ? 2.5f : -2.5f) * s;
                    const dx::Pt stem[2] = {{cx, base}, {cx, tip}};
                    const dx::Pt head[3] = {{cx - 1.8f * s, shoulder}, {cx, tip}, {cx + 1.8f * s, shoulder}};
                    canvas.polyline(stem, 2, false, RGB(255, 255, 255), arrow_stroke);
                    canvas.polyline(head, 3, false, RGB(255, 255, 255), arrow_stroke);
                };
                if (item.upload && item.download) {
                    arrow(right - 5.3f * s, true);
                    arrow(right - 1.4f * s, false);
                } else {
                    arrow(right - 3.0f * s, item.upload);
                }
            }
            if (item.active && !item.pulse && g.timer_height > 0) {
                const auto seconds = item.active_ms / 1000;
                wchar_t elapsed[32]{};
                if (seconds < 60) swprintf_s(elapsed, L"%llds", seconds);
                else swprintf_s(elapsed, L"%lld:%02lld", seconds / 60, seconds % 60);
                canvas.text(RECT{icon.left - 3, icon.bottom, icon.right + 3, std::min<LONG>(bar.bottom, icon.bottom + g.timer_height)},
                            elapsed, dx::TextStyle{dx::Face::MonoMed, 6.0f * s, RGB(255, 255, 255)},
                            dx::HAlign::Center, dx::VAlign::Middle);
            }
        }
        if (settings_.show_timer) {
            const int timer_left = bar.left + g.lead + g.visible * step + static_cast<int>(3 * s);
            canvas.text(RECT{timer_left, bar.top + g.pad, bar.right - g.lead, bar.top + g.pad + g.icon_height},
                        timer_text(), dx::TextStyle{dx::Face::MonoMed, 11.0f * s, theme::kOverlayText},
                        dx::HAlign::Center, dx::VAlign::Middle);
        }
        return;
    }
    // Placement mirrors modules_bounds, which sizes the layered window.
    const double scale = std::clamp(settings_.icon_scale, 0.5, 2.0);
    const int badge_width = static_cast<int>(std::lround(theme::kOverlayBadgeWidth * scale));
    const int badge_height = static_cast<int>(std::lround(theme::kOverlayBadgeHeight * scale));
    const int gap = static_cast<int>(std::lround(theme::kOverlayBadgeGap * scale));

    const int count = static_cast<int>(items.size());

    int x = 2;
    // The column is centred on the cursor line.
    int y = static_cast<int>(screen.bottom * 0.475) - ((count * badge_height) + (count - 1) * gap) / 2;
    int max_y = screen.bottom - badge_height - 12;
    int max_x = screen.right - badge_width;

    if (settings_.icon_mode == IconMode::PopupWhenActive) {
        x = 8;
        y = std::clamp(y, 70, max_y);
    } else if (settings_.icon_mode == IconMode::ConfinedRegion) {
        x = settings_.active_region.left;
        y = settings_.active_region.top;
        max_x = settings_.active_region.right - badge_width;
        max_y = settings_.active_region.bottom - badge_height;
    }

    int draw_x = x;
    int draw_y = y;
    for (const auto& item : items) {
        const RECT rect{draw_x, draw_y, draw_x + badge_width, draw_y + badge_height};
        if (!bare) {
            canvas.fill_round(rect, theme::kScrim, theme::kRadiusPill, panel_alpha);
        }

        const COLORREF label_color = item.active ? accent : theme::kOverlayIdle;
        const dx::TextStyle label_style{dx::Face::MonoMed, 15.0f * static_cast<float>(scale), label_color};
        const dx::TextStyle meta_style{dx::Face::Mono, 11.0f * static_cast<float>(scale), theme::kOverlayDim};
        // Icons replace the port label, except for the 30k variants, which
        // share one glyph and would be indistinguishable without their name.
        const bool shares_glyph = item.name == "30k Slow" || item.name == "Super 30k";
        const bool glyph = settings_.show_module_icons && !shares_glyph;
        const int glyph_size = static_cast<int>(std::lround(badge_height * 0.6));
        const int label_width = glyph ? glyph_size : static_cast<int>(canvas.measure(item.label, label_style).cx);
        const int meta_width = item.meta.empty() ? 0 : static_cast<int>(canvas.measure(item.meta, meta_style).cx) + 7;
        const int start = rect.left + ((rect.right - rect.left) - (label_width + meta_width)) / 2;
        if (item.active && !item.meta.empty()) {
            widgets::status_dot(canvas, start - 9, (rect.top + rect.bottom) / 2, accent,
                                2.6f * static_cast<float>(scale));
        }
        if (glyph) {
            const int top = (rect.top + rect.bottom - glyph_size) / 2;
            module_glyph(canvas, RECT{start, top, start + glyph_size, top + glyph_size}, item.name, label_color,
                         static_cast<float>(1.4 * scale));
        } else {
            canvas.text(RECT{start, rect.top, start + label_width, rect.bottom}, item.label, label_style,
                        dx::HAlign::Left, dx::VAlign::Middle);
        }
        if (!item.meta.empty()) {
            canvas.text(RECT{start + label_width + 7, rect.top, rect.right, rect.bottom}, item.meta, meta_style,
                        dx::HAlign::Left, dx::VAlign::Middle);
        }

        // Walks down and wraps across. modules_bounds mirrors this exactly;
        // keep the two in step or the layered window is sized wrong.
        draw_y += badge_height + gap;
        if (draw_y > max_y) {
            draw_y = settings_.icon_mode == IconMode::ConfinedRegion ? settings_.active_region.top : 70;
            draw_x += badge_width + gap;
            if (draw_x > max_x) {
                break;
            }
        }
    }
}

}  // namespace vermillion::ui
