// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 jw-notes <https://github.com/jw-notes>
// This file is part of FPKGi+. Additional terms under GPLv3 section 7
// and third-party notices: see the NOTICE file.

// The store: one tab per category, a grid of game boxes with the focused
// title's details beside it, the details page, and the Downloads tab.
#include "ui/screens.h"

#include <math.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

#include "core/fs.h"
#include "core/log.h"
#include "core/text.h"
#include "core/worker.h"
#include "gfx/image_cache.h"
#include "net/http.h"
#include "net/url.h"
#include "platform/platform.h"
#include "store/covers.h"
#include "store/service.h"
#include "store/downloads.h"
#include "store/console_downloads.h"
#include "store/installer.h"
#include "store/metadata.h"
#include "store/homebrew_updates.h"
#include "ui/app.h"
#include "ui/overlays.h"
#include "ui/widgets.h"

#ifdef LIB_VERSION
#define LIB_VERSION_STR LIB_VERSION
#else
#define LIB_VERSION_STR "dev"
#endif

namespace ui {
void choose_usb_drive(std::function<void()> selected);
void refresh_catalog();

std::string download_location_name(const std::string& path);  // "Console", "USB drive 0"

using gfx::Canvas;
using gfx::Color;
using gfx::Face;
using gfx::Rect;
using store::Category;
using store::Item;
using namespace platform;

namespace {

// The order of the tabs; empty categories get no tab. PS5 is never shown:
// a PS4 cannot install PS5 packages.
const Category kTabOrder[] = {Category::Games,   Category::Updates,  Category::DLC,    Category::Apps,
                              Category::Homebrew, Category::Emulators, Category::Themes, Category::Demos,
                              Category::PS1,     Category::PS2,      Category::PSP};

// The case a title is drawn in: its list's platform, or PS5 for a PS5
// package found in another list, otherwise PS4.
BoxStyle box_style(const Item& item) {
    switch (item.category) {
    case Category::PS1: return BoxStyle::PS1;
    case Category::PS2: return BoxStyle::PS2;
    case Category::PSP: return BoxStyle::PSP;
    default: return item.ps5 ? BoxStyle::PS5 : BoxStyle::PS4;
    }
}

bool g_loading = false;
std::string g_search;  // shared by every tab
// The Installed tab's "Show" filter: one list (Games, Homebrew...) or, with
// Category::Count, all of them. For this run of the app.
Category g_installed_show = Category::Count;

// Lists whose installed titles the Installed tab shows.
bool installed_tab_list(Category c) {
    return c != Category::Updates && c != Category::DLC && c != Category::Themes && c != Category::PS5;
}

void forget_file_states();

// Queues a download (the primary "Download" action), with a toast.
// The console downloads and installs it, with or without ZPKG open.
void get_item_console(const Item& item) {
    std::string problem;
    app().toast(store::console_download(item, problem) ? "Handing " + item.name + " to the console\xE2\x80\xA6" : problem);
}

void stop_console_download(const std::string& url, const std::string& name) {
    std::string problem;
    app().toast(store::console_download_stop(url, problem) ? "Stopped " + name : problem);
}

std::string console_download_text(const store::ConsoleDownload& d) {
    switch (d.state) {
        case store::ConsoleState::Starting: return "Starting the console's download...";
        case store::ConsoleState::Installing: return "Downloaded, the console is installing it";
        case store::ConsoleState::Failed: return d.message;
        default: break;
    }
    if (!d.done) return "Waiting for the console to download it";
    return "Console downloading " + std::to_string((int)(d.progress() * 100)) + "%  \xC2\xB7  " + lib::format_bytes(d.done) +
           " of " + lib::format_bytes(d.total);
}

// Downloads inside ZPKG, whatever the setting says.
void get_item_here(const Item& item) {
    const auto queue = [item] {
        if (store::downloads().add(item)) app().toast("Downloading " + item.name);
        else app().toast("Could not queue " + item.name + ". Check its download destination.");
    };
    for (const auto& job : store::downloads().snapshot()) {
        if (job.item.url == item.url && (job.state == store::JobState::Paused ||
            job.state == store::JobState::Queued || job.state == store::JobState::Downloading)) {
            queue();
            return;
        }
    }
    auto cat = store::catalog();
    if (cat->config().download_to_usb &&
        !store::resolve_download_destination(cat->config(), store::connected_usb_drives())) {
        choose_usb_drive(queue);
        return;
    }
    queue();
}

// The way chosen in Settings. A download ZPKG already began stays with it.
void get_item_direct(const Item& item) {
    if (const auto* d = store::console_download_of(item.url); d && d->state != store::ConsoleState::Failed) {
        app().toast("The console is already downloading " + item.name + ".");
        return;
    }
    if (!store::catalog()->config().direct_download && !store::downloads().contains(item.url) &&
        store::Downloads::file_state(item) == store::Downloads::FileState::None)
        get_item_console(item);
    else get_item_here(item);
}

std::vector<Category> visible_categories() {
    std::vector<Category> out;
    const auto cat = store::catalog();
    if (!cat->loaded()) return out;
    for (Category c : kTabOrder)
        if (!cat->items(c).empty()) out.push_back(c);
    return out;
}

std::string size_text(uint64_t bytes) { return lib::format_bytes(bytes); }

std::string version_text(const Item& item) {
    std::string v = item.version;
    if (v.empty() || v == "?.??") return "";
    // "01.04" -> "1.04"
    if (v.size() > 1 && v[0] == '0' && v[1] != '.') v = v.substr(1);
    return "v" + v;
}

std::string duration_text(double seconds) {
    if (seconds <= 0 || seconds > 360000) return "";
    const int s = (int)seconds;
    char buf[32];
    if (s >= 3600) snprintf(buf, sizeof buf, "%d h %02d min left", s / 3600, (s % 3600) / 60);
    else if (s >= 60) snprintf(buf, sizeof buf, "%d min left", s / 60);
    else snprintf(buf, sizeof buf, "%d s left", s);
    return buf;
}

// What the console and the download folder say about a title. InstallIssue:
// an install that stalled or failed and still holds its PKG (installer.h).
enum class Status { None, Installed, Installing, InstallIssue, Removing, Downloaded, Partial, Queued, Downloading, Paused };

struct StatusInfo {
    Status status = Status::None;
    float progress = 0;  // for Downloading / Paused
};

std::string item_install_path(const Item& item, const std::vector<store::Job>& jobs);

StatusInfo status_of(const Item& item, const std::vector<store::Job>& jobs) {
    StatusInfo s;
    if (store::app_removal_pending(item)) { s.status = Status::Removing; return s; }
    if (const auto* d = store::console_download_of(item.url); d && d->state != store::ConsoleState::Failed) {
        s.status = d->state == store::ConsoleState::Installing ? Status::Installing : Status::Downloading;
        s.progress = d->progress();
        return s;
    }
    const std::string install_path = item_install_path(item, jobs);
    if (store::installation_uses_file(install_path)) {
        const auto attention = store::installation_progress(install_path).attention;
        // Verified but its task is not released: the title is installed, and
        // is shown so; only the PKG waits (see the Downloads row).
        if (attention != store::InstallAttention::ReleaseStalled) {
            s.status = attention == store::InstallAttention::None ? Status::Installing : Status::InstallIssue;
            return s;
        }
    }
    for (const auto& j : jobs) {
        if (j.item.url != item.url) continue;
        if (j.state == store::JobState::Downloading) {
            s.status = Status::Downloading;
            s.progress = j.total ? (float)((double)j.done / (double)j.total) : 0.f;
            return s;
        }
        if (j.state == store::JobState::Paused) {
            s.status = Status::Paused;
            s.progress = j.total ? (float)((double)j.done / (double)j.total) : 0.f;
            return s;
        }
        if (j.state == store::JobState::Queued) {
            s.status = Status::Queued;
            return s;
        }
    }
    if (store::is_installed(item)) s.status = Status::Installed;
    return s;
}

// The download folder's state is a file check: cached per title, refreshed
// when screens are resumed and downloads finish.
std::map<std::string, store::Downloads::FileState> g_file_states;
store::Downloads::FileState file_state(const Item& item) {
    static uint64_t revision = 0;
    const uint64_t current = store::downloads().revision();
    if (revision != current) { g_file_states.clear(); revision = current; }
    auto found = g_file_states.find(item.url);
    if (found != g_file_states.end()) return found->second;
    const auto s = store::Downloads::file_state(item);
    g_file_states[item.url] = s;
    return s;
}
void forget_file_states() { g_file_states.clear(); }

StatusInfo full_status(const Item& item, const std::vector<store::Job>& jobs) {
    StatusInfo s = status_of(item, jobs);
    if (s.status != Status::None) return s;
    const auto f = file_state(item);
    if (f == store::Downloads::FileState::Complete) s.status = Status::Downloaded;
    else if (f == store::Downloads::FileState::Partial) s.status = Status::Partial;
    return s;
}

const char* status_label(Status s) {
    switch (s) {
        case Status::Installed: return "Installed";
        case Status::Installing: return "Installing";
        case Status::InstallIssue: return "Install needs attention";
        case Status::Removing: return "Removing...";
        case Status::Downloaded: return "Downloaded";
        case Status::Partial: return "Partly downloaded";
        case Status::Queued: return "Queued";
        case Status::Downloading: return "Downloading";
        case Status::Paused: return "Paused";
        default: return "";
    }
}

// One line for a row. Installing and its progress while it runs; Installed
// only once verified; the stalled states say what is kept.
std::string install_progress_text(const store::InstallTaskProgress& progress) {
    switch (progress.attention) {
        case store::InstallAttention::VerificationStalled: return "Downloaded - installation not verified; PKG kept";
        case store::InstallAttention::ReleaseStalled: return "Installed - install task not released; PKG kept";
        case store::InstallAttention::FailedTaskHeld: return "Downloaded - installation failed; task not released; PKG kept";
        default: break;
    }
    if (progress.state == store::InstallTaskState::Complete) return "Installed";
    if (progress.message == "Finalizing installation...") return progress.message;
    if (progress.percent < 0) return progress.state == store::InstallTaskState::Unknown ? "Checking installation..." : "Preparing installation...";
    std::string text = "Installing " + std::to_string(progress.percent) + "%";
    if (progress.total) text += " - " + lib::format_bytes(std::min(progress.done, progress.total)) + " of " + lib::format_bytes(progress.total);
    return text;
}

std::string item_install_path(const Item& item, const std::vector<store::Job>& jobs) {
    const std::string path = store::package_path(item);
    if (store::installation_uses_file(path)) return path;
    for (const auto& job : jobs)
        if (job.item.title_id == item.title_id && store::installation_uses_file(job.path)) return job.path;
    return path;
}

Color status_color(Status s) {
    const Theme& t = theme();
    switch (s) {
        case Status::Installed: return t.success;
        case Status::InstallIssue:
        case Status::Downloaded: return t.warning;
        case Status::Partial: return t.warning;
        case Status::Paused: return t.muted;
        default: return t.accent;
    }
}

// A small round badge on a box's corner: a tick (installed), an arrow
// (downloaded), dots (partly downloaded or queued), pause bars (paused).
void draw_badge(Canvas& c, int cx, int cy, int r, Status s) {
    if (s == Status::None || s == Status::Downloading) return;
    const Color col = status_color(s);
    c.fill_circle(cx, cy, r + 3, gfx::rgb(0x0A0F1C));
    c.fill_circle(cx, cy, r, col);
    const Color ink = gfx::rgb(0x0A0F1C);
    const float th = std::max(2.f, r / 4.f);
    if (s == Status::Installed) {
        c.line(cx - r * 0.45f, cy + r * 0.02f, cx - r * 0.1f, cy + r * 0.38f, th, ink);
        c.line(cx - r * 0.1f, cy + r * 0.38f, cx + r * 0.5f, cy - r * 0.35f, th, ink);
    } else if (s == Status::Downloaded) {
        c.line(cx, cy - r * 0.5f, cx, cy + r * 0.3f, th, ink);
        c.line(cx - r * 0.35f, cy, cx, cy + r * 0.35f, th, ink);
        c.line(cx + r * 0.35f, cy, cx, cy + r * 0.35f, th, ink);
    } else if (s == Status::Paused) {
        c.fill({cx - (int)(r * 0.32f), cy - (int)(r * 0.4f), std::max(2, (int)(r * 0.22f)), (int)(r * 0.8f)}, ink);
        c.fill({cx + (int)(r * 0.1f), cy - (int)(r * 0.4f), std::max(2, (int)(r * 0.22f)), (int)(r * 0.8f)}, ink);
    } else {
        for (int i = -1; i <= 1; ++i) c.fill_circle(cx + (int)(i * r * 0.42f), cy, std::max(2, r / 6), ink);
    }
}

// What can be done about an install that stalled or failed while the console
// still holds its task (store/installer.h). Nothing here deletes the PKG.
void open_install_recovery(const std::string& path, const std::string& name) {
    const auto progress = store::installation_progress(path);
    if (!store::installation_uses_file(path) || progress.attention == store::InstallAttention::None) return;
    const auto report = [](const std::string& message) {
        forget_file_states();
        app().toast(message);
    };
    std::vector<MenuItem> items;
    items.push_back({progress.attention == store::InstallAttention::FailedTaskHeld ? "Try releasing the task again" : "Check again",
                     nullptr, [path, report] {
                         std::string message;
                         store::recheck_installation(path, message);
                         report(message);
                     }, nullptr});
    if (progress.attention == store::InstallAttention::VerificationStalled)
        items.push_back({"Stop waiting", nullptr, [path, name, report] {
            confirm("Stop waiting for " + name + "?",
                    "ZPKG asks the console to release this install task. The title is not marked as installed and the "
                    "PKG is kept, so Install can be tried again.",
                    "Stop waiting", [path, report] {
                        std::string message;
                        store::abandon_installation(path, false, message);
                        report(message);
                    });
        }, nullptr});
    MenuItem forget{"Forget install task", nullptr, [path, name, report] {
        confirm("Forget the install task for " + name + "?",
                "Only after its entry is gone from Notifications > Downloads on the console (removed, or finished there). "
                "ZPKG stops tracking the task and protecting the PKG. The PKG itself is kept.",
                "Forget task", [path, report] {
                    std::string message;
                    store::abandon_installation(path, true, message);
                    report(message);
                });
    }, nullptr};
    forget.destructive = true;
    items.push_back(forget);
    open_menu("Resolve installation", std::move(items), progress.message);
}

// ---- the store tab -----------------------------------------------------------------

constexpr int kBoxW = 198;
constexpr int kColPitch = 218;
constexpr int kRowPitch = 218;
constexpr int kCols = 8;
constexpr int kRows = 3;
constexpr int kGridX = kMarginX;
constexpr int kGridY = 352;
constexpr int kGridW = kContentW;
// The selected title, above the grid.
constexpr Rect kHero{kMarginX - 4, 144, kContentW + 8, 186};

class StoreScreen : public Screen {
public:
    StoreScreen(int tab, Category category, bool installed = false)
        : tab_(tab), category_(category), installed_(installed) { rebuild(); }

