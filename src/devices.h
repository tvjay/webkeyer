// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
#include <nlohmann/json.hpp>
#include <string>

class IDeckLink;

// DeckLink devices, named "pid-<persistent id hex>"; SDI connectors numbered from 1.
nlohmann::ordered_json listDeckLinkDevices();
// Opens a device by "pid-xxxxxxxx" (or a 1-based index "3"). Caller releases. nullptr if absent.
IDeckLink* openDeckLink(const std::string& id);
