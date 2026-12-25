// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZeeO. Part of ZPKG, which is based on FPKGi+ by jw-notes
// <https://github.com/jw-notes>. Additional terms under GPLv3 section 7 and
// third-party notices: see the NOTICE file.

#include "store/console_downloads.h"

#include <algorithm>
#include <map>

#include "core/fs.h"
#include "core/json.h"
#include "core/log.h"
#include "core/worker.h"
#include "platform/platform.h"
#include "store/homebrew_updates.h"
#include "store/installer.h"

namespace store {
namespace {

constexpr uint64_t kPollMs = 1500;
constexpr uint64_t kVerifyMs = 10000;             // how often the installed version is read
constexpr uint64_t kInstallWaitMs = 15 * 60000;   // then stop following a finished download
constexpr int kMissesUntilGone = 4;               // polls without an answer: the task was removed

struct Watch {
    int misses = 0;
    uint64_t installing_since = 0, checked = 0;
};

std::vector<ConsoleDownload> g_list;
std::map<std::string, Watch> g_watch;
std::vector<std::string> g_messages;
bool g_loaded = false;
uint64_t g_polled = 0, g_revision = 1;

std::string file_path() { return lib::join_path(platform::data_root(), "console-downloads.json"); }

void changed() {
    ++g_revision;
    platform::request_redraw();
}

void save() {
    lib::Json all = lib::Json::array();
    for (const auto& d : g_list) {
        if (d.task < 0) continue;
        auto r = lib::Json::object();
        r.set("url", d.item.url); r.set("id", d.item.title_id); r.set("name", d.item.name);
        r.set("version", d.item.version); r.set("cover", d.item.cover_url);
        r.set("size", (int64_t)d.item.size); r.set("category", (int)d.item.category);
        r.set("task", d.task);
        all.push(r);
    }
    if (!lib::write_file_atomic(file_path(), all.dump())) LOG("console downloads: could not save the list");
}

void load() {
    if (g_loaded) return;
    g_loaded = true;
    std::string bytes;
    bool ok = false;
    if (!lib::read_file(file_path(), bytes, 1 << 20)) return;
    const lib::Json all = lib::Json::parse(bytes, &ok);
    if (!ok || !all.is_array()) return;
    for (const auto& r : all.items()) {
        ConsoleDownload d;
        d.item.url = r["url"].str(); d.item.title_id = r["id"].str(); d.item.name = r["name"].str();
        d.item.version = r["version"].str(); d.item.cover_url = r["cover"].str();
        d.item.size = (uint64_t)r["size"].integer();
        const int64_t category = r["category"].integer();
        if (category < 0 || category >= (int64_t)Category::Count) continue;
        d.item.category = (Category)category;
        d.task = (int32_t)r["task"].integer(-1);
        d.state = ConsoleState::Downloading;
        d.total = d.item.size;
        if (d.task >= 0 && !d.item.url.empty()) g_list.push_back(d);
    }
}

ConsoleDownload* find(const std::string& url) {
    load();
    for (auto& d : g_list)
        if (d.item.url == url) return &d;
    return nullptr;
}

void drop(const std::string& url) {
    g_list.erase(std::remove_if(g_list.begin(), g_list.end(), [&](const ConsoleDownload& d) { return d.item.url == url; }),
                 g_list.end());
    g_watch.erase(url);
    save();
    changed();
}

// Add-ons carry no version on the console: their folder is all there is.
bool installed_now(const Item& item) {
    if (item.category == Category::DLC || item.category == Category::Themes) return is_installed(item);
    const std::string sfo = installed_app_sfo(item);
    return sfo_string(sfo, "TITLE_ID") == item.title_id &&
           compare_app_versions(sfo_string(sfo, "APP_VER"), item.version) == 0;
}

}  // namespace

bool console_download(const Item& item, std::string& problem) {
    if (!can_install_from_url()) {
        problem = "The console's download service is not available. " + installer_problem();
        return false;
    }
    if (ConsoleDownload* old = find(item.url)) {
        if (old->state != ConsoleState::Failed) {
            problem = "The console is already downloading " + item.name + ".";
            return false;
        }
        if (!console_download_stop(item.url, problem)) return false;
    }
    ConsoleDownload d;
    d.item = item;
    d.total = item.size;
    g_list.push_back(d);
    changed();
    lib::async<InstallResult>(
        nullptr, [item] { return install_from_url(item.url, item); },
        [item](InstallResult& r) {
            ConsoleDownload* mine = find(item.url);
            if (!mine) return;
            if (!r.ok && r.task_id < 0) {
                g_messages.push_back(r.message);
                drop(item.url);
                return;
            }
            mine->task = r.task_id;
            mine->state = r.ok ? ConsoleState::Downloading : ConsoleState::Failed;
            mine->message = r.ok ? "" : r.message;
            g_messages.push_back(r.ok ? "The console is downloading " + item.name + ". You can close ZPKG." : r.message);
            save();
            changed();
        });
    return true;
}

bool console_download_stop(const std::string& url, std::string& problem) {
    ConsoleDownload* d = find(url);
    if (!d) return true;
    if (d->task < 0) {
        problem = "The console is still starting this download. Try again in a moment.";
        return false;
    }
    if (!release_install_task(d->task, true, problem)) {
        problem = "The console did not remove it. Use Notifications > Downloads.";
        return false;
    }
    drop(url);
    return true;
}

const ConsoleDownload* console_download_of(const std::string& url) { return find(url); }

const std::vector<ConsoleDownload>& console_downloads() {
    load();
    return g_list;
}

uint64_t console_downloads_revision() { return g_revision; }

std::vector<std::string> console_downloads_tick() {
    load();
    std::vector<std::string> out;
    out.swap(g_messages);
    const uint64_t now = platform::now_ms();
    if (g_list.empty() || !installer_ready() || now - g_polled < kPollMs) return out;
    g_polled = now;
    std::vector<std::string> finished;
    for (auto& d : g_list) {
        if (d.task < 0) continue;
        Watch& w = g_watch[d.item.url];
        const InstallTaskProgress p = query_install_task(d.task);
        const ConsoleState before = d.state;
        const uint64_t done_before = d.done;
        if (p.state == InstallTaskState::Unknown) {
            // Gone from the console's list: finished and cleared, or cancelled there.
            if (++w.misses < kMissesUntilGone) continue;
            out.push_back(installed_now(d.item) ? d.item.name + " installed."
                                                : d.item.name + " is no longer in the console's downloads.");
            finished.push_back(d.item.url);
            continue;
        }
        w.misses = 0;
        if (p.state == InstallTaskState::Failed) {
            d.state = ConsoleState::Failed;
            d.message = p.message;
            if (before != ConsoleState::Failed) out.push_back(d.item.name + ": the console's download failed.");
        } else {
            d.done = p.done;
            if (p.total) d.total = p.total;
            const bool copied = p.state == InstallTaskState::Complete || (p.total > 0 && p.done >= p.total);
            d.state = copied ? ConsoleState::Installing : ConsoleState::Downloading;
            if (!copied) w.installing_since = 0;
            else if (!w.installing_since) w.installing_since = now;
            if (copied && (!w.checked || now - w.checked >= kVerifyMs)) {
                w.checked = now;
                const bool installed = installed_now(d.item);
                if (installed || now - w.installing_since >= kInstallWaitMs) {
                    out.push_back(installed ? d.item.name + " installed."
                                            : d.item.name + " was downloaded. Check Notifications > Downloads for its install.");
                    finished.push_back(d.item.url);
                }
            }
        }
        if (d.state != before || d.done != done_before) platform::request_redraw();
        if (d.state != before)
            LOG("console downloads: %s task %d state %d, %llu of %llu", d.item.title_id.c_str(), d.task, (int)d.state,
                (unsigned long long)d.done, (unsigned long long)d.total);
    }
    // The console keeps its own finished entry: removing it is left to the user.
    for (const auto& url : finished) drop(url);
    if (!finished.empty()) refresh_installed(true);
    return out;
}

}  // namespace store