    bool fullscreen() const override { return !store::catalog()->loaded(); }
    int tab() const override { return tab_; }
    bool own_background() const override { return true; }
    bool animating() const override { return g_loading; }

    std::vector<Hint> hints() const override {
        return {{kCircle, "Quit"}, {kTouchPad, "Refresh"}, {kTriangle, "Sort & filter"}, {kSquare, "Search"}, {kOptions, "Queue"},
                {kCross, "Open"}};
    }

    void resumed() override {
        forget_file_states();
        store::refresh_installed();
        rebuild();
    }

    void update(const Input& in) override {
        follow_catalog();
        if (in.press(kCircle)) {
            const int running = store::downloads().active();
            confirm("Quit ZPKG?",
                    running ? "Downloads stop now and continue the next time ZPKG is opened. Installs the console "
                              "has started carry on."
                            : "",
                    "Quit", [] { app().quit(); });
            return;
        }
        if (in.press(kTriangle)) {
            open_options_menu(category_, installed_);
            return;
        }
        if (in.press(kTouchPad)) {
            refresh_catalog();
            return;
        }
        if (in.press(kSquare)) {
            open_keyboard("Search by name or title ID", g_search, KeyboardKind::Text, [](const std::string& text) {
                g_search = lib::trim(text);
            });
            return;
        }
        // The Installed tab follows installs and removals as they happen.
        if (installed_ && built_revision_ != store::installed_revision()) rebuild();
        if (order_.empty()) return;
        nav_.update(in, (int)order_.size(), cols(), rows());
        if (arcade()) {  // a list: left and right jump a page
            if (in.repeat(kLeft)) nav_.index = std::max(0, nav_.index - rows());
            if (in.repeat(kRight)) nav_.index = std::min((int)order_.size() - 1, nav_.index + rows());
            nav_.clamp((int)order_.size(), cols(), rows());
        }
        // X opens the title's page, where Download / Install / Pause live.
        if (in.press(kCross)) app().push(make_details_screen(current()));
        // OPTIONS queues a download straight away, so a pile of titles can be
        // sent to the background queue without opening each one.
        else if (in.press(kOptions)) {
            const Item& it = current();
            if (store::is_installed(it)) app().toast(it.name + " is already installed.");
            else if (store::Downloads::file_state(it) == store::Downloads::FileState::Complete)
                app().toast(store::install_local(store::package_path(it), it).message);
            else get_item_direct(it);
        }
    }

    // Moving the cursor within the rows on screen: the tile it left, the one
    // it is on, and the panel.
    bool changed_parts(std::vector<Rect>& parts) override {
        if (arcade() || order_.empty() || drawn_index_ < 0 || drawn_index_ >= (int)order_.size() ||
            drawn_top_ != nav_.top_row) return false;
        if (drawn_index_ == nav_.index) return true;  // nothing moved
        parts.push_back(tile_area(drawn_index_));
        parts.push_back(tile_area(nav_.index));
        parts.push_back(kHero);
        return true;
    }

    void draw(Canvas& c) override {
        const Theme& t = theme();
        follow_catalog();
        const auto cat = store::catalog();
        drawn_index_ = nav_.index;
        drawn_top_ = nav_.top_row;
        focused_url_ = order_.empty() ? "" : current().url;
        draw_background(c);
        if (!cat->loaded()) {
            // Opening: the launch picture carries on until the lists are ready.
            draw_splash(c);
            draw_spinner(c, 184, 742, 18);
            gfx::draw_text(c, Face::Sans, kSmallPx, 224, 742 - gfx::font_metrics(Face::Sans, kSmallPx).line_height / 2,
                           "Reading your lists\xE2\x80\xA6", t.muted);
            return;
        }
        if (cat->total() == 0) {
            std::string body =
                "Start zpkg_server.py on the PC with your packages, then enter the address it shows in Settings > Game server.";
            for (const auto& p : cat->problems()) body += "  " + p + ".";
            draw_message(c, {0, kContentTop, c.width(), kFooterTop - kContentTop}, "No content yet", body);
            return;
        }

        // Top right: how many, in what order, and what is being searched for.
        std::string about = lib::format_count(order_.size()) + (order_.size() == 1 ? " title" : " titles");
        if (installed_ && g_installed_show != Category::Count) about = std::string(store::category_name(g_installed_show)) + "  \xC2\xB7  " + about;
        if (!installed_ && category_ == Category::Homebrew && cat->config().homebrew_category != "All")
            about = cat->config().homebrew_category + "  \xC2\xB7  " + about;
        const int right = kGridX + kGridW;
        const auto right_text = [&](const std::string& text, int y, Color color) {
            gfx::draw_text(c, Face::Sans, kSmallPx, right - gfx::text_width(Face::Sans, kSmallPx, text), y, text, color);
        };
        right_text(about, 166, t.muted);
        right_text(sort_label(), 202, t.faint);
        if (!g_search.empty()) {
            const std::string label = "Search: " + gfx::ellipsize(Face::SansSemiBold, 22, g_search, 260);
            draw_chip(c, right - chip_width(label), 246, label, t.accent_text, t.accent);
        }

        if (order_.empty()) {
            if (installed_ && g_search.empty()) {
                draw_message(c, {kGridX, kGridY, kGridW, kRows * kRowPitch - 80}, "Nothing installed yet",
                             g_installed_show == Category::Count
                                 ? "Games and apps from your content lists appear here once they are installed on the console."
                                 : std::string("No installed titles from ") + store::category_name(g_installed_show) +
                                       ". Change Show in Sort & filter.");
                return;
            }
            draw_message(c, {kGridX, kGridY, kGridW, kRows * kRowPitch - 80}, "Nothing matches",
                         g_search.empty() ? "No titles here in the regions chosen in Options."
                                          : "No title's name or title ID starts with \"" + g_search + "\".");
            return;
        }

        const auto jobs = store::downloads().snapshot();
        if (arcade()) {
            draw_arcade_list(c, jobs);
            draw_hero(c, current(), full_status(current(), jobs));
            return;
        }
        const int first = nav_.top_row * kCols;
        const int last = std::min((int)order_.size(), first + kCols * kRows);
        // Covers of the next rows start loading before they are reached.
        for (int i = last; i < std::min((int)order_.size(), last + kCols * 2); ++i) {
            const Item& it = at(i);
            if (!it.cover_url.empty())
                gfx::image_get(store::cover_source(it), kBoxW, kBoxW, gfx::Fit::Cover);
        }
        Rect focus_rect;
        for (int i = first; i < last; ++i) {
            if (!c.visible(tile_area(i))) continue;
            const Item& it = at(i);
            const int col = (i - first) % kCols, row = (i - first) / kCols;
            const Rect r{kGridX + col * kColPitch, kGridY + row * kRowPitch, kBoxW, kBoxW};
            const bool focused = i == nav_.index;
            if (focused) {
                focus_rect = r;
                continue;  // drawn last, larger, over its neighbours
            }
            draw_tile(c, r, it, full_status(it, jobs), false);
        }
        if (!focus_rect.empty()) {
            const Item& it = current();
            const int grow = 6;
            const Rect r{focus_rect.x - grow, focus_rect.y - grow, focus_rect.w + 2 * grow, focus_rect.h + 2 * grow};
            draw_tile(c, r, it, full_status(it, jobs), true);
        }
        draw_scrollbar(c, {kGridX + kGridW + 24, kGridY, 6, kRows * kRowPitch - 20}, nav_.top_row,
                       kRows, ((int)order_.size() + kCols - 1) / kCols);
        draw_hero(c, current(), full_status(current(), jobs));
    }

private:
    const Item& at(int i) const { return store::catalog()->items(order_[i].first)[order_[i].second]; }
    const Item& current() const { return at(nav_.index); }

    // Everything a tile may draw on: the case enlarged, its glow and its name.
    Rect tile_area(int i) const {
        const int at_col = i % kCols, at_row = i / kCols - nav_.top_row;
        return {kGridX + at_col * kColPitch - 18, kGridY + at_row * kRowPitch - 18, kBoxW + 36, kBoxW + 36};
    }

    std::string sort_label() const {
        const auto& cfg = store::catalog()->config();
        const char* by = cfg.sort == "size" ? "size" : cfg.sort == "region" ? "region" : cfg.sort == "titleid" ? "title ID" : "name";
        return std::string("Sorted by ") + by + (cfg.ascending ? "" : ", reversed");
    }

    // The lists were read again: order_ points into the old ones.
    void follow_catalog() {
        if (built_from_ != store::catalog()) rebuild();
    }

    void rebuild() {
        const auto cat = store::catalog();
        const bool same = built_from_ == cat;
        if (same && nav_.index < (int)order_.size()) focused_url_ = current().url;
        const std::string keep = focused_url_;
        built_from_ = cat;
        if (!same) {
            // Categories, and so tabs, may have come or gone.
            const auto cats = visible_categories();
            const auto mine = std::find(cats.begin(), cats.end(), category_);
            if (installed_) tab_ = (int)cats.size();
            else if (mine != cats.end()) tab_ = (int)(mine - cats.begin());
            else if (!cats.empty()) { category_ = cats[0]; tab_ = 0; }
        }
        order_.clear();
        if (!cat->loaded()) return;
        const auto& cfg = cat->config();
        const std::string q = lib::lower(g_search);
        const auto matches = [&](const Item& it) {
            return q.empty() || lib::icontains(it.name, q) || lib::starts_with(lib::lower(it.title_id), q);
        };
        if (installed_) {
            // Every installed game or app from the lists, once per title ID.
            // Region and homebrew filters do not hide what is on the console.
            // Updates and add-ons belong to their game (its page lists them).
            built_revision_ = store::installed_revision();
            std::set<std::string> seen;
            for (Category c : kTabOrder) {
                if (!installed_tab_list(c)) continue;
                if (g_installed_show != Category::Count && c != g_installed_show) continue;
                const auto& items = cat->items(c);
                for (int i = 0; i < (int)items.size(); ++i) {
                    const Item& it = items[i];
                    if (it.ps5 || it.title_id.empty() || !store::is_installed(it) || !matches(it)) continue;
                    if (seen.insert(it.title_id).second) order_.push_back({c, i});
                }
            }
        } else {
            const auto& items = cat->items(category_);
            for (int i = 0; i < (int)items.size(); ++i) {
                const Item& it = items[i];
                if (category_ == Category::Homebrew && cfg.homebrew_category != "All" &&
                    it.homebrew_category != cfg.homebrew_category) continue;
                if (!store::region_shown(cfg, it.region)) continue;
                if (!matches(it)) continue;
                order_.push_back({category_, i});
            }
        }
        using Ref = std::pair<Category, int>;
        const auto item_of = [&](const Ref& r) -> const Item& { return cat->items(r.first)[r.second]; };
        auto key_less = [&](const Ref& a, const Ref& b) {
            const Item& x = item_of(a);
            const Item& y = item_of(b);
            if (cfg.sort == "size" && x.size != y.size) return x.size < y.size;
            if (cfg.sort == "region" && x.region != y.region) return x.region < y.region;
            if (cfg.sort == "titleid" && x.title_id != y.title_id) return x.title_id < y.title_id;
            const std::string xn = lib::lower(x.name), yn = lib::lower(y.name);
            if (xn != yn) return lib::natural_less(xn, yn);
            return a < b;
        };
        std::stable_sort(order_.begin(), order_.end(), [&](const Ref& a, const Ref& b) {
            return cfg.ascending ? key_less(a, b) : key_less(b, a);
        });
        nav_.index = 0;
        for (int i = 0; i < (int)order_.size(); ++i)
            if (item_of(order_[i]).url == keep) nav_.index = i;
        nav_.top_row = std::max(0, nav_.index / cols() - 1);
        nav_.clamp((int)order_.size(), cols(), rows());
        built_search_ = g_search;
    }

    static constexpr int kListRows = 10;
    static constexpr int kListPitch = 58;
    int cols() const { return arcade() ? 1 : kCols; }
    int rows() const { return arcade() ? kListRows : kRows; }

