// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 jw-notes <https://github.com/jw-notes>
// This file is part of FPKGi+. Additional terms under GPLv3 section 7
// and third-party notices: see the NOTICE file.

#include "ui/theme.h"

#include "gfx/font.h"
#include "platform/platform.h"

namespace ui {

using gfx::rgb;

namespace {
ThemeId g_theme = ThemeId::Ember;
}
void set_theme(ThemeId id) {
    g_theme = id;
    gfx::set_pixel_text(id == ThemeId::Arcade);
    gfx::set_square_corners(id == ThemeId::Arcade);
}
bool blink_on() { return (platform::now_ms() / 350) % 2 == 0; }
ThemeId theme_id() { return g_theme; }

namespace {
struct Named { const char* name; const char* label; };
constexpr Named kNames[] = {{"ember", "Ember"}, {"lagoon", "Lagoon"}, {"orchid", "Orchid"}, {"daylight", "Daylight"},
                            {"arcade", "Retro arcade"}};
}  // namespace

ThemeId theme_from_name(const std::string& name) {
    for (int i = 0; i < (int)ThemeId::Count; ++i)
        if (name == kNames[i].name) return (ThemeId)i;
    return ThemeId::Ember;
}
const char* theme_name(ThemeId id) { return kNames[(int)id].name; }
const char* theme_label(ThemeId id) { return kNames[(int)id].label; }

const Theme& theme() {
    // Dark themes are tuned for a television in a dim room: no pure white, no
    // pure black, and a neutral ground that lets the covers carry the colour.
    static const Theme themes[] = {
        // Ember
        {rgb(0x100C0D), rgb(0x1E1617), rgb(0x271D1E), rgb(0x3C2C2C), rgb(0xF7EFEB), rgb(0xBDADA7), rgb(0x8F7E78),
         rgb(0xFF6B3D), rgb(0x1C0B05), rgb(0x3C2C2C), rgb(0xFFE3D6), rgb(0xFF6A86), rgb(0x63D394), rgb(0xFFC650),
         rgb(0x8C2F1A), rgb(0x3A2D2C), rgb(0xF3E8E3)},
        // Lagoon
        {rgb(0x071214), rgb(0x0D2024), rgb(0x13292E), rgb(0x1F4249), rgb(0xE9F5F3), rgb(0x9FBCBA), rgb(0x708F8E),
         rgb(0x2FD1BE), rgb(0x04211D), rgb(0x1F4249), rgb(0xCFFFF7), rgb(0xFF8080), rgb(0x97DF6C), rgb(0xF7C855),
         rgb(0x0F6C78), rgb(0x1D383D), rgb(0xE3F3F1)},
        // Orchid
        {rgb(0x120D1A), rgb(0x20172E), rgb(0x2A1F3D), rgb(0x43315F), rgb(0xF4EEFB), rgb(0xBAABCF), rgb(0x8B7CA2),
         rgb(0xC58BFF), rgb(0x1E0B33), rgb(0x43315F), rgb(0xF1E2FF), rgb(0xFF7590), rgb(0x6FDCA4), rgb(0xFFCB61),
         rgb(0x5D2B90), rgb(0x382A4E), rgb(0xF0E8F9)},
        // Daylight
        {rgb(0xE8E4E1), rgb(0xF8F5F3), rgb(0xFFFFFF), rgb(0xDDD5D0), rgb(0x221A19), rgb(0x5F5350), rgb(0x776965),
         rgb(0xC43A12), rgb(0xFFFFFF), rgb(0xD2C9C4), rgb(0xC43A12), rgb(0xB9203A), rgb(0x187A48), rgb(0x8C5800),
         rgb(0xFFC4A3), rgb(0x3A2D2C), rgb(0xF7EFEB)},
        // Arcade: near-black purple, hot pink, cyan and a yellow cursor.
        {rgb(0x000000), rgb(0x0A0420), rgb(0x0B0624), rgb(0x24105C), rgb(0xFFFFFF), rgb(0x00E5FF), rgb(0x8A7BD0),
         rgb(0xFF2D95), rgb(0xFFFFFF), rgb(0x00E5FF), rgb(0xFFE600), rgb(0xFF4040), rgb(0x39FF14), rgb(0xFF9A00),
         rgb(0x0A0420), rgb(0x24105C), rgb(0xFFFFFF)}};
    return themes[(int)g_theme];
}

}  // namespace ui
