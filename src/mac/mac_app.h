// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// macOS: the NSApplication that CEF needs (CefAppProtocol), its Dock icon, menu bar item and menus,
// and the main loop around it.
#include <functional>
#include <string>

void wkMacCreateApplication();
void wkMacSetPort(int port);                                     // where the control page is served
void wkMacSetStatusProvider(std::function<std::string()> fn);    // one line shown in the menu bar menu
void wkMacRunLoop();