    // The arcade theme's picker: a double-framed black box of numbered names in
    // the pixel font; the cursor is a solid bar with a blinking arrow.
    void draw_arcade_list(Canvas& c, const std::vector<store::Job>& jobs) {
        const Theme& t = theme();
        const int x = kGridX, w = kGridW, y0 = kGridY - 12, h = kListRows * kListPitch + 28;
        c.fill({x, y0, w, h}, gfx::rgb(0x000000));
        c.stroke_rounded({x, y0, w, h}, 0, 4, t.divider);
        c.stroke_rounded({x + 8, y0 + 8, w - 16, h - 16}, 0, 2, t.accent);
        const int first = nav_.top_row, last = std::min((int)order_.size(), first + kListRows);
        const int line = gfx::font_metrics(Face::Pixel, 24).line_height;
        const int small = gfx::font_metrics(Face::Pixel, 16).line_height;
        for (int i = first; i < last; ++i) {
            const Item& it = at(i);
            const bool on = i == nav_.index;
            const Rect row{x + 14, y0 + 14 + (i - first) * kListPitch, w - 28, kListPitch - 4};
            if (on) c.fill(row, t.accent);
            const int ty = row.y + (row.h - line) / 2;
            if (on && blink_on()) gfx::draw_text(c, Face::Pixel, 24, row.x + 12, ty, ">", t.focus);
            char number[16];
            snprintf(number, sizeof number, "%03d", i + 1);
            gfx::draw_text(c, Face::Pixel, 24, row.x + 48, ty, number, on ? t.focus : t.faint);
            const StatusInfo s = full_status(it, jobs);
            std::string right = size_text(it.size);
            if (s.status == Status::Downloading) right = std::to_string((int)lround(s.progress * 100)) + "%";
            else if (s.status != Status::None) right = status_label(s.status);
            for (char& ch : right) ch = ch >= 'a' && ch <= 'z' ? (char)(ch - 32) : ch;
            const int rw = gfx::text_width(Face::Pixel, 16, right);
            gfx::draw_text(c, Face::Pixel, 16, row.right() - 16 - rw, row.y + (row.h - small) / 2, right,
                           on ? t.accent_text : s.status != Status::None ? status_color(s.status) : t.muted);
            std::string name = it.name;
            for (char& ch : name) ch = ch >= 'a' && ch <= 'z' ? (char)(ch - 32) : ch;
            gfx::draw_text(c, Face::Pixel, 24, row.x + 144, ty,
                           gfx::ellipsize(Face::Pixel, 24, name, row.w - 144 - rw - 40), on ? t.accent_text : t.text);
        }
        draw_scrollbar(c, {kGridX + kGridW + 24, y0, 6, h}, nav_.top_row, kListRows, (int)order_.size());
    }

    void draw_tile(Canvas& c, const Rect& r, const Item& it, const StatusInfo& s, bool focused) {
        if (focused) c.stroke_rounded({r.x - 8, r.y - 8, r.w + 16, r.h + 16}, r.w / 16 + 8, 4, theme().focus);
        draw_cover(c, r, store::cover_source(it), it.name, box_style(it));
        draw_badge(c, r.right() - 24, r.y + 24, 14, s.status);
        if (s.status == Status::Downloading || s.status == Status::Queued) {
            const Rect bar{r.x + 14, r.bottom() - 22, r.w - 28, 8};
            c.fill_rounded({bar.x - 4, bar.y - 4, bar.w + 8, bar.h + 8}, 8, gfx::with_alpha(gfx::rgb(0x000000), 170));
            draw_progress(c, bar, s.progress);
        }
    }

    // The selected title: its name large, its facts, and where it stands.
    void draw_hero(Canvas& c, const Item& it, const StatusInfo& s) {
        const Theme& t = theme();
        if (!c.visible(kHero)) return;
        const int x = kGridX, w = kGridW - 360;
        const int px = 50;
        gfx::draw_text(c, Face::SansBold, px, x, 146, gfx::ellipsize(Face::SansBold, px, it.name, w), t.text);
        int cx = x;
        const Color chip_bg = gfx::with_alpha(t.text, 30);
        const auto chip = [&](const std::string& text) {
            if (!text.empty()) cx += draw_chip(c, cx, 226, text, t.text, chip_bg) + 10;
        };
        chip(size_text(it.size));
        chip(version_text(it));
        chip(it.region);
        if (!it.min_fw.empty() && it.min_fw != "?.??") chip("FW " + it.min_fw + "+");
        gfx::draw_text(c, Face::Sans, kSmallPx, cx + 8, 229, it.title_id, t.faint);
        int lx = x;
        const int ly = 282;
        if (s.status != Status::None) {
            std::string label = status_label(s.status);
            if (s.status == Status::Downloading) label += " " + std::to_string((int)lround(s.progress * 100)) + "%";
            c.fill_circle(lx + 8, ly + 16, 7, status_color(s.status));
            lx += 26 + gfx::draw_text(c, Face::SansSemiBold, kSmallPx, lx + 26, ly, label, status_color(s.status)) + 24;
        } else {
            lx += gfx::draw_text(c, Face::Sans, kSmallPx, lx, ly, "Not installed", t.faint) + 24;
        }
        const bool homebrew = it.category == Category::Homebrew;
        const std::string date = homebrew ? it.latest_release_date : it.release_date;
        std::string note = homebrew && !it.description.empty() ? it.description : date.empty() ? "" : "Released " + date;
        for (char& ch : note) if (ch == '\n') ch = ' ';
        gfx::draw_text(c, Face::Sans, kSmallPx, lx, ly, gfx::ellipsize(Face::Sans, kSmallPx, note, x + w - lx), t.muted);
    }

    int drawn_index_ = -1, drawn_top_ = -1;
    std::shared_ptr<store::Catalog> built_from_;  // what order_ points into
    std::string focused_url_;                     // kept across a refresh
    int tab_;
    Category category_;
    bool installed_ = false;  // the Installed tab: installed titles of every category
    uint64_t built_revision_ = 0;
    std::vector<std::pair<Category, int>> order_;  // (list, index in it)
    GridNav nav_;
    std::string built_search_;

public:
    // A search typed in another tab, or options changed: rebuild on the next frame.
    void check_stale() {
        if (built_search_ != g_search) rebuild();
    }
};

// "9.00" -> "9.00+" (that firmware or later); "" when not known.
std::string firmware_text(std::string fw) {
    fw = lib::trim(fw);
    if (fw.empty() || fw == "?.??") return "";
    return fw.back() == '+' ? fw : fw + "+";
}

// ---- screenshots and trailers (from the PlayStation Store) ---------------------

// A play symbol: a disc with a triangle, over a trailer's picture.
void draw_play_symbol(Canvas& c, int cx, int cy, int radius) {
    c.fill_circle(cx, cy, radius, gfx::with_alpha(gfx::rgb(0x000000), 150));
    c.stroke_circle(cx, cy, radius, std::max(2, radius / 12), gfx::rgb(0xFFFFFF));
    const int h = radius * 9 / 10, left = cx - radius * 3 / 10;
    for (int dy = -h / 2; dy <= h / 2; ++dy) {
        const int len = (h / 2 - std::abs(dy)) * 9 / 5;
        if (len > 0) c.fill({left, cy + dy, len, 1}, gfx::rgb(0xFFFFFF));
    }
}

std::string clock_text(uint64_t ms) {
    const uint64_t s = ms / 1000;
    char text[32];
    if (s >= 3600) snprintf(text, sizeof text, "%d:%02d:%02d", (int)(s / 3600), (int)(s / 60 % 60), (int)(s % 60));
    else snprintf(text, sizeof text, "%d:%02d", (int)(s / 60), (int)(s % 60));
    return text;
}

// A trailer, full screen. The picture shows while it loads; the controls
// show for a few seconds after a button is pressed.
class TrailerScreen : public Screen {
public:
    // Streamed: the trailer's HLS stream, from the store's video servers.
    TrailerScreen(const Item::Trailer& trailer, std::string title)
        : url_(trailer.url), poster_(trailer.poster), title_(std::move(title)) {}
    ~TrailerScreen() override { platform::movie_close(); }
    bool fullscreen() const override { return true; }
    bool own_background() const override { return true; }
    bool animating() const override { return true; }
    std::vector<Hint> hints() const override {
        if (!problem_.empty()) return {{kCircle, "Back"}};
        return {{kCircle, "Back"}, {kLeft | kRight, "Tap: 10 s, hold: scrub"}, {kCross, paused_ ? "Play" : "Pause"}};
    }

    void update(const Input& in) override {
        const uint64_t now = now_ms();
        if (!opened_) {
            opened_ = true;
            started_at_ = now;
            if (!platform::movie_open(url_, problem_)) LOG("trailer: %s", problem_.c_str());
        }
        if (in.press(kCircle)) { app().pop(); return; }
        if (!problem_.empty()) return;
        if (in.press(kCross)) {
            paused_ = !paused_;
            platform::movie_pause(paused_);
            show_controls();
        }
        scrub(in, now);
        if (in.press(kOptions) || in.press(kUp) || in.press(kDown)) show_controls();
        // The end, the stream failing once it had started, or the player torn
        // down while the app was on the home screen (even when paused).
        if (playing_ && !holding_ && !platform::movie_active()) { app().pop(); return; }
        // Failed before a picture came: say so.
        if (!playing_ && opened_ && problem_.empty() && !platform::movie_active()) {
            problem_ = platform::movie_problem();
            if (problem_.empty()) problem_ = "The trailer could not be played.";
            platform::movie_close();
        }
        if (!playing_ && now - started_at_ > 30000) {
            problem_ = "The trailer did not start. Check the network connection and try again.";
            platform::movie_close();
        }
    }

    void draw(Canvas& c) override {
        const Theme& t = theme();
        bool frame = false;
        if (problem_.empty() && opened_) frame = platform::movie_draw(c.pixels(), c.pixel_width(), c.pixel_height());
        if (frame && !playing_) { playing_ = true; show_controls(); }
        if (!frame && !playing_) {
            c.fill({0, 0, c.width(), c.height()}, gfx::rgb(0x000000));
            const gfx::Image* picture = poster_.empty() ? nullptr : gfx::image_get(store::screenshot_source(poster_), c.width(), c.height());
            if (picture) c.draw_image(*picture, (c.width() - picture->lw()) / 2, (c.height() - picture->lh()) / 2, 110);
            if (problem_.empty()) {
                draw_spinner(c, c.width() / 2, c.height() / 2, 40);
                const std::string text = "Loading trailer...";
                gfx::draw_text(c, Face::Sans, kBodyPx, (c.width() - gfx::text_width(Face::Sans, kBodyPx, text)) / 2,
                               c.height() / 2 + 70, text, t.text);
            } else {
                const int w = gfx::text_width(Face::Sans, kBodyPx, problem_);
                gfx::draw_text(c, Face::Sans, kBodyPx, std::max(kMarginX, (c.width() - w) / 2), c.height() / 2 - 20, problem_, t.text);
            }
        }
        if (!problem_.empty() || !playing_ || paused_ || holding_ || now_ms() < controls_until_) {
            c.fill_vgradient({0, 0, c.width(), 170}, gfx::with_alpha(gfx::rgb(0x000000), 200), gfx::with_alpha(gfx::rgb(0x000000), 0));
            gfx::draw_text(c, Face::SansBold, 36, kMarginX, 56, gfx::ellipsize(Face::SansBold, 36, title_, c.width() - 2 * kMarginX),
                           gfx::rgb(0xFFFFFF));
            if (playing_) draw_scrub_bar(c);
            draw_footer(c, hints());
        }
    }

private:
    std::string url_, poster_, title_, problem_;
    bool opened_ = false, playing_ = false, paused_ = false;
    uint64_t started_at_ = 0, controls_until_ = 0;
    // Left or right held: a tap skips 10 s; a hold scrubs, faster the longer
    // it is held, and the trailer jumps there on release.
    bool holding_ = false, scrubbing_ = false;
    int hold_dir_ = 0;
    uint64_t hold_since_ = 0, last_tick_ = 0;
    double target_ms_ = 0;
    // Just after a jump the player still reports the old time for a moment:
    // the bar keeps showing where it is going.
    double pending_ms_ = -1;
    uint64_t pending_until_ = 0;

    void show_controls() { controls_until_ = now_ms() + 3000; }

    double shown_position() const {
        if (holding_ && scrubbing_) return target_ms_;
        if (pending_ms_ >= 0 && now_ms() < pending_until_) return pending_ms_;
        return (double)platform::movie_position_ms();
    }

    void jump(double ms) {
        const double length = (double)platform::movie_duration_ms();
        ms = std::max(0.0, length > 0 ? std::min(ms, length - 500) : ms);
        platform::movie_seek((uint64_t)ms);
        pending_ms_ = ms;
        pending_until_ = now_ms() + 1500;
    }

    void scrub(const Input& in, uint64_t now) {
        const int dir = in.down(kRight) ? 1 : in.down(kLeft) ? -1 : 0;
        if (!playing_) return;
        if (dir != 0 && (!holding_ || dir == hold_dir_)) {
            if (!holding_) {
                holding_ = true;
                scrubbing_ = false;
                hold_dir_ = dir;
                hold_since_ = last_tick_ = now;
                target_ms_ = shown_position();
            } else if (now - hold_since_ >= 350) {
                // 8 s of trailer per second at first, rising to 40.
                scrubbing_ = true;
                const double held = (double)(now - hold_since_ - 350) / 1000.0;
                const double rate = std::min(40.0, 8.0 + held * 16.0) * 1000.0;
                const double length = (double)platform::movie_duration_ms();
                target_ms_ += hold_dir_ * rate * (double)(now - last_tick_) / 1000.0;
                target_ms_ = std::max(0.0, length > 0 ? std::min(target_ms_, length) : target_ms_);
            }
            last_tick_ = now;
            show_controls();
            return;
        }
        if (holding_) {
            if (scrubbing_) jump(target_ms_);
            else jump(shown_position() + hold_dir_ * 10000.0);
            holding_ = scrubbing_ = false;
            show_controls();
        }
    }

