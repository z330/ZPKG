// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZeeO. Part of ZPKG, which is based on FPKGi+ by jw-notes
// <https://github.com/jw-notes>. Additional terms under GPLv3 section 7 and
// third-party notices: see the NOTICE file.

#pragma once
// Downloads the console does itself: the package's URL is handed to its
// background-transfer service (Bgft), which downloads and installs it with
// ZPKG closed or a game running. Only tasks started here are ever stopped.
// Everything is called on the main thread.
#include <string>
#include <vector>

#include "store/catalog.h"

namespace store {

enum class ConsoleState { Starting, Downloading, Installing, Failed };

struct ConsoleDownload {
    Item item;
    ConsoleState state = ConsoleState::Starting;
    int32_t task = -1;
    uint64_t done = 0, total = 0;
    std::string message;  // why it failed
    float progress() const { return total ? (float)((double)done / (double)total) : 0.f; }
};

// Registers the package on a worker thread; console_downloads_tick reports how
// it went. False (with `problem`) when it cannot be tried.
bool console_download(const Item& item, std::string& problem);
// Stops and removes the task. False (with `problem`) when the console refuses.
bool console_download_stop(const std::string& url, std::string& problem);
// Null when the console is not downloading this URL.
const ConsoleDownload* console_download_of(const std::string& url);
const std::vector<ConsoleDownload>& console_downloads();
// Changes when a download is added or removed.
uint64_t console_downloads_revision();
// Call every frame; asks the console every few seconds. Returns toasts.
std::vector<std::string> console_downloads_tick();

}  // namespace store
