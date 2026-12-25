// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 jw-notes <https://github.com/jw-notes>
// This file is part of FPKGi+. Additional terms under GPLv3 section 7
// and third-party notices: see the NOTICE file.

#include "ui/widgets.h"

#include <math.h>
#include <time.h>

#include <algorithm>

#include "core/log.h"
#include "core/worker.h"
#include "gfx/image_cache.h"
#include "platform/platform.h"
#include "store/downloads.h"
#include "ui/app.h"

namespace ui {

using gfx::Canvas;
using gfx::Color;
using gfx::Face;
using gfx::Rect;
using namespace platform;

static void compose_background(Canvas& c) {
    const Theme& t = theme();
    if (arcade()) {
        c.fill_vgradient({0, 0, c.width(), c.height()}, t.bg_top, t.bg);
        // A faint grid, like the test pattern of an old cabinet.
        const gfx::Color line = gfx::with_alpha(gfx::rgb(0x6A2CFF), 38);
        for (int x = 0; x < c.width(); x += 64) c.fill({x, 0, 2, c.height()}, line);
        for (int y = 0; y < c.height(); y += 64) c.fill({0, y, c.width(), 2}, line);
        return;
    }
    // Top to bottom, with a glow from the top right corner. Dithered: dark
    // gradients show bands on a television otherwise.
    static const int kDither[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
    const int w = c.pixel_width(), h = c.pixel_height();
    uint32_t* px = c.pixels();
    // The colour is worked out once per 8 x 4 block, in 1/16 steps: finer
    // than the dither, so the blocks cannot be seen.
    constexpr int kW = 8, kH = 4;
    std::vector<int> line((size_t)(w / kW + 1) * 3);
    for (int y = 0; y < h; ++y) {
        if (y % kH == 0) {
            const float v = (float)y / h, dy = v * 0.8f;
            for (int b = 0; b * kW < w; ++b) {
                const float dx = 1.f - (float)(b * kW) / w;
                const float g = std::max(0.f, 1.f - (dx * dx + dy * dy) * 1.5f), glow = g * g * 0.42f;
                for (int k = 0; k < 3; ++k) {
                    const float top = (t.bg_top >> (k * 8)) & 255, bottom = (t.bg >> (k * 8)) & 255;
                    const float base = top + (bottom - top) * v, lit = (t.glow >> (k * 8)) & 255;
                    line[(size_t)b * 3 + k] = (int)((base + (lit - base) * glow) * 16);
                }
            }
        }
        const int* dither = kDither + (y & 3) * 4;
        uint32_t* out = px + (size_t)y * w;
        for (int x = 0; x < w; ++x) {
            const int* m = &line[(size_t)(x / kW) * 3];
            const int d = dither[x & 3];
            out[x] = 0xFF000000u | (uint32_t)std::min(255, (m[2] + d) >> 4) << 16 |
                     (uint32_t)std::min(255, (m[1] + d) >> 4) << 8 | (uint32_t)std::min(255, (m[0] + d) >> 4);
        }
    }
}

// A full frame drawn once and copied from then on: millions of pixels.
struct Scene {
    gfx::Image frame;
    std::string made_for;
    template <typename Compose>
    void draw(Canvas& c, const std::string& key, Compose compose) {
        const std::string full = key + "@" + theme_name(theme_id());
        if (made_for != full || frame.w != c.pixel_width()) {
            made_for = full;
            frame.w = c.pixel_width();
            frame.h = c.pixel_height();
            frame.px.resize((size_t)frame.w * frame.h);  // every scene fills all of it
            frame.opaque = true;
            frame.density = c.scale();
            Canvas on(frame.px.data(), frame.w, frame.h, c.width(), c.height());
            const uint64_t from = now_ms();
            compose(on);
            LOG("scene: %s in %d ms", key.size() > 12 ? "cover" : key.c_str(), (int)(now_ms() - from));
        }
        c.draw_image(frame, 0, 0);
    }
};
// One for the plain background, one for whichever other scene is showing.
static Scene g_plain, g_scene;

void draw_background(Canvas& c) { g_plain.draw(c, "plain", compose_background); }

void draw_splash(Canvas& c) { g_scene.draw(c, "splash", compose_splash); }

void draw_cover_background(Canvas& c, const std::string& art, int cover_size) {
    const gfx::Image* img = art.empty() || arcade() ? nullptr : gfx::image_get(art, cover_size, cover_size, gfx::Fit::Cover);
    if (!img || img->w < 16 || img->h < 16) { draw_background(c); return; }
    g_scene.draw(c, art, [img](Canvas& on) {
        draw_background(on);
        // The cover averaged down to a few cells, then spread smoothly.
        constexpr int kN = 8;
        float cell[kN][kN][3] = {};
        for (int cy = 0; cy < kN; ++cy)
            for (int cx = 0; cx < kN; ++cx) {
                const int x0 = cx * img->w / kN, x1 = (cx + 1) * img->w / kN;
                const int y0 = cy * img->h / kN, y1 = (cy + 1) * img->h / kN;
                int n = 0;
                for (int y = y0; y < y1; y += 2)
                    for (int x = x0; x < x1; x += 2, ++n)
                        for (int k = 0; k < 3; ++k) cell[cy][cx][k] += (img->px[(size_t)y * img->w + x] >> (k * 8)) & 255;
                for (int k = 0; k < 3; ++k) cell[cy][cx][k] /= std::max(1, n);
            }
        // Blended in per 8 x 4 block, like the background itself.
        const int w = on.pixel_width(), h = on.pixel_height();
        uint32_t* px = on.pixels();
        const auto ease = [](float f) { return f * f * (3 - 2 * f); };
        constexpr int kW = 8, kH = 4;
        // One value per pixel, a channel at a time: the inner loop below is
        // then plain arithmetic the compiler does several pixels at once.
        std::vector<int> add[3];
        for (auto& channel : add) channel.resize((size_t)w + kW);
        int keep = 256;
        for (int y = 0; y < h; ++y) {
            if (y % kH == 0) {
                const float fy = (float)y / h * (kN - 1), strength = 0.22f - 0.12f * y / h;
                const int r = std::min(kN - 2, (int)fy);
                const float ty = ease(fy - r);
                keep = 256 - (int)(strength * 256);
                for (int b = 0; b * kW < w; ++b) {
                    const float fx = (float)(b * kW) / w * (kN - 1);
                    const int q = std::min(kN - 2, (int)fx);
                    const float tx = ease(fx - q);
                    for (int k = 0; k < 3; ++k) {
                        const float above = cell[r][q][k] + (cell[r][q + 1][k] - cell[r][q][k]) * tx;
                        const float below = cell[r + 1][q][k] + (cell[r + 1][q + 1][k] - cell[r + 1][q][k]) * tx;
                        std::fill_n(&add[k][(size_t)b * kW], kW, (int)((above + (below - above) * ty) * (256 - keep)));
                    }
                }
            }
            uint32_t* __restrict out = px + (size_t)y * w;
            const int *__restrict blue = add[0].data(), *__restrict green = add[1].data(), *__restrict red = add[2].data();
            const int k = keep, shift = y * 13;
            for (int x = 0; x < w; ++x) {
                const int p = (int)out[x], d = ((x * 7 + shift) & 15) << 4;
                const int r = (((p >> 16) & 255) * k + red[x] + d) >> 8;
                const int g = (((p >> 8) & 255) * k + green[x] + d) >> 8;
                const int b = ((p & 255) * k + blue[x] + d) >> 8;
                out[x] = 0xFF000000u | (uint32_t)(r << 16 | g << 8 | b);
            }
        }
    });
}

std::string clock_text() {
    const time_t now = time(nullptr) + utc_offset_seconds();
    tm t{};
    gmtime_r(&now, &t);
    char text[16];
    if (clock_24h()) snprintf(text, sizeof text, "%02d:%02d", t.tm_hour, t.tm_min);
    else snprintf(text, sizeof text, "%d:%02d %s", (t.tm_hour + 11) % 12 + 1, t.tm_min, t.tm_hour < 12 ? "AM" : "PM");
    return text;
}

void draw_mark(Canvas& c, float x, float y, float size, Color stroke, Color tray) {
    const float th = size * 0.19f, l = x + size * 0.12f, r = x + size * 0.88f;
    const float top = y + size * 0.13f, low = y + size * 0.87f;
    c.line(l, top, r, top, th, stroke);
    c.line(r, top, l, y + size * 0.62f, th, stroke);
    c.line(l, low, r, low, th, tray);
}

// The mark is the name's Z. Returns the width.
static int draw_wordmark(Canvas& c, int x, int y, int px, Color mark, Color text) {
    gfx::set_pixel_text(false);  // a logo, the same in every theme
    const int line = gfx::font_metrics(Face::SansBold, px).line_height;
    const float size = px * 0.76f;
    draw_mark(c, x, y + line * 0.5f - size * 0.47f, size, mark, mark);
    const int gap = (int)(size + px * 0.08f), w = gfx::draw_text(c, Face::SansBold, px, x + gap, y, "PKG", text);
    gfx::set_pixel_text(arcade());
    return gap + w;
}

void compose_splash(Canvas& c) {
    const Theme& t = theme();
    compose_background(c);
    // The mark again, huge and faint, running off the right edge.
    const Color faint = gfx::mix(t.bg_top, t.accent, 62);
    draw_mark(c, 1010, -40, 1160, faint, gfx::mix(t.bg_top, t.accent, 100));
    draw_wordmark(c, 160, 380, 170, t.accent, t.text);
    gfx::draw_text(c, Face::Sans, 38, 166, 622, "Your packages, from your own PC.", t.muted);
    gfx::draw_text(c, Face::SansSemiBold, 26, 166, 960, "Built by ZeeO", t.faint);
}

// A download arrow, for the header's count of running downloads.
static void draw_download_icon(Canvas& c, int x, int cy, int size, Color col) {
    const float cx = x + size / 2.f, th = std::max(2.f, size / 9.f);
    c.line(cx, cy - size * 0.42f, cx, cy + size * 0.12f, th, col);
    c.line(cx - size * 0.24f, cy - size * 0.1f, cx, cy + size * 0.14f, th, col);
    c.line(cx + size * 0.24f, cy - size * 0.1f, cx, cy + size * 0.14f, th, col);
    c.line(x + size * 0.12f, cy + size * 0.4f, x + size * 0.88f, cy + size * 0.4f, th, col);
}

void draw_header(Canvas& c, int active) {
    const Theme& t = theme();
    if (!c.visible({0, 0, c.width(), kHeaderH + 10})) return;
    const int name_w = draw_wordmark(c, kMarginX, 40, 42, t.accent, t.text);

    const std::vector<std::string> tabs = tab_names();
    int px = 25, pad = 18;
    const int gap = 6;
    auto measure = [&] {
        int total = 0;
        for (const auto& name : tabs) total += gfx::text_width(Face::SansSemiBold, px, name) + 2 * pad + gap;
        return total - gap;
    };
    int total = measure();
    while (total > 1160 && px > 19) {  // many categories: smaller pills
        --px;
        pad = std::max(10, pad - 1);
        total = measure();
    }
    int x = kMarginX + name_w + 110;
    const int first_x = x;
    const int h = 46, y = 69 - h / 2;
    for (int i = 0; i < (int)tabs.size(); ++i) {
        const int w = gfx::text_width(Face::SansSemiBold, px, tabs[i]) + 2 * pad;
        const bool on = active == i;
        if (on) c.fill_rounded({x + pad, y + h + 2, w - 2 * pad, 5}, 2, t.accent);
        gfx::draw_text(c, Face::SansSemiBold, px, x + pad,
                       y + (h - gfx::font_metrics(Face::SansSemiBold, px).line_height) / 2, tabs[i],
                       on ? t.text : t.muted);
        x += w + gap;
    }
    if (tabs.size() > 1) {
        draw_button_glyph(c, kL1, first_x - 54, y + h / 2, 30);
        draw_button_glyph(c, kR1, x - gap + 14, y + h / 2, 30);
    }

    const std::string clock = clock_text();
    const int cw = gfx::text_width(Face::SansSemiBold, 28, clock);
    int rx = c.width() - kMarginX - cw;
    gfx::draw_text(c, Face::SansSemiBold, 28, rx, 69 - gfx::font_metrics(Face::SansSemiBold, 28).line_height / 2, clock,
                   t.text);
    const int running = store::downloads().active();
    if (running > 0) {
        const std::string n = std::to_string(running);
        const int nw = gfx::text_width(Face::SansBold, 24, n);
        rx -= 40 + nw;
        gfx::draw_text(c, Face::SansBold, 24, rx + 30, 69 - gfx::font_metrics(Face::SansBold, 24).line_height / 2, n,
                       t.accent);
        draw_download_icon(c, rx, 69, 26, t.accent);
    } else if (lib::jobs_in_flight() > 0) {
        draw_spinner(c, rx - 36, 69, 11);
    }
}

int draw_button_glyph(Canvas& c, uint32_t button, int x, int cy, int size) {
    const Theme& t = theme();
    const int r = size / 2;
    const int cx = x + r;
    const Color ring = t.key_text;
    switch (button) {
        case kCross: {
            c.fill_circle(cx, cy, r, t.key);
            const float d = r * 0.42f;
            c.line(cx - d, cy - d, cx + d, cy + d, size / 10.f, gfx::rgb(0x8FB4FF));
            c.line(cx - d, cy + d, cx + d, cy - d, size / 10.f, gfx::rgb(0x8FB4FF));
            return size;
        }
        case kCircle:
            c.fill_circle(cx, cy, r, t.key);
            c.stroke_circle(cx, cy, (int)(r * 0.55f), std::max(2, size / 11), gfx::rgb(0xFF7B88));
            return size;
        case kSquare: {
            c.fill_circle(cx, cy, r, t.key);
            const int s = (int)(r * 0.95f);
            c.stroke_rounded({cx - s / 2, cy - s / 2, s, s}, 2, std::max(2, size / 11), gfx::rgb(0xF5A3D7));
            return size;
        }
        case kTriangle: {
            c.fill_circle(cx, cy, r, t.key);
            const float s = r * 0.55f, th = size / 11.f;
            const Color g = gfx::rgb(0x5FD3B8);
            c.line(cx, cy - s, cx - s * 0.95f, cy + s * 0.65f, th, g);
            c.line(cx - s * 0.95f, cy + s * 0.65f, cx + s * 0.95f, cy + s * 0.65f, th, g);
            c.line(cx + s * 0.95f, cy + s * 0.65f, cx, cy - s, th, g);
            return size;
        }
        default: {
            // Shoulder buttons, Options and the touch pad as labelled keycaps;
            // directions as a small D-pad.
            const char* label = button == kL1 ? "L1" : button == kR1 ? "R1" : button == kL2 ? "L2" : button == kR2 ? "R2"
                              : button == kR3 ? "R3" : button == kOptions ? "OPTIONS" : button == kTouchPad ? "TOUCH PAD"
                              : nullptr;
            if (label) {
                const int px = size * 52 / 100;
                const int w = gfx::text_width(Face::SansBold, px, label) + size * 2 / 3;
                c.fill_rounded({x, cy - r, w, size}, size / 4, t.key);
                gfx::draw_text(c, Face::SansBold, px, x + size / 3, cy - gfx::font_metrics(Face::SansBold, px).line_height / 2,
                               label, t.key_text);
                return w;
            }
            c.fill_circle(cx, cy, r, t.key);
            const int arm = size / 6, len = (int)(r * 0.75f);
            c.fill({cx - arm / 2, cy - len, arm, len * 2}, ring);
            c.fill({cx - len, cy - arm / 2, len * 2, arm}, ring);
            const Color hi = theme().accent;
            if (button & kUp) c.fill({cx - arm / 2, cy - len, arm, len / 2}, hi);
            if (button & kDown) c.fill({cx - arm / 2, cy + len / 2, arm, len / 2}, hi);
            if (button & kLeft) c.fill({cx - len, cy - arm / 2, len / 2, arm}, hi);
            if (button & kRight) c.fill({cx + len / 2, cy - arm / 2, len / 2, arm}, hi);
            return size;
        }
    }
}

static int glyph_width(uint32_t button, int size) {
    const char* label = button == kOptions ? "OPTIONS" : button == kTouchPad ? "TOUCH PAD"
                      : (button == kL1 || button == kR1 || button == kL2 || button == kR2 || button == kR3) ? "L1"
                      : nullptr;
    return label ? gfx::text_width(Face::SansBold, size * 52 / 100, label) + size * 2 / 3 : size;
}

void draw_footer(Canvas& c, const std::vector<Hint>& hints) {
    const Theme& t = theme();
    if (!c.visible({0, kFooterTop, c.width(), c.height() - kFooterTop})) return;
    const int px = 25, size = 38, cy = kFooterTop + 40;
    int x = c.width() - kMarginX;
    // Right-aligned, in the order given (the first hint is rightmost).
    for (const Hint& h : hints) {
        const int lw = gfx::text_width(Face::Sans, px, h.label);
        x -= lw;
        gfx::draw_text(c, Face::Sans, px, x, cy - gfx::font_metrics(Face::Sans, px).line_height / 2, h.label, t.muted);
        x -= glyph_width(h.button, size) + 12;
        draw_button_glyph(c, h.button, x, cy, size);
        x -= 44;
    }
}

void draw_spinner(Canvas& c, int cx, int cy, int radius) {
    const Theme& t = theme();
    const double phase = (now_ms() % 1200) / 1200.0 * 2 * M_PI;
    for (int i = 0; i < 10; ++i) {
        const double a = phase + i * 2 * M_PI / 10;
        const int alpha = 40 + i * 215 / 9;
        c.fill_circle(cx + (int)(cos(a) * radius), cy + (int)(sin(a) * radius), std::max(2, radius / 5),
                      gfx::with_alpha(t.accent, alpha));
    }
}

void draw_loading(Canvas& c, const Rect& area, const std::string& label) {
    const Theme& t = theme();
    const int cy = area.y + area.h / 2 - 30;
    draw_spinner(c, area.x + area.w / 2, cy, 28);
    const int w = gfx::text_width(Face::Sans, kBodyPx, label);
    gfx::draw_text(c, Face::Sans, kBodyPx, area.x + (area.w - w) / 2, cy + 52, label, t.muted);
}

void draw_message(Canvas& c, const Rect& area, const std::string& title, const std::string& body, bool error) {
    const Theme& t = theme();
    const int width = std::min(area.w, 1100);
    const auto lines = gfx::wrap_text(Face::Sans, kBodyPx, body, width, 10);
    const int line_h = gfx::font_metrics(Face::Sans, kBodyPx).line_height + 6;
    const int height = 70 + (int)lines.size() * line_h;
    int y = area.y + (area.h - height) / 2;
    const int tw = gfx::text_width(Face::SansBold, kHeadPx, title);
    gfx::draw_text(c, Face::SansBold, kHeadPx, area.x + (area.w - tw) / 2, y, title, error ? t.error : t.text);
    y += 70;
    for (const auto& line : lines) {
        const int lw = gfx::text_width(Face::Sans, kBodyPx, line);
        gfx::draw_text(c, Face::Sans, kBodyPx, area.x + (area.w - lw) / 2, y, line, t.muted);
        y += line_h;
    }
}

void draw_progress(Canvas& c, const Rect& r, float value, Color color) {
    const Theme& t = theme();
    c.fill_rounded(r, r.h / 2, gfx::with_alpha(t.text, 40));
    const int w = (int)(r.w * std::max(0.f, std::min(1.f, value)));
    if (w > 0) c.fill_rounded({r.x, r.y, std::max(w, r.h), r.h}, r.h / 2, color ? color : t.accent);
}

void draw_scrollbar(Canvas& c, const Rect& track, int first, int visible, int total) {
    if (total <= visible || total <= 0) return;
    const Theme& t = theme();
    c.fill_rounded(track, track.w / 2, gfx::with_alpha(t.text, 30));
    const int h = std::max(track.w * 3, track.h * visible / total);
    const int y = track.y + (int)((int64_t)(track.h - h) * first / std::max(1, total - visible));
    c.fill_rounded({track.x, y, track.w, h}, track.w / 2, gfx::with_alpha(t.text, 140));
}

int chip_width(const std::string& text, int px) { return gfx::text_width(Face::SansSemiBold, px, text) + px; }

int draw_chip(Canvas& c, int x, int y, const std::string& text, Color fg, Color bg, int px) {
    const int w = chip_width(text, px), h = px * 3 / 2 + 4;
    c.fill_rounded({x, y, w, h}, h / 2, bg);
    gfx::draw_text(c, Face::SansSemiBold, px, x + px / 2, y + (h - gfx::font_metrics(Face::SansSemiBold, px).line_height) / 2,
                   text, fg);
    return w;
}

const char* box_label(BoxStyle style) {
    switch (style) {
    case BoxStyle::PS5: return "PS5";
    case BoxStyle::PS1: return "PS1";
    case BoxStyle::PS2: return "PS2";
    case BoxStyle::PS3: return "PS3";
    case BoxStyle::PSP: return "PSP";
    default: return "PS4";
    }
}

void draw_cover(Canvas& c, const Rect& r, const std::string& art, const std::string& title, BoxStyle style) {
    const int radius = std::max(6, r.w / 16);
    const gfx::Image* img = art.empty() ? nullptr : gfx::image_get(art, r.w, r.h, gfx::Fit::Cover);
    // Covers are pictures: their lettering keeps the sans font in every theme
    // (the pixel font does not fit a small card).
    gfx::set_pixel_text(false);
    if (img) {
        c.draw_image_rounded(*img, r.x, r.y, radius);
    } else {
        // A plain card: a colour from the title, with the title on it.
        uint32_t hash = 2166136261u;
        for (char ch : title) hash = (hash ^ (uint8_t)ch) * 16777619u;
        static const Color palette[] = {gfx::rgb(0x7A3B2E), gfx::rgb(0x2F5D62), gfx::rgb(0x5B4378), gfx::rgb(0x6B5A2B),
                                        gfx::rgb(0x34597A), gfx::rgb(0x7A3557), gfx::rgb(0x3F6146), gfx::rgb(0x5A4A45)};
        c.fill_rounded(r, radius, palette[hash % 8]);
        const int px = std::max(14, r.w / 9), pad = r.w / 10;
        gfx::draw_wrapped(c, Face::SansBold, px, r.x + pad, r.y + pad, r.w - 2 * pad, title, gfx::rgb(0xF7F2EF), 4);
        if (!art.empty() && gfx::image_state(art) == gfx::ImageState::Loading)
            draw_spinner(c, r.right() - pad - r.w / 14, r.bottom() - pad - r.w / 14, std::max(8, r.w / 16));
    }
    if (style != BoxStyle::PS4 && r.w >= 120) {
        const int px = std::max(16, r.w / 12), at = r.w / 18;
        draw_chip(c, r.x + at, r.bottom() - at - (px * 3 / 2 + 4), box_label(style), gfx::rgb(0xFFFFFF),
                  gfx::with_alpha(gfx::rgb(0x000000), 190), px);
    }
    gfx::set_pixel_text(arcade());
}

bool ListNav::update(const Input& in, int count, int visible, bool paging) {
    if (count <= 0) return false;
    const int before = index;
    if (in.repeat(kUp)) index = index > 0 ? index - 1 : (in.press(kUp) ? count - 1 : 0);
    if (in.repeat(kDown)) index = index < count - 1 ? index + 1 : (in.press(kDown) ? 0 : count - 1);
    if (paging && in.repeat(kLeft)) index = std::max(0, index - visible);
    if (paging && in.repeat(kRight)) index = std::min(count - 1, index + visible);
    clamp(count, visible);
    return index != before;
}

void ListNav::clamp(int count, int visible) {
    index = std::max(0, std::min(index, count - 1));
    if (index < top) top = index;
    if (index >= top + visible) top = index - visible + 1;
    top = std::max(0, std::min(top, std::max(0, count - visible)));
}

bool GridNav::update(const Input& in, int count, int cols, int visible_rows) {
    if (count <= 0) return false;
    const int before = index;
    if (in.repeat(kLeft) && index % cols > 0) --index;
    if (in.repeat(kRight) && index % cols < cols - 1 && index + 1 < count) ++index;
    if (in.repeat(kUp) && index >= cols) index -= cols;
    if (in.repeat(kDown)) {
        if (index + cols < count) index += cols;
        else if (index / cols < (count - 1) / cols) index = count - 1;  // onto the shorter last row
    }
    // L2 / R2: a page of rows at a time.
    if (in.repeat(kL2)) index = std::max(index % cols, index - cols * visible_rows);
    if (in.repeat(kR2)) index = std::min(count - 1, index + cols * visible_rows);
    clamp(count, cols, visible_rows);
    return index != before;
}

void GridNav::clamp(int count, int cols, int visible_rows) {
    index = std::max(0, std::min(index, count - 1));
    const int row = index / cols;
    if (row < top_row) top_row = row;
    if (row >= top_row + visible_rows) top_row = row - visible_rows + 1;
    top_row = std::max(0, top_row);
}

}  // namespace ui