    void draw_scrub_bar(Canvas& c) {
        const Theme& t = theme();
        const double length = (double)platform::movie_duration_ms();
        const double at = shown_position();
        const int y = kFooterTop - 64;
        const std::string left = clock_text((uint64_t)at) + (paused_ ? "  (paused)" : "");
        const std::string right = length > 0 ? clock_text((uint64_t)length) : "";
        const int tw = std::max(gfx::text_width(Face::Sans, kSmallPx, "0:00:00"), gfx::text_width(Face::Sans, kSmallPx, left));
        const int line = gfx::font_metrics(Face::Sans, kSmallPx).line_height;
        c.fill_vgradient({0, y - 70, c.width(), c.height() - y + 70}, gfx::with_alpha(gfx::rgb(0x000000), 0),
                         gfx::with_alpha(gfx::rgb(0x000000), 170));
        gfx::draw_text(c, Face::Sans, kSmallPx, kMarginX, y - line / 2, left, gfx::rgb(0xFFFFFF));
        if (!right.empty())
            gfx::draw_text(c, Face::Sans, kSmallPx, c.width() - kMarginX - gfx::text_width(Face::Sans, kSmallPx, right), y - line / 2,
                           right, gfx::rgb(0xFFFFFF));
        const int x0 = kMarginX + tw + 32, x1 = c.width() - kMarginX - gfx::text_width(Face::Sans, kSmallPx, "0:00:00") - 32;
        const int h = scrubbing_ ? 12 : 8;
        const Rect track{x0, y - h / 2, x1 - x0, h};
        c.fill_rounded(track, h / 2, gfx::with_alpha(gfx::rgb(0xFFFFFF), 70));
        if (length > 0) {
            const double f = std::max(0.0, std::min(1.0, at / length));
            const int fill = (int)(track.w * f);
            if (fill > 0) c.fill_rounded({track.x, track.y, std::max(fill, h), h}, h / 2, t.accent);
            const int knob = scrubbing_ ? 16 : 11;
            c.fill_circle(track.x + fill, y, knob, gfx::rgb(0xFFFFFF));
            if (scrubbing_) {
                // Where release will jump to, above the knob.
                const std::string to = clock_text((uint64_t)at);
                const int w = gfx::text_width(Face::SansBold, kBodyPx, to) + 28;
                const Rect bubble{std::max(track.x, std::min(track.right() - w, track.x + fill - w / 2)), y - 82, w, 48};
                c.fill_rounded(bubble, 12, gfx::with_alpha(gfx::rgb(0x000000), 210));
                gfx::draw_text(c, Face::SansBold, kBodyPx, bubble.x + 14,
                               bubble.y + (bubble.h - gfx::font_metrics(Face::SansBold, kBodyPx).line_height) / 2, to, gfx::rgb(0xFFFFFF));
            }
        }
    }
};

// A title's trailers (first) and screenshots, one at a time, full screen.
class GalleryScreen : public Screen {
public:
    GalleryScreen(Item item, int index) : item_(std::move(item)), index_(index) {}
    bool fullscreen() const override { return true; }
    bool own_background() const override { return true; }
    bool animating() const override { return loading_; }
    std::vector<Hint> hints() const override {
        std::vector<Hint> out{{kCircle, "Back"}};
        if (count() > 1) out.push_back({kLeft | kRight, "Browse"});
        if (index_ < (int)item_.trailers.size()) out.push_back({kCross, "Play trailer"});
        return out;
    }

    void update(const Input& in) override {
        if (in.press(kCircle)) { app().pop(); return; }
        const int n = count();
        if (n == 0) return;
        if (in.repeat(kLeft) || in.repeat(kL1)) index_ = (index_ + n - 1) % n;
        if (in.repeat(kRight) || in.repeat(kR1)) index_ = (index_ + 1) % n;
        if (in.press(kCross) && index_ < (int)item_.trailers.size()) {
            const auto& trailer = item_.trailers[index_];
            app().push(std::make_unique<TrailerScreen>(trailer, item_.name));
        }
    }

    void draw(Canvas& c) override {
        const Theme& t = theme();
        c.fill({0, 0, c.width(), c.height()}, gfx::rgb(0x000000));
        const int n = count();
        const int trailers = (int)item_.trailers.size();
        const bool trailer = index_ < trailers;
        const std::string picture = n == 0 ? "" : trailer ? item_.trailers[index_].poster : item_.screenshots[index_ - trailers];
        const std::string source = store::screenshot_source(picture);
        const gfx::Image* image = source.empty() ? nullptr : gfx::image_get(source, c.width(), c.height());
        loading_ = !source.empty() && !image && gfx::image_state(source) == gfx::ImageState::Loading;
        if (image) c.draw_image(*image, (c.width() - image->lw()) / 2, (c.height() - image->lh()) / 2);
        else if (loading_) draw_spinner(c, c.width() / 2, c.height() / 2, 40);
        else if (!trailer || picture.empty()) {
            const std::string text = n == 0 ? "No screenshots for this title." : "This picture could not be loaded.";
            gfx::draw_text(c, Face::Sans, kBodyPx, (c.width() - gfx::text_width(Face::Sans, kBodyPx, text)) / 2, c.height() / 2, text, t.muted);
        }
        if (trailer) draw_play_symbol(c, c.width() / 2, c.height() / 2, 72);
        c.fill_vgradient({0, 0, c.width(), 170}, gfx::with_alpha(gfx::rgb(0x000000), 190), gfx::with_alpha(gfx::rgb(0x000000), 0));
        gfx::draw_text(c, Face::SansBold, 36, kMarginX, 56, gfx::ellipsize(Face::SansBold, 36, item_.name, c.width() - 2 * kMarginX - 420),
                       gfx::rgb(0xFFFFFF));
        if (n > 0) {
            const std::string where = trailer ? "Trailer " + std::to_string(index_ + 1) + " of " + std::to_string(trailers)
                                              : "Screenshot " + std::to_string(index_ - trailers + 1) + " of " +
                                                    std::to_string((int)item_.screenshots.size());
            gfx::draw_text(c, Face::Sans, kBodyPx, c.width() - kMarginX - gfx::text_width(Face::Sans, kBodyPx, where), 60, where,
                           gfx::rgb(0xFFFFFF));
        }
        draw_footer(c, hints());
    }

private:
    Item item_;
    int index_ = 0;
    bool loading_ = false;
    int count() const { return (int)(item_.trailers.size() + item_.screenshots.size()); }
};

// ---- the details page --------------------------------------------------------------

class DetailsScreen : public Screen {
public:
    static constexpr int kCoverW = 460;
    explicit DetailsScreen(Item item) : item_(std::move(item)) {}
    ~DetailsScreen() override {
        *metadata_token_ = true;
        if (!automatic_key_.empty()) metadata_attempts().erase(automatic_key_);
    }
    bool animating() const override { return metadata_busy_ || update_busy_; }

    bool own_background() const override { return true; }
    std::vector<Hint> hints() const override { return {{kCircle, "Back"}, {kUp | kDown, "Scroll"}, {kOptions, "Options"}, {kCross, "Select"}}; }

    void update(const Input& in) override {
        if (in.press(kCircle)) {
            app().pop();
            return;
        }
        if (in.press(kOptions)) { open_title_options(); return; }
        const auto actions = this->actions();
        if (in.repeat(kUp)) scroll_ = std::max(0, scroll_ - 64);
        if (in.repeat(kDown)) scroll_ = std::min(max_scroll_, scroll_ + 64);
        if (in.repeat(kLeft)) focus_ = std::max(0, focus_ - 1);
        if (in.repeat(kRight)) focus_ = std::min((int)actions.size() - 1, focus_ + 1);
        focus_ = std::min(focus_, (int)actions.size() - 1);
        if (in.press(kCross) && focus_ >= 0) actions[focus_].run();
    }

    void draw(Canvas& c) override {
        const Theme& t = theme();
        const std::string art = store::cover_source(item_);
        draw_cover_background(c, art, kCoverW);
        const auto jobs = store::downloads().snapshot();
        const StatusInfo s = full_status(item_, jobs);

        const Rect box{kMarginX, 190, kCoverW, kCoverW};
        draw_cover(c, box, art, item_.name, box_style(item_));
        draw_badge(c, box.right() - 38, box.y + 38, 24, s.status);

        const int x = box.right() + 80, w = 1920 - kMarginX - x;
        int y = 190;
        y += gfx::draw_wrapped(c, Face::SansBold, 54, x, y, w, item_.name, t.text, 2) + 18;
        int cx = x;
        const Color chip_bg = gfx::with_alpha(t.text, 30);
        cx += draw_chip(c, cx, y, store::category_name(item_.category), t.accent_text, t.accent, 24) + 12;
        cx += draw_chip(c, cx, y, item_.region, t.text, chip_bg, 24) + 12;
        const std::string v = version_text(item_);
        if (!v.empty()) cx += draw_chip(c, cx, y, v, t.text, chip_bg, 24) + 12;
        cx += draw_chip(c, cx, y, box_label(box_style(item_)), t.text, chip_bg, 24) + 12;
        if (s.status != Status::None)
            draw_chip(c, cx, y, status_label(s.status), gfx::rgb(0x0A0F1C), status_color(s.status), 24);
        y += 76;

        // Actions.
        const auto actions = this->actions();
        int bx = x;
        for (int i = 0; i < (int)actions.size(); ++i) {
            const bool on = i == focus_;
            const bool gear = actions[i].label == "Options";
            const int px = 27, bwid = gfx::text_width(Face::SansSemiBold, px, actions[i].label) + 64 + (gear ? 36 : 0);
            // A button that would pass the right edge starts the next row.
            if (bx > x && bx + bwid > x + w) {
                bx = x;
                y += 84;
            }
            const Rect r{bx, y, bwid, 68};
            if (on) {
                c.fill_rounded(r, r.h / 2, t.accent);
            } else {
                c.fill_rounded(r, r.h / 2, gfx::with_alpha(t.text, 40));
            }
            if (gear) {
                const Color color = on ? t.accent_text : t.text;
                const int gx = r.x + 36, gy = r.y + r.h / 2;
                c.stroke_circle(gx, gy, 10, 4, color);
                for (int tooth = 0; tooth < 8; ++tooth) {
                    const double angle = tooth * 3.141592653589793 / 4;
                    c.line(gx + cos(angle) * 10, gy + sin(angle) * 10, gx + cos(angle) * 15, gy + sin(angle) * 15, 4, color);
                }
            }
            gfx::draw_text(c, Face::SansSemiBold, px, r.x + 32 + (gear ? 36 : 0), r.y + (r.h - gfx::font_metrics(Face::SansSemiBold, px).line_height) / 2,
                           actions[i].label, on ? t.accent_text : t.text);
            bx += bwid + 16;
        }
        y += 100;
        if (metadata_busy_) {
            gfx::draw_text(c, Face::Sans, kSmallPx, x, y, "Looking up game information...", t.muted);
            y += 42;
        }
        const std::string install_path = item_install_path(item_, jobs);
        const auto install = store::installation_progress(install_path);
        const bool install_held = store::installation_uses_file(install_path);
        if (install_held && install.attention != store::InstallAttention::None) {
            // Stalled or failed with the task still held: why, and where to go.
            y += gfx::draw_wrapped(c, Face::Sans, kSmallPx, x, y, w, install.message + " Select Resolve installation.",
                                   t.warning, 5) + 14;
        } else if (s.status != Status::Installed) for (const auto& job : jobs) {
            if (job.item.url != item_.url) continue;
            std::string note;
            Color color = t.warning;
            if (job.state == store::JobState::Done && job.install_state == store::DownloadInstallState::Failed)
                note = "Downloaded successfully. Installation failed. The PKG is kept; select Install to retry.";
            else if (job.state == store::JobState::Done && job.install_state == store::DownloadInstallState::Unverified)
                note = "Downloaded successfully. The installation could not be verified, so it is not marked as installed. "
                       "The PKG is kept; select Install to retry.";
            else if (job.state == store::JobState::Failed) {
                note = "Download failed: " + job.message;
                color = t.error;
            } else if (job.state == store::JobState::Paused && !job.message.empty() && job.message != "Paused.")
                note = job.message;
            if (note.empty()) continue;
            y += gfx::draw_wrapped(c, Face::Sans, kSmallPx, x, y, w, note, color, 3) + 14;
            break;
        }

        const auto* console = store::console_download_of(item_.url);
        if (console) {
            const bool failed = console->state == store::ConsoleState::Failed;
            if (!failed) {
                draw_progress(c, {x, y, std::min(w, 900), 14}, console->progress());
                y += 26;
            }
            y += gfx::draw_wrapped(c, Face::Sans, kSmallPx, x, y, w, console_download_text(*console) +
                                   (failed ? "" : ". It continues with ZPKG closed."), failed ? t.warning : t.muted, 3) + 24;
        } else if (install_held && install.attention != store::InstallAttention::None) {
            // No bar: nothing is progressing.
        } else if (install_held && install.state != store::InstallTaskState::Failed) {
            // Only while the install runs: once it is done the bar goes, and
            // the Installed badge and Launch say the rest.
            draw_progress(c, {x, y, std::min(w, 900), 14}, std::max(0, install.percent) / 100.f);
            gfx::draw_text(c, Face::Sans, kSmallPx, x, y + 26, install_progress_text(install), t.muted);
            y += 80;
        }

        // A running download's progress.
        for (const auto& j : jobs) {
            if (j.item.url != item_.url || j.state != store::JobState::Downloading) continue;
            draw_progress(c, {x, y, std::min(w, 900), 14}, j.total ? (float)((double)j.done / j.total) : 0.f);
            std::string line = lib::format_bytes(j.done) + " of " + lib::format_bytes(j.total);
            if (j.speed > 0) line += "  \xC2\xB7  " + lib::format_bytes((uint64_t)j.speed) + "/s  \xC2\xB7  " +
                                     duration_text((double)(j.total - j.done) / j.speed);
            gfx::draw_text(c, Face::Sans, kSmallPx, x, y + 26, line, t.muted);
            y += 80;
        }

        // Keep actions visible while the overview and facts scroll below them.
        const int facts_top = y;
        c.push_clip({x, facts_top, w, kFooterTop - facts_top - 16});
        y -= scroll_;
        // The overview, paragraph by paragraph (the store's has several).
        if (item_.description.empty()) {
            y += gfx::draw_wrapped(c, Face::Sans, kBodyPx, x, y, w, "No overview supplied for this title.", t.muted, 2) + 24;
        } else {
            int lines_left = 5;
            // (0 only without fonts; never divided by.)
            const int line_h = std::max(1, gfx::font_metrics(Face::Sans, kBodyPx).line_height);
            for (const std::string& paragraph : lib::split(item_.description, '\n')) {
                if (lines_left <= 0) break;
                if (lib::trim(paragraph).empty()) { y += line_h / 2; continue; }
                const int used = gfx::draw_wrapped(c, Face::Sans, kBodyPx, x, y, w, paragraph, t.muted, lines_left);
                lines_left -= used / line_h;
                y += used;
            }
            y += 24;
        }
        // Facts: only what is known.
        struct Row {
            const char* label;
            std::string value;
        };
        const std::string& src = item_.metadata_source;
        const std::string information = lib::starts_with(src, "https://store.playstation.com/") ? "PlayStation Store" :
            lib::starts_with(src, "https://github.com/libretro-thumbnails/") ? "Screenshots: libretro-thumbnails" : "";
        std::vector<Row> rows = {{"Title ID", item_.title_id},
                                 {"Size", item_.size ? size_text(item_.size) : ""},
                                 {"Version", item_.version},
                                 {"Required firmware", firmware_text(item_.min_fw)},
                                 {"Release date", item_.release_date},
                                 {"Publisher", item_.publisher},
                                 {"Developer", item_.developer},
                                 {"Genre", item_.genres},
                                 {"Players", item_.players},
                                 {"Languages", item_.languages},
                                 {"Age rating", item_.rating},
                                 {"Information", information},
                                 {"Package", store::package_path(item_)},
                                 {"Source", host_of(item_.url)}};
        if (item_.category == Category::Homebrew) {
            rows = {{"Category", item_.homebrew_category},
                    {"Credits", item_.developer.empty() ? "Not supplied" : item_.developer},
                    {"Version", item_.version.empty() ? "Unknown" : item_.version},
                    {"Latest release", item_.latest_release_date.empty() ? "Unknown" : item_.latest_release_date},
                    {"Required firmware", firmware_text(item_.min_fw).empty() ? "Unknown" : firmware_text(item_.min_fw)},
                    {"Title ID", item_.title_id},
                    {"Size", size_text(item_.size)},
                    {"Project", item_.metadata_source.empty() ? host_of(item_.url) : item_.metadata_source},
                    {"Package", store::package_path(item_)}};
        }
        for (const Row& r : rows) {
            if (r.value.empty()) continue;
            gfx::draw_text(c, Face::Sans, kBodyPx, x, y, r.label, t.faint);
            gfx::draw_text(c, Face::Sans, kBodyPx, x + 290, y,
                           gfx::ellipsize(Face::Sans, kBodyPx, r.value, w - 290), t.text);
            y += 46;
        }
        // Trailers and screenshots, under the facts: the first trailer, then screenshots
        // (more trailers when there are few). The buttons above show them all.
        struct Thumb { std::string picture; bool trailer; };
        std::vector<Thumb> thumbs;
        if (!item_.trailers.empty()) thumbs.push_back({item_.trailers[0].poster, true});
        for (const auto& shot : item_.screenshots) if (thumbs.size() < 6) thumbs.push_back({shot, false});
        for (size_t i = 1; i < item_.trailers.size() && thumbs.size() < 6; ++i) thumbs.push_back({item_.trailers[i].poster, true});
        if (!thumbs.empty()) {
            y += 20;
            const int gap = 16, tw = (w - 2 * gap) / 3, th = tw * 9 / 16;
            for (size_t i = 0; i < thumbs.size(); ++i) {
                const Rect r{x + (int)(i % 3) * (tw + gap), y + (int)(i / 3) * (th + gap), tw, th};
                c.fill_rounded(r, 12, gfx::with_alpha(t.surface_hi, 200));
                const gfx::Image* image = thumbs[i].picture.empty() ? nullptr :
                    gfx::image_get(store::screenshot_source(thumbs[i].picture), tw, th, gfx::Fit::Cover);
                if (image) c.draw_image_rounded(*image, r.x, r.y, 12);
                if (thumbs[i].trailer) draw_play_symbol(c, r.x + tw / 2, r.y + th / 2, 34);
            }
            y += (int)((thumbs.size() + 2) / 3) * (th + gap) + 20;
        }
        c.pop_clip();
        max_scroll_ = std::max(0, y + scroll_ - kFooterTop + 32);
        scroll_ = std::min(scroll_, max_scroll_);
    }

private:
    int scroll_ = 0, max_scroll_ = 0;
    lib::CancelToken metadata_token_ = lib::make_token();
    bool metadata_busy_ = false;
    bool metadata_started_ = false;
    std::string automatic_key_;
    bool update_busy_ = false;

