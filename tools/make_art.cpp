// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 jw-notes <https://github.com/jw-notes>
// This file is part of FPKGi+. Additional terms under GPLv3 section 7
// and third-party notices: see the NOTICE file.

// Draws the package's artwork with the app's own renderer:
//   make art   ->  assets/icon0.png (512x512) and assets/pic1.png (1920x1080)
#include <stdio.h>

#include <string>
#include <vector>

#include "gfx/canvas.h"
#include "gfx/font.h"
#include "miniz.h"
#include "ui/widgets.h"

using gfx::Canvas;
using gfx::Face;
using gfx::rgb;

static bool save_png(const std::vector<uint32_t>& px, int w, int h, const std::string& path) {
    std::vector<uint8_t> rgb_bytes((size_t)w * h * 3);
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        rgb_bytes[i * 3] = (px[i] >> 16) & 0xFF;
        rgb_bytes[i * 3 + 1] = (px[i] >> 8) & 0xFF;
        rgb_bytes[i * 3 + 2] = px[i] & 0xFF;
    }
    size_t size = 0;
    void* png = tdefl_write_image_to_png_file_in_memory_ex(rgb_bytes.data(), w, h, 3, &size, 6, MZ_FALSE);
    if (!png) return false;
    FILE* f = fopen(path.c_str(), "wb");
    const bool ok = f && fwrite(png, 1, size, f) == size;
    if (f) fclose(f);
    mz_free(png);
    return ok;
}

static void icon(const std::string& path) {
    const int n = 512;
    std::vector<uint32_t> px((size_t)n * n);
    Canvas c(px.data(), n, n, n, n);
    // Ember, lit from the top left.
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const int d = (x + 2 * y) * 255 / (3 * n);
            px[(size_t)y * n + x] = d < 128 ? gfx::mix(rgb(0xFF9A4D), rgb(0xFF6234), d * 2)
                                            : gfx::mix(rgb(0xFF6234), rgb(0xD92B2B), (d - 128) * 2);
        }
    ui::draw_mark(c, 96, 96, 320, rgb(0xFFF6EF), rgb(0xFFF6EF));
    printf(save_png(px, n, n, path) ? "wrote %s\n" : "FAILED %s\n", path.c_str());
}

static void picture(const std::string& path) {
    const int w = 1920, h = 1080;
    std::vector<uint32_t> px((size_t)w * h);
    Canvas c(px.data(), w, h, w, h);
    ui::compose_splash(c);
    printf(save_png(px, w, h, path) ? "wrote %s\n" : "FAILED %s\n", path.c_str());
}

int main() {
    gfx::set_render_scale(1.f);
    if (!gfx::fonts_init("third_party/fonts")) fprintf(stderr, "fonts missing\n");
    icon("assets/icon0.png");
    picture("assets/pic1.png");
    return 0;
}
