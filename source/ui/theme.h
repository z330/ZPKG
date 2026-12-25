// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 jw-notes <https://github.com/jw-notes>
// This file is part of FPKGi+. Additional terms under GPLv3 section 7
// and third-party notices: see the NOTICE file.

#pragma once
#include <string>

#include "gfx/canvas.h"

namespace ui {

struct Theme {
    gfx::Color bg, bg_top, surface, surface_hi, text, muted, faint, accent, accent_text, divider, focus, error, success,
        warning;
    gfx::Color glow;           // a soft light in the background's top right corner
    gfx::Color key, key_text;  // button prompts
};

// Ember: warm charcoal and orange (the default). Lagoon: deep teal. Orchid:
// violet. Daylight: a light theme. Arcade: a neon cabinet menu, where the
// store is a list to pick from and scanlines cover the screen.
enum class ThemeId { Ember, Lagoon, Orchid, Daylight, Arcade, Count };
void set_theme(ThemeId id);
ThemeId theme_id();
// The name in config.json; an unknown one ("modern", from older builds) is Ember.
ThemeId theme_from_name(const std::string& name);
const char* theme_name(ThemeId id);
const char* theme_label(ThemeId id);
inline bool arcade() { return theme_id() == ThemeId::Arcade; }
// The arcade cursor's blink: on and off about twice a second.
bool blink_on();

const Theme& theme();

}  // namespace ui