    static std::set<std::string>& metadata_attempts() {
        static std::set<std::string> attempted;
        return attempted;
    }

    static void message(const std::string& title, const std::string& text) {
        open_menu(title, {{"OK", nullptr, [] {}, nullptr}}, text);
    }

    void open_title_options() {
        const Item item = item_;
        std::vector<MenuItem> options;
        if (store::app_delete_problem(item).empty()) {
            MenuItem remove{item.category == Category::Games ? "Delete installed game" : "Delete installed app", nullptr, [item] {
                confirm("Delete " + item.name + "?", "Remove installed title " + item.title_id +
                    ". Downloaded PKG files are kept.", "Delete app", [item] {
                        const auto result = store::delete_app(item);
                        forget_file_states(); app().toast(result.message);
                    });
            }, nullptr};
            remove.destructive = true; options.push_back(remove);
        }
        std::set<std::string> paths;
        const auto has_download = [](const std::string& path) {
            return lib::file_exists(path) || lib::file_exists(path + ".part") || lib::file_exists(path + ".resume");
        };
        std::vector<std::string> roots{store::console_download_path()};
        for (const auto& drive : store::connected_usb_drives()) roots.push_back(drive);
        for (const auto& root : roots) {
            const std::string path = lib::join_path(root, store::package_file_name(item));
            if (has_download(path)) paths.insert(path);
        }
        for (const auto& job : store::downloads().snapshot())
            if (job.item.title_id == item.title_id && has_download(job.path)) paths.insert(job.path);
        for (const auto& path : paths) {
            const std::string label = std::string(lib::file_exists(path) ? "Delete downloaded PKG" : "Delete partial download") +
                (paths.size() > 1 ? " (" + download_location_name(path) + ")" : "");
            MenuItem remove{label, [path] { return lib::format_bytes(lib::file_size(path)); }, [item, path] {
                confirm("Delete download files?", item.name + "\n" + path +
                    "\nPartial files and resume data are also deleted. The installed game or app is kept.", "Delete download", [path] {
                        std::string problem;
                        const bool deleted = store::delete_downloaded_package(path, problem);
                        forget_file_states(); app().toast(deleted ? "Download files deleted." : problem);
                    });
            }, nullptr};
            remove.destructive = true; options.push_back(remove);
        }
        if (options.empty()) options.push_back({"Close", nullptr, [] {}, nullptr});
        open_menu("Options", std::move(options), item.name);
    }

    void check_updates() {
        if (update_busy_) return;
        update_busy_ = true;
        const Item item = item_;
        const std::string downloaded_path = store::package_path(item);
        app().toast("Checking for updates to " + item.name + "...");
        lib::async<store::HomebrewUpdate>(metadata_token_, [item, downloaded_path] { return store::check_homebrew_update(item, downloaded_path); },
            [this](store::HomebrewUpdate& result) {
                update_busy_ = false;
                if (!store::is_installed(item_)) { message("Update check", "This app is no longer installed."); return; }
                if (!result.problem.empty()) { message("Could not check for updates", result.problem); return; }
                if (!result.available) {
                    const int comparison = store::compare_app_versions(result.installed_version, result.latest_version);
                    message(comparison == 1 ? "No newer release available" : "Already on the latest version",
                        item_.name + "\nInstalled: " + result.installed_version + ". Latest published: " + result.latest_version + ".");
                    return;
                }
                const Item update = result.item;
                if (result.downloaded) {
                    const std::string path = result.downloaded_path;
                    confirm("Update already downloaded",
                        "Version " + result.latest_version + " is already saved at " + path + ".",
                        store::installer_ready() ? "Install update" : "How to install",
                        [update, path] { app().toast(store::install_local(path, update).message); });
                    return;
                }
                confirm("Update " + update.name + "?",
                    "Installed: " + result.installed_version + ". Latest: " + result.latest_version +
                    ". Download the newer package to your selected destination?",
                    "Download update", [update] { get_item_direct(update); });
            });
    }

    struct Action {
        std::string label;
        std::function<void()> run;
    };

    static std::string host_of(const std::string& url) {
        const size_t start = url.find("://");
        if (start == std::string::npos) return url;
        const size_t end = url.find('/', start + 3);
        return url.substr(start + 3, end == std::string::npos ? std::string::npos : end - start - 3);
    }

    std::vector<Action> actions() {
        std::vector<Action> out;
        const Item item = item_;
        const auto jobs = store::downloads().snapshot();
        const StatusInfo s = full_status(item, jobs);
        if (s.status == Status::Removing) {
            out.push_back({"Removing...", [] {}});
            out.push_back({"Options", [this] { open_title_options(); }});
            return out;
        }
        if (const auto* d = store::console_download_of(item.url); d && d->state != store::ConsoleState::Failed) {
            if (d->state == store::ConsoleState::Installing) out.push_back({"Installing...", [] {}});
            else out.push_back({"Stop", [item] { stop_console_download(item.url, item.name); }});
            out.push_back({"Options", [this] { open_title_options(); }});
            return out;
        }
        const std::string install_path = item_install_path(item, jobs);
        if (store::installation_uses_file(install_path)) {
            const auto attention = store::installation_progress(install_path).attention;
            if (attention == store::InstallAttention::None) {
                out.push_back({"Installing...", [] {}});
                out.push_back({"Options", [this] { open_title_options(); }});
                return out;
            }
            out.push_back({"Resolve installation", [install_path, item] { open_install_recovery(install_path, item.name); }});
            // Installed and verified, only its task is held: the title's
            // usual actions follow. Otherwise nothing else applies yet.
            if (attention != store::InstallAttention::ReleaseStalled) {
                out.push_back({"Options", [this] { open_title_options(); }});
                return out;
            }
        }
        if (s.status == Status::Downloading || s.status == Status::Queued) {
            out.push_back({"Pause", [item] {
                               store::downloads().pause(item.url);
                               app().toast("Paused " + item.name);
                           }});
            out.push_back({"Stop", [item] {
                               store::downloads().cancel(item.url);
                               app().toast("Stopped. The file is kept to continue later.");
                           }});
        } else if (s.status == Status::Paused) {
            out.push_back({"Resume", [item] {
                               std::string problem;
                               app().toast(store::downloads().resume(item.url, &problem) ? "Resuming " + item.name : problem);
                           }});
            out.push_back({"Stop", [item] {
                               store::downloads().cancel(item.url);
                               app().toast("Stopped. The file is kept to continue later.");
                           }});
        } else if (s.status == Status::Downloaded) {
            out.push_back({store::installer_ready() ? "Install" : "How to install", [item] { app().toast(store::install_local(store::package_path(item), item).message); }});

        } else {
            const bool partial = s.status == Status::Partial;
            // An installed game or app: the button that was Download starts it.
            // (Updates, add-ons and themes are not things to start.)
            const bool startable = s.status == Status::Installed && item.category != Category::Updates &&
                                   item.category != Category::DLC && item.category != Category::Themes;
            if (startable)
                out.push_back({"Launch", [item] {
                                   const auto start = [item] { app().toast(store::launch_title(item).message); };
                                   if (store::downloads().active() > 0 && !store::downloads().using_service())
                                       confirm("Launch " + item.name + "?",
                                               "The console closes ZPKG to run it. The queue is saved: the running "
                                               "download comes back paused, ready to resume, the next time ZPKG is opened.",
                                               "Launch", start);
                                   else start();
                               }});
            if (s.status == Status::Installed) {
                if (item.category == Category::Homebrew)
                    out.push_back({update_busy_ ? "Checking..." : "Check for updates", [this] { check_updates(); }});
            } else {
                out.push_back({partial ? "Continue" : store::catalog()->config().install_after ? "Download and install" : "Download", [item] { get_item_here(item); }});
                if (!partial && store::can_install_from_url()) {
                    out.push_back({"Download in background", [item] { get_item_console(item); }});
                    if (!store::catalog()->config().direct_download) std::swap(out[out.size() - 1], out[out.size() - 2]);
                }
            }

        }
        if (!item.trailers.empty())
            out.push_back({"Watch trailer", [item] {
                               app().push(std::make_unique<TrailerScreen>(item.trailers[0], item.name));
                           }});
        if (!item.screenshots.empty())
            out.push_back({"Screenshots (" + std::to_string(item.screenshots.size()) + ")", [item] {
                               app().push(std::make_unique<GalleryScreen>(item, (int)item.trailers.size()));
                           }});
        out.push_back({"Options", [this] { open_title_options(); }});
        // The game's own updates and add-ons, from the Updates and DLC lists
        // (packages made for this title: Sony's official updates do not install
        // over a package like these, so the console's own update offer fails).
        if (item.category != Category::Updates && item.category != Category::DLC) {
            const std::vector<Item> extras = related(item);
            if (!extras.empty())
                out.push_back({"Updates & add-ons (" + std::to_string(extras.size()) + ")", [item, extras] {
                                   std::vector<MenuItem> rows;
                                   for (const Item& extra : extras) {
                                       const bool update = extra.category == Category::Updates;
                                       std::string label = update ? "Update " + version_text(extra) : extra.name;
                                       if (update && version_text(extra).empty()) label = extra.name;
                                       rows.push_back({label,
                                                       [extra] {
                                                           const StatusInfo st = full_status(extra, store::downloads().snapshot());
                                                           return st.status == Status::None ? size_text(extra.size)
                                                                                           : std::string(status_label(st.status));
                                                       },
                                                       [extra] {
                                                           if (store::Downloads::file_state(extra) == store::Downloads::FileState::Complete)
                                                               app().toast(store::install_local(store::package_path(extra), extra).message);
                                                           else get_item_direct(extra);
                                                       },
                                                       nullptr, true});
                                   }
                                   open_menu("Updates & add-ons", std::move(rows),
                                             "For " + item.name + ". Install the game first, then its update, then add-ons. "
                                             "Official updates from Sony cannot be installed over this kind of package.");
                               }});
        }
        return out;
    }

