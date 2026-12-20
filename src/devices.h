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
// Why this key mode may not run in the card's current profile, or "" when it may: the card keyer needs the
// whole card in full duplex, two outputs need it in half duplex. Cards without a choice of profile are exempt.
std::string cardProfileProblem(const std::string& keyMode, const std::string& fillDevice, const std::string& keyDevice);
// Switches every sub-device of one card ("cardId" in the device list) to the full-duplex keying profile (full)
// or to the half-duplex one. Turn off the outputs on the card first. When it fails, the old profiles are put back.
// restart: the driver hides some sub-devices from this process now; a fresh process sees them all.
bool switchCardProfile(const std::string& cardId, bool full, std::string& err, bool& restart);