    // Updates (newest first) and add-ons in the content lists made for this title.
    static std::vector<Item> related(const Item& item) {
        std::vector<Item> out;
        const auto cat = store::catalog();
        if (!cat->loaded() || item.title_id.empty()) return out;
        for (Category c : {Category::Updates, Category::DLC})
            for (const Item& it : cat->items(c))
                if (it.title_id == item.title_id && it.url != item.url) out.push_back(it);
        std::stable_sort(out.begin(), out.end(), [](const Item& a, const Item& b) {
            if (a.category != b.category) return a.category == Category::Updates;
            if (a.category == Category::Updates) return lib::natural_less(b.version, a.version);
            return lib::natural_less(lib::lower(a.name), lib::lower(b.name));
        });
        return out;
    }

    Item item_;
    int focus_ = 0;
};

// ---- the Downloads tab ----------------------------------------------------------------

struct Row {
    Item item;
    bool from_job = false;
    store::Job job;
    store::Downloads::FileState file = store::Downloads::FileState::None;
    std::string path;  // a file in the download folder
    uint64_t size = 0;  // that file's size, read when the folder is scanned
    bool console = false;  // the console downloads it (store/console_downloads.h)
};

class DownloadsScreen : public Screen {
public:
    explicit DownloadsScreen(int tab) : tab_(tab) { scan(); }

    int tab() const override { return (int)tab_names().size() - 2; }
    bool animating() const override { return store::downloads().active() > 0; }
    void resumed() override { sizes_.clear(); scan(); }

    std::vector<Hint> hints() const override {
        std::vector<Hint> h = {{kCircle, "Back"}, {kTouchPad, "Top"}, {kTriangle, "Clear finished"}};
        if (rows_.empty()) return h;
        const Row r = rows_[nav_.index];
        if (r.console) {
            const auto* d = store::console_download_of(r.item.url);
            if (!d) return h;
            if (d->state == store::ConsoleState::Failed) h.push_back({kCross, "Retry"});
            if (d->state != store::ConsoleState::Installing)
                h.push_back({kSquare, d->state == store::ConsoleState::Failed ? "Remove" : "Stop"});
            return h;
        }
        const bool running = r.from_job &&
                             (r.job.state == store::JobState::Queued || r.job.state == store::JobState::Downloading);
        const bool paused = r.from_job && r.job.state == store::JobState::Paused;
        if (running || paused) h.push_back({kCross, paused ? "Resume" : "Pause"});
        const std::string package = r.from_job ? r.job.path : r.path;
        const bool installing = store::installation_uses_file(package);
        const auto install = store::installation_progress(package);
        if (running || paused) h.push_back({kSquare, "Stop"});
        else if (!r.path.empty() && !installing) h.push_back({kSquare, "Delete file"});
        // Waiting (queued or paused, not the one downloading): its place in the queue.
        if (r.from_job && (r.job.state == store::JobState::Queued || paused)) {
            h.push_back({kR2, "Move down"});
            h.push_back({kL2, "Move up"});
        }
        if (installing && install.attention != store::InstallAttention::None) h.push_back({kCross, "Resolve"});
        if (running || paused || installing) return h;
        const bool installed = install.state == store::InstallTaskState::Complete ||
                               (r.from_job && r.job.install_state == store::DownloadInstallState::Installed);
        if (r.file == store::Downloads::FileState::Complete)
            h.push_back({kCross, !store::installer_ready() ? "How to install" : installed ? "Reinstall" : "Install"});
        else if (r.file == store::Downloads::FileState::Partial && !r.item.url.empty()) h.push_back({kCross, "Continue"});
        else if (r.from_job && (r.job.state == store::JobState::Failed || r.job.state == store::JobState::Cancelled) &&
                 !r.item.url.empty()) h.push_back({kCross, "Retry"});
        return h;
    }

    void update(const Input& in) override {
        if (in.press(kCircle)) {
            app().switch_tab(0);
            return;
        }
        if (in.press(kTriangle)) {
            std::vector<std::string> files;
            for (const auto& row : rows_)
                if (!row.from_job && !row.path.empty()) files.push_back(row.path);
            store::downloads().clear_finished(files);
            scan();
            return;
        }
        // The list changes as downloads finish.
        if (platform::now_ms() - scanned_at_ > 1500 || scanned_revision_ != store::downloads().revision() ||
            scanned_console_ != store::console_downloads_revision()) scan();
        if (in.press(kTouchPad)) { nav_.index = nav_.top = 0; return; }
        if (rows_.empty()) return;
        nav_.update(in, (int)rows_.size(), kVisible, false);
        const Row r = rows_[nav_.index];
        if (r.console) {
            const auto* d = store::console_download_of(r.item.url);
            if (d && in.press(kCross) && d->state == store::ConsoleState::Failed) get_item_console(r.item);
            else if (d && in.press(kSquare) && d->state != store::ConsoleState::Installing) stop_console_download(r.item.url, r.item.name);
            return;
        }
        const bool running = r.from_job &&
                             (r.job.state == store::JobState::Queued || r.job.state == store::JobState::Downloading);
        const bool paused = r.from_job && r.job.state == store::JobState::Paused;
        // L2 / R2: earlier or later in the queue (the selection follows it).
        if (r.from_job && (r.job.state == store::JobState::Queued || paused) && (in.repeat(kL2) || in.repeat(kR2))) {
            if (store::downloads().move(r.item.url, in.repeat(kL2) ? -1 : 1)) scan();
            return;
        }
        if (in.press(kSquare)) {
            if (running || paused) {
                store::downloads().cancel(r.item.url);
            } else if (!r.path.empty()) {
                const std::string path = r.path;
                confirm("Delete this file?", path, "Delete", [this, path] {
                    std::string problem;
                    if (!store::delete_downloaded_package(path, problem)) { app().toast(problem); return; }
                    sizes_.clear();
                    forget_file_states();
                    app().toast("Download files deleted.");
                    scan();
                });
            }
        }
        if (in.press(kCross)) {
            const std::string package = r.from_job ? r.job.path : r.path;
            std::string problem;
            if (paused || running) {
                if (!paused) store::downloads().pause(r.item.url);
                else if (!store::downloads().resume(r.item.url, &problem)) app().toast(problem);
                scan();
            } else if (store::installation_uses_file(package)) {
                // Nothing to press while it installs; a stalled one has its ways out.
                open_install_recovery(package, r.item.name);
            } else if (r.file == store::Downloads::FileState::Complete) {
                app().toast(store::install_local(r.path, r.item).message);
            } else if (!r.item.url.empty() && (r.file == store::Downloads::FileState::Partial ||
                       (r.from_job && (r.job.state == store::JobState::Failed || r.job.state == store::JobState::Cancelled)))) {
                if (r.from_job && r.job.state != store::JobState::Done) {
                    if (!store::downloads().resume(r.item.url, &problem)) app().toast(problem);
                } else if (!store::downloads().add(r.item)) {
                    app().toast("Could not queue " + r.item.name + ". Check its download destination.");
                }
                scan();
            }
        }
    }

    void draw(Canvas& c) override {
        const Theme& t = theme();
        const int tw = gfx::draw_text(c, Face::SansBold, 40, kMarginX, 150, "Downloads", t.text);
        const std::string where = std::string("Saving to: ") + (store::catalog()->config().download_to_usb ? "USB drive" : "Console") +
                                  (space_text_.empty() ? "" : "  \xC2\xB7  " + space_text_);
        gfx::draw_text(c, Face::Sans, kSmallPx, kMarginX + tw + 24, 164,
                       gfx::ellipsize(Face::Sans, kSmallPx, where, kContentW - tw - 40), t.faint);
        if (rows_.empty()) {
            draw_message(c, {0, 240, c.width(), 700}, "Nothing downloaded yet",
                         "Open a title and choose Download. Downloads can be paused, resumed and stopped, and they "
                         "continue where they stopped. Other downloads in this folder appear here too.");
            return;
        }
        const auto jobs = store::downloads().snapshot();
        // Queue positions: how many are waiting ahead of each queued download.
        std::map<uint64_t, int> queue_pos;
        int waiting = 0;
        for (const auto& j : jobs)
            if (j.state == store::JobState::Queued) queue_pos[j.id] = ++waiting;
        int y = 230;
        for (int i = nav_.top; i < std::min((int)rows_.size(), nav_.top + kVisible); ++i) {
            Row r = rows_[i];
            if (r.from_job)
                for (const auto& j : jobs)
                    if (j.id == r.job.id) r.job = j;
            const bool on = i == nav_.index;
            const Rect row{kMarginX, y, kContentW - 30, kRowH - 16};
            c.fill_rounded(row, 16, on ? t.surface_hi : gfx::with_alpha(t.surface, 200));
            if (on) c.stroke_rounded({row.x - 4, row.y - 4, row.w + 8, row.h + 8}, 19, 3, t.focus);
            const int bw = row.h - 24;
            draw_cover(c, {row.x + 12, row.y + 12, bw, bw}, store::cover_source(r.item), r.item.name, box_style(r.item));
            const int tx = row.x + 12 + bw + 28, tw = row.w - (tx - row.x) - 40;
            // Title and its ID on one line; the status under them; the bar on its own at the bottom.
            const int idw = gfx::text_width(Face::Sans, kSmallPx, r.item.title_id);
            gfx::draw_text(c, Face::SansBold, 30, tx, row.y + 20,
                           gfx::ellipsize(Face::SansBold, 30, r.item.name, tw - idw - 30), t.text);
            gfx::draw_text(c, Face::Sans, kSmallPx, tx + tw - idw, row.y + 28, r.item.title_id, t.faint);
            std::string state;
            Color state_color = t.muted;
            float progress = -1;
            if (r.console) {
                if (const auto* d = store::console_download_of(r.item.url)) {
                    state = console_download_text(*d);
                    state_color = d->state == store::ConsoleState::Failed ? t.error : t.accent;
                    if (d->state != store::ConsoleState::Failed) progress = d->progress();
                }
            } else if (r.from_job) {
                const auto& j = r.job;
                switch (j.state) {
                    case store::JobState::Queued: {
                        auto p = queue_pos.find(j.id);
                        state = p != queue_pos.end() && p->second > 1 ? "Waiting \xC2\xB7 #" + std::to_string(p->second)
                                                                      : "Waiting \xC2\xB7 next";
                        break;
                    }
                    case store::JobState::Downloading:
                        progress = j.total ? (float)((double)j.done / j.total) : 0.f;
                        state = (j.total ? std::to_string((int)(progress * 100)) + "%  \xC2\xB7  " : std::string()) +
                                lib::format_bytes(j.done) + " of " + lib::format_bytes(j.total);
                        if (j.speed > 0)
                            state += "  \xC2\xB7  " + lib::format_bytes((uint64_t)j.speed) + "/s  \xC2\xB7  " +
                                     duration_text((double)(j.total - j.done) / j.speed);
                        state_color = t.accent;
                        break;
                    case store::JobState::Paused:
                        progress = j.total ? (float)((double)j.done / j.total) : 0.f;
                        state = "Paused  \xC2\xB7  " + lib::format_bytes(j.done) +
                                (j.total ? " of " + lib::format_bytes(j.total) : "");
                        state_color = t.muted;
                        // Paused for a reason (its drive is missing, the app closed mid-download).
                        if (!j.message.empty() && j.message != "Paused.") {
                            state += "  \xC2\xB7  " + j.message;
                            state_color = t.warning;
                        }
                        break;
                    case store::JobState::Done: {
                        // The download is done either way; this is about the install.
                        const auto install = store::installation_progress(j.path);
                        const bool held = store::installation_uses_file(j.path);
                        state_color = t.success;
                        if (held && install.attention != store::InstallAttention::None) {
                            state = install_progress_text(install);
                            state_color = t.warning;
                        } else if (held && install.state != store::InstallTaskState::Failed) {
                            state = install_progress_text(install);  // "Installing 42% ..."
                            state_color = t.accent;
                            progress = std::max(0, install.percent) / 100.f;
                        } else if (j.install_state == store::DownloadInstallState::Failed || held) {
                            state = "Downloaded - installation failed; PKG kept";
                            state_color = t.warning;
                        } else if (j.install_state == store::DownloadInstallState::Unverified) {
                            state = "Downloaded - installation not verified; PKG kept";
                            state_color = t.warning;
                        } else if (j.install_state == store::DownloadInstallState::Installed) {
                            state = "Installed";  // finished: no bar
                        } else if (j.install_state == store::DownloadInstallState::Installing) {
                            state = "Installing";
                            state_color = t.accent;
                        } else {
                            state = store::installer_ready() ? "Downloaded" : "Downloaded - install from Debug settings > Package installer";
                        }
                        break;
                    }
                    case store::JobState::Failed: state = "Download failed: " + j.message; state_color = t.error; break;
                    case store::JobState::Cancelled: state = j.message; break;
                }
            } else if (r.file == store::Downloads::FileState::Complete) {
                state = (store::installer_ready() ? "Ready to install  \xC2\xB7  " : "Downloaded  \xC2\xB7  ") + lib::format_bytes(r.size);
                state_color = t.warning;
                const auto install = store::installation_progress(r.path);
                const bool held = store::installation_uses_file(r.path);
                if (held && install.attention != store::InstallAttention::None) state = install_progress_text(install);
                else if (install.state == store::InstallTaskState::Failed) state = "Downloaded - installation failed; PKG kept";
                else if (install.state == store::InstallTaskState::Complete || held) {
                    state = install_progress_text(install);
                    // A bar only while the install runs, not once it is done.
                    if (held) progress = std::max(0, install.percent) / 100.f;
                    state_color = held ? t.accent : t.success;
                } else if (!install.message.empty()) {
                    // An install that ended without being confirmed (this session).
                    state = "Downloaded - installation not verified; PKG kept";
                }
            } else {
                state = "Partly downloaded  \xC2\xB7  " + lib::format_bytes(r.size);
                if (r.item.url.empty()) state += " (not in your content lists, cannot continue)";
                state_color = t.warning;
            }
            if (!r.console) state = download_location_name(r.from_job ? r.job.path : r.path) + "  \xC2\xB7  " + state;
            gfx::draw_text(c, Face::SansSemiBold, kSmallPx, tx, row.y + 68, gfx::ellipsize(Face::SansSemiBold, kSmallPx, state, tw),
                           state_color);
            if (progress >= 0) draw_progress(c, {tx, row.bottom() - 24, tw, 10}, progress);
            y += kRowH;
        }
        draw_scrollbar(c, {1920 - kMarginX + 6, 230, 6, kVisible * kRowH - 16}, nav_.top, kVisible, (int)rows_.size());
    }

private:
    static constexpr int kVisible = 5;
    static constexpr int kRowH = 150;

    static std::string row_key(const Row& row) {
        if (row.console) return "console:" + row.item.url;
        std::string path = row.from_job ? row.job.path : row.path;
        for (const char* suffix : {".part", ".resume"})
            if (lib::ends_with(path, suffix)) { path.resize(path.size() - strlen(suffix)); break; }
        return path;
    }

    void scan() {
        scanned_at_ = platform::now_ms();
        const uint64_t revision = store::downloads().revision();
        forget_file_states();
        const int old_index = nav_.index, old_top = nav_.top;
        const std::string keep = rows_.empty() ? "" : row_key(rows_[std::clamp(nav_.index, 0, (int)rows_.size() - 1)]);
        rows_.clear();
        std::set<std::string> paths;
        scanned_console_ = store::console_downloads_revision();
        for (const auto& d : store::console_downloads()) {
            Row r;
            r.item = d.item;
            r.console = true;
            rows_.push_back(std::move(r));
        }
        for (const auto& j : store::downloads().snapshot()) {
            Row r;
            r.item = j.item;
            r.from_job = true;
            r.job = j;
            if (j.state == store::JobState::Done) {
                if (!lib::file_exists(j.path)) continue;
                r.file = store::Downloads::file_state(j.item, j.path);
                r.path = j.path;
            } else if (j.state == store::JobState::Cancelled || j.state == store::JobState::Failed || j.state == store::JobState::Paused) {
                if (lib::file_exists(j.path)) {
                    r.file = store::Downloads::file_state(j.item, j.path); r.path = j.path;
                } else if (lib::file_exists(j.path + ".part")) {
                    r.file = store::Downloads::FileState::Partial; r.path = j.path + ".part";
                } else if (lib::file_exists(j.path + ".resume")) {
                    r.file = store::Downloads::FileState::Partial; r.path = j.path + ".resume";
                }
            }
            paths.insert(j.path);
            rows_.push_back(std::move(r));
        }
        // Files in the download folder (FPKGi's too), matched to the catalogue by name.
        const std::string dir = store::catalog()->config().download_path;
        // "Not reported" is not "full": a drive reached through FTP cannot be asked.
        uint64_t free_bytes = 0;
        space_text_ = dir.empty() ? "" : lib::free_space(dir, free_bytes) ? lib::format_bytes(free_bytes) + " free"
                                                                           : "free space not reported";
        std::vector<lib::DirEntry> entries;
        lib::list_dir(dir, entries, false);
        std::map<std::string, const Item*> by_path;
        const auto cat = store::catalog();
        for (int c = 0; c < (int)Category::Count; ++c)
            for (const auto& it : cat->items((Category)c)) by_path[store::package_path(it)] = &it;
        std::sort(entries.begin(), entries.end(), [](const lib::DirEntry& a, const lib::DirEntry& b) {
            return lib::natural_less(lib::lower(a.name), lib::lower(b.name));
        });
        for (const auto& e : entries) {
            if (e.is_dir) continue;
            std::string pkg = lib::join_path(dir, e.name);
            store::Downloads::FileState state;
            if (lib::ends_with(e.name, ".pkg")) state = store::Downloads::FileState::Complete;
            else if (lib::ends_with(e.name, ".pkg.part") || lib::ends_with(e.name, ".pkg.resume")) {
                state = store::Downloads::FileState::Partial;
                pkg = pkg.substr(0, pkg.rfind(".pkg") + 4);
            } else {
                continue;
            }
            if (paths.count(pkg)) continue;
            // A partial file and its finished one: show the finished one only.
            if (state == store::Downloads::FileState::Partial && lib::file_exists(pkg)) continue;
            paths.insert(pkg);
            Row r;
            r.file = state;
            r.path = lib::join_path(dir, e.name);
            // Read once: on the console every size costs opening the file.
            auto known = sizes_.find(r.path);
            if (known == sizes_.end()) known = sizes_.emplace(r.path, lib::file_size(r.path)).first;
            r.size = known->second;
            if (store::downloads().file_cleared(r.path, r.size)) continue;
            auto found = by_path.find(pkg);
            if (found != by_path.end()) {
                r.item = *found->second;
                if (state == store::Downloads::FileState::Complete) r.file = store::Downloads::file_state(r.item, pkg);
            } else {
                // "[CUSA00001] Name.pkg" with no entry in the content lists.
                std::string name = e.name.substr(0, e.name.find(".pkg"));
                if (name.size() > 12 && name[0] == '[' && name.find(']') != std::string::npos) {
                    r.item.title_id = name.substr(1, name.find(']') - 1);
                    name = lib::trim(name.substr(name.find(']') + 1));
                }
                r.item.name = name;
            }
            rows_.push_back(std::move(r));
        }
        nav_.index = old_index;
        for (int i = 0; i < (int)rows_.size(); ++i)
            if (!keep.empty() && row_key(rows_[i]) == keep) { nav_.index = i; break; }
        nav_.top = std::max(0, old_top + nav_.index - old_index);
        nav_.clamp((int)rows_.size(), kVisible);
        scanned_revision_ = revision;
    }

    int tab_;
    std::vector<Row> rows_;
    ListNav nav_;
    uint64_t scanned_at_ = 0;
    uint64_t scanned_revision_ = 0;
    uint64_t scanned_console_ = 0;
    std::map<std::string, uint64_t> sizes_;  // file sizes already read
    std::string space_text_;  // "12.3 GB free", for the heading
};

}  // namespace

// ---- loading, options ---------------------------------------------------------------

std::unique_ptr<Screen> make_details_screen(const Item& item) { return std::make_unique<DetailsScreen>(item); }

// Asks the server again and stays where the user is.
void refresh_catalog() {
    if (g_loading) return;
    g_loading = true;
    app().toast("Looking for new packages\xE2\x80\xA6");
    auto next = std::make_shared<store::Catalog>();
    lib::async<bool>(
        nullptr, [next]() { next->load(); return true; },
        [next](bool&) {
            g_loading = false;
            std::set<std::string> known;
            const auto old = store::catalog();
            for (Category c : kTabOrder) for (const Item& it : old->items(c)) known.insert(it.url);
            int added = 0;
            std::string name;
            for (Category c : kTabOrder) for (const Item& it : next->items(c))
                if (!known.count(it.url)) { ++added; name = it.name; }
            store::set_catalog(next);
            forget_file_states();
            LOG("catalog: refreshed, %zu titles, %d new", next->total(), added);
            app().toast(next->server_down() ? "The game server does not answer. Showing the last list."
                        : added == 1 ? "New: " + name
                        : added ? std::to_string(added) + " new packages" : "Nothing new");
        },
        2);
}

void reload_catalog() {
    if (g_loading) return;
    g_loading = true;
    auto next = std::make_shared<store::Catalog>();
    lib::async<bool>(
        nullptr, [next]() { next->load(); return true; },
        [next](bool&) {
            g_loading = false;
            store::set_catalog(next);
            lib::log_set_debug(next->config().debug_log);
            set_theme(theme_from_name(next->config().theme));
            store::refresh_installed();
            forget_file_states();
            // The queue (restored in main) runs once the settings it uses
            // are loaded; start() does nothing after the first time.
            store::downloads().start();
            LOG("catalog: %zu titles", next->total());
            for (const auto& p : next->problems()) LOG("catalog: %s", p.c_str());
            app().switch_tab(0);
        },
        2);
}

void get_item(const Item& item) {
    // Already in hand: install it. Already downloading: open its page. Else the
    // chosen "get" method (download first, or let the console download).
    if (store::downloads().contains(item.url)) {
        app().push(make_details_screen(item));
        return;
    }
    if (store::Downloads::file_state(item) == store::Downloads::FileState::Complete) {
        app().toast(store::install_local(store::package_path(item), item).message);
        return;
    }
    get_item_direct(item);
}

void open_options_menu(store::Category category, bool installed) {
    auto cat = store::catalog();
    std::vector<MenuItem> items;
    if (installed) {
        // All, then each list that has installed titles, with how many.
        std::vector<std::pair<Category, int>> choices{{Category::Count, 0}};
        for (Category c : kTabOrder) {
            if (!installed_tab_list(c)) continue;
            std::set<std::string> ids;
            for (const auto& item : cat->items(c))
                if (!item.ps5 && !item.title_id.empty() && store::is_installed(item)) ids.insert(item.title_id);
            if (!ids.empty()) choices.push_back({c, (int)ids.size()});
        }
        if (g_installed_show != Category::Count) {
            bool listed = false;
            for (const auto& choice : choices) listed = listed || choice.first == g_installed_show;
            if (!listed) choices.push_back({g_installed_show, 0});
        }
        MenuItem show{"Show",
                      [choices] {
                          for (const auto& choice : choices)
                              if (choice.first == g_installed_show)
                                  return choice.first == Category::Count
                                             ? std::string("All")
                                             : std::string(store::category_name(choice.first)) + " (" +
                                                   std::to_string(choice.second) + ")";
                          return std::string("All");
                      },
                      nullptr,
                      [choices](int dir) {
                          int i = 0;
                          for (int k = 0; k < (int)choices.size(); ++k)
                              if (choices[k].first == g_installed_show) i = k;
                          const int n = (int)choices.size();
                          g_installed_show = choices[((i + dir) % n + n) % n].first;
                      }};
        show.stay_open = true;
        items.push_back(show);
    }
    if (category == Category::Homebrew) {
        items.push_back({"Homebrew category", [cat] { return cat->config().homebrew_category; }, [cat] {
            std::vector<MenuItem> groups;
            for (const auto& group : store::homebrew_categories()) {
                int count = 0;
                for (const auto& item : cat->items(Category::Homebrew))
                    if (group == "All" || item.homebrew_category == group) ++count;
                if (group == "Other" && count == 0) continue;
                groups.push_back({group, [cat, group, count] {
                    return std::to_string(count) + (cat->config().homebrew_category == group ? " / Selected" : "");
                }, [cat, group] {
                    cat->config().homebrew_category = group;
                    cat->save_config();
                }, nullptr});
            }
            open_menu("Homebrew categories", std::move(groups), "Choose the type of homebrew to browse.");
        }, nullptr});
    }
    auto changed = [cat] {
        cat->save_config();
        // The tab rebuilds its list with the new order and regions.
    };
    items.push_back({"Search", [] { return g_search.empty() ? std::string("Off") : g_search; },
                     [] {
                         open_keyboard("Search by name or title ID", g_search, KeyboardKind::Text,
                                       [](const std::string& text) { g_search = lib::trim(text); });
                     },
                     nullptr});
    if (!g_search.empty())
        items.push_back({"Clear search", nullptr, [] { g_search.clear(); }, nullptr});
    static const char* sorts[] = {"name", "size", "region", "titleid"};
    static const char* sort_names[] = {"Name", "Size", "Region", "Title ID"};
    MenuItem sort{"Sort by",
                  [cat] {
                      for (int i = 0; i < 4; ++i)
                          if (cat->config().sort == sorts[i]) return std::string(sort_names[i]);
                      return std::string("Name");
                  },
                  nullptr,
                  [cat, changed](int dir) {
                      int i = 0;
                      for (int k = 0; k < 4; ++k)
                          if (cat->config().sort == sorts[k]) i = k;
                      cat->config().sort = sorts[(i + dir + 4) % 4];
                      changed();
                  }};
    sort.stay_open = true;
    items.push_back(sort);
    MenuItem order{"Order", [cat] { return std::string(cat->config().ascending ? "Ascending" : "Descending"); }, nullptr,
                   [cat, changed](int) {
                       cat->config().ascending = !cat->config().ascending;
                       changed();
                   }};
    order.stay_open = true;
    items.push_back(order);
    // The Installed tab shows what is on the console whatever its region.
    for (const char* region : {"USA", "Europe", "Japan", "Asia"}) {
        if (installed) break;
        const std::string name = region;
        MenuItem r{"Show " + name,
                   [cat, name] {
                       const auto& rs = cat->config().regions;
                       return std::string(std::find(rs.begin(), rs.end(), name) != rs.end() ? "On" : "Off");
                   },
                   nullptr,
                   [cat, name, changed](int) {
                       auto& rs = cat->config().regions;
                       auto found = std::find(rs.begin(), rs.end(), name);
                       if (found != rs.end()) rs.erase(found);
                       else rs.push_back(name);
                       changed();
                   }};
        r.stay_open = true;
        items.push_back(r);
    }
    open_menu("Sort & filter", std::move(items), "Download, install and system options are in the Settings tab.");
}

// Where downloads are saved: the console or a USB drive.
std::string download_location_name(const std::string& path) { return store::destination_name(path); }
void choose_usb_drive(std::function<void()> selected) {
    auto cat = store::catalog();
    auto& cfg = cat->config();
    cfg.download_to_usb = true;
    const auto drives = store::connected_usb_drives();
    const auto use = [cat, selected](const std::string& path) {
        cat->config().download_path = path;
        cat->save_config();
        app().toast("Downloads will be saved to: " + download_location_name(path));
        if (selected) selected();
    };
    if (drives.size() == 1) { use(drives.front()); return; }
    cfg.download_path.clear();
    cat->save_config();
    if (drives.empty()) {
        app().toast("USB selected. Connect a USB drive before downloading.");
        return;
    }
    std::vector<MenuItem> items;
    for (const auto& drive : drives)
        items.push_back({download_location_name(drive), nullptr, [use, drive] { use(drive); }, nullptr});
    open_menu("Choose a USB drive", std::move(items), "More than one USB drive is connected.");
}

void open_download_location_menu() {
    auto cat = store::catalog();
    std::vector<MenuItem> items;
    items.push_back({"Console", [cat] { return cat->config().download_to_usb ? "" : "In use"; }, [cat] {
        cat->config().download_to_usb = false;
        cat->config().download_path = store::console_download_path();
        cat->save_config();
        app().toast("Downloads will be saved to: Console");
    }, nullptr});
    items.push_back({"USB drive", [cat] { return cat->config().download_to_usb ? "In use" : ""; },
        [] { choose_usb_drive(nullptr); }, nullptr});
    open_menu("Download destination", std::move(items),
        "One USB drive is selected automatically; choose a drive when several are connected.");
}

// ---- the Settings tab -----------------------------------------------------------------------

void open_content_sources() {
    auto cat = store::catalog();
    std::vector<MenuItem> items;
    for (int i = 0; i < (int)Category::Count; ++i) {
        const auto category = (Category)i;
        if (category == Category::PS5) continue;
        items.push_back({store::category_name(category),
            [cat, i] { return cat->config().content_urls[i].empty() ? "Local files" : "Web source"; },
            [cat, i, category] {
                open_keyboard(std::string(store::category_name(category)) + " content list URL (empty: local files)",
                    cat->config().content_urls[i], KeyboardKind::Url, [cat, i](const std::string& value) {
                        const std::string url = lib::trim(value);
                        if (!url.empty() && !lib::starts_with(url, "https://") && !lib::starts_with(url, "http://")) {
                            app().toast("Enter an http:// or https:// URL."); return;
                        }
                        cat->config().content_urls[i] = url;
                        if (!url.empty()) cat->config().populate_via_web = true;
                        cat->save_config();
                        reload_catalog();
                    });
            }, nullptr});
    }
    open_menu("Content sources", std::move(items), "Use your own content lists.");
}

class SettingsScreen : public Screen {
public:
    explicit SettingsScreen(int tab) : tab_(tab) { build(); }

    int tab() const override { return (int)tab_names().size() - 1; }
    std::vector<Hint> hints() const override { return {{kCircle, "Back"}, {kCross, "Select"}}; }

    void move(int dir) {
        int i = index_;
        for (int step = 0; step < (int)rows_.size(); ++step) {
            i += dir;
            if (i < 0 || i >= (int)rows_.size()) return;  // stop at the ends
            if (!rows_[i].heading) {
                index_ = i;
                return;
            }
        }
    }

    void update(const Input& in) override {
        if (in.press(kCircle)) {
            app().switch_tab(0);
            return;
        }
        build();  // values may have changed
        if (index_ >= (int)rows_.size()) index_ = first_selectable();
        if (in.repeat(kUp)) move(-1);
        if (in.repeat(kDown)) move(1);
        Row& r = rows_[index_];
        if (in.press(kCross) && r.activate) r.activate();
        if (r.adjust && (in.repeat(kLeft) || in.repeat(kRight))) {
            r.adjust(in.repeat(kRight) ? 1 : -1);
            build();
        }
    }

    void draw(Canvas& c) override {
        const Theme& t = theme();
        gfx::draw_text(c, Face::SansBold, 40, kMarginX, 150, "Settings", t.text);
        const int line = gfx::font_metrics(Face::SansSemiBold, kBodyPx).line_height;
        // The list has its own area, between the title and the footer: rows
        // scroll inside it and are never drawn over either.
        const int view_top = 214, view_h = kFooterTop - 14 - view_top;
        int total = 8, selected_top = 0;
        for (int i = 0; i < (int)rows_.size(); ++i) {
            if (i == index_) selected_top = total;
            total += rows_[i].heading ? kHeadingH : kRowH;
        }
        // The selected row is kept whole, with its section's heading when it is the first under it.
        int want_top = selected_top - 6;
        for (int i = index_ - 1; i >= 0 && rows_[i].heading; --i) want_top -= kHeadingH;
        if (want_top < scroll_) scroll_ = want_top;
        if (selected_top + kRowH > scroll_ + view_h) scroll_ = selected_top + kRowH - view_h;
        scroll_ = std::max(0, std::min(scroll_, std::max(0, total - view_h)));
        int y = view_top + 8 - scroll_;
        c.push_clip({kMarginX - 8, view_top, kContentW + 16, view_h});
        for (int i = 0; i < (int)rows_.size(); ++i) {
            const Row& r = rows_[i];
            if (r.heading) {
                gfx::draw_text(c, Face::SansBold, kSmallPx, kMarginX + 4, y + 16, r.label, t.accent);
                y += kHeadingH;
                continue;
            }
            const bool on = i == index_;
            const Rect row{kMarginX, y, kContentW, kRowH - 12};
            c.fill_rounded(row, 14, on ? t.surface_hi : gfx::with_alpha(t.surface, 170));
            if (on) c.stroke_rounded({row.x - 3, row.y - 3, row.w + 6, row.h + 6}, 17, 3, t.focus);
            const int ty = row.y + (row.h - line) / 2;
            const int lw = gfx::text_width(Face::SansSemiBold, kBodyPx, r.label);
            gfx::draw_text(c, Face::SansSemiBold, kBodyPx, row.x + 30, ty, r.label, t.text);
            if (!r.value.empty()) {
                std::string v = r.value;
                if (r.adjust) v = "\xE2\x80\xB9  " + v + "  \xE2\x80\xBA";
                // Long values (paths) are shortened so they never reach the label.
                const int avail = row.w - 60 - lw - 40;
                v = gfx::ellipsize(Face::SansSemiBold, kBodyPx, v, avail);
                const int vw = gfx::text_width(Face::SansSemiBold, kBodyPx, v);
                gfx::draw_text(c, Face::SansSemiBold, kBodyPx, row.right() - 30 - vw, ty, v, on ? t.text : t.muted);
            }
            y += kRowH;
        }
        c.pop_clip();
        if (total > view_h) {
            const int h = std::max(40, view_h * view_h / total);
            const int at = view_top + (int)((int64_t)(view_h - h) * scroll_ / std::max(1, total - view_h));
            c.fill_rounded({1920 - kMarginX + 14, view_top, 6, view_h}, 3, gfx::with_alpha(t.text, 30));
            c.fill_rounded({1920 - kMarginX + 14, at, 6, h}, 3, gfx::with_alpha(t.text, 140));
        }
    }

private:
    static constexpr int kRowH = 76;
    static constexpr int kHeadingH = 52;
    int scroll_ = 0;
    int first_selectable() const {
        for (int i = 0; i < (int)rows_.size(); ++i)
            if (!rows_[i].heading) return i;
        return 0;
    }
    struct Row {
        std::string label, value;
        std::function<void()> activate;
        std::function<void(int)> adjust;
        bool heading = false;
    };

    void build() {
        auto cat = store::catalog();
        auto& cfg = cat->config();
        rows_.clear();
        auto onoff = [](bool b) { return std::string(b ? "On" : "Off"); };
        if (index_ < 0) index_ = 1;  // the first real row, after the heading

        rows_.push_back({"Downloads", "", nullptr, nullptr, true});
        rows_.push_back({"Download with", cfg.direct_download ? "ZPKG" : "The console (background)", nullptr,
            [cat](int) { cat->config().direct_download = !cat->config().direct_download; cat->save_config(); }, false});
        rows_.push_back({"Download destination", cfg.download_to_usb ? "USB drive" : "Console", [] { open_download_location_menu(); }, nullptr, false});
        rows_.push_back({"Connections per download", std::to_string(cfg.connections) + (cfg.connections == 1 ? " (slowest)" : ""), nullptr,
                         [cat](int dir) {
                             cat->config().connections =
                                 std::max(1, std::min(lib::kMaxConnectionsPerDownload, cat->config().connections + dir));
                             cat->save_config();
                         },
                         false});
        rows_.push_back({"Install after downloading", onoff(cfg.install_after), nullptr,
            [cat](int) { cat->config().install_after = !cat->config().install_after; cat->save_config(); }, false});
        rows_.push_back({"Delete PKG after successful install", onoff(cfg.cleanup_after_install), nullptr,
            [cat](int) { cat->config().cleanup_after_install = !cat->config().cleanup_after_install; cat->save_config(); }, false});
        rows_.push_back({"Content", "", nullptr, nullptr, true});
        rows_.push_back({"Game server", cat->server(), [cat] {
            open_keyboard("Address of the PC with your games", cat->server(), KeyboardKind::Url, [cat](const std::string& text) {
                const std::string address = lib::normalise_server_url(text);
                if (address.empty()) return;
                cat->set_server(address);
                cat->save_config();
                reload_catalog();
                app().toast("Reloading\xE2\x80\xA6");
            });
        }, nullptr, false});
        rows_.push_back({"Content sources", "", [] { open_content_sources(); }, nullptr, false});
        rows_.push_back({"Populate via web", onoff(cfg.populate_via_web), nullptr,
                         [cat](int) {
                             cat->config().populate_via_web = !cat->config().populate_via_web;
                             cat->save_config();
                         },
                         false});
        rows_.push_back({"Reload content lists", std::to_string(cat->total()) + " titles",
                         [] { reload_catalog(); app().toast("Reloading\xE2\x80\xA6"); }, nullptr, false});

        rows_.push_back({"Appearance", "", nullptr, nullptr, true});
        rows_.push_back({"Theme", theme_label(theme_id()), nullptr,
                         [cat](int dir) {
                             const int n = (int)ThemeId::Count;
                             set_theme((ThemeId)(((int)theme_id() + (dir < 0 ? n - 1 : 1)) % n));
                             cat->config().theme = theme_name(theme_id());
                             cat->save_config();
                         },
                         false});

        rows_.push_back({"System", "", nullptr, nullptr, true});
        rows_.push_back({"Debug logging", onoff(cfg.debug_log), nullptr,
                         [cat](int) {
                             cat->config().debug_log = !cat->config().debug_log;
                             lib::log_set_debug(cat->config().debug_log);
                             cat->save_config();
                         },
                         false});
        rows_.push_back({"About ZPKG", "", [] { open_about(); }, nullptr, false});
    }

    static void open_about();

    int tab_;
    std::vector<Row> rows_;
    int index_ = 1;  // start on the first real row (0 is a heading)
};

void SettingsScreen::open_about() {
    std::vector<MenuItem> items;
    items.push_back({"Close", nullptr, [] {}, nullptr});
    const std::string body =
        "ZPKG " LIB_VERSION_STR " - browse and install the packages on your own PC. Built by ZeeO. "
        "Its settings live in /data/ZPKG; downloads go to /data/pkg.\n\n"
        "Based on FPKGi+ by jw-notes - https://github.com/jw-notes. "
        "Based on Librarian by jw-notes - https://github.com/jw-notes/Librarian. "
        "Service credentials adapted from Itemzflow's libjbc helper by LM, Sleirsgoevy and Specter; "
        "https://github.com/LightningMods/Itemzflow. "
        "Free software under the GNU GPL v3; see the licenses folder in the package.";
    open_menu("About ZPKG", std::move(items), body);
}

// ---- the header's tabs: categories, Installed, then Downloads and Settings ----------------

std::vector<std::string> tab_names() {
    std::vector<std::string> names;
    for (Category c : visible_categories()) names.push_back(store::category_name(c));
    if (names.empty()) names.push_back("Store");
    else names.push_back("Installed");  // only once there are lists to match installs against
    names.push_back("Downloads");
    names.push_back("Settings");
    return names;
}

std::unique_ptr<Screen> make_tab_screen(int tab) {
    const auto cats = visible_categories();
    const int n = (int)cats.size();
    if (n == 0) {  // Store, Downloads, Settings
        if (tab == 2) return std::make_unique<SettingsScreen>(tab);
        if (tab == 1) return std::make_unique<DownloadsScreen>(tab);
        return std::make_unique<StoreScreen>(tab, Category::Games);
    }
    if (tab == n + 2) return std::make_unique<SettingsScreen>(tab);
    if (tab == n + 1) return std::make_unique<DownloadsScreen>(tab);
    if (tab == n) return std::make_unique<StoreScreen>(tab, Category::Games, true);
    return std::make_unique<StoreScreen>(tab, cats[tab]);
}

}  // namespace ui
