// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
// Display output is macOS only (src/mac/display_output.mm); elsewhere these do nothing.
#ifndef __APPLE__
#include "display_output.h"

using json = nlohmann::ordered_json;

json DisplaySettings::toJson() const { return {{"enabled", enabled}, {"fill", fill}, {"key", key}}; }
DisplaySettings DisplaySettings::fromJson(const json& j) {
  DisplaySettings s;
  if (j.is_object()) s.enabled = j.value("enabled", false), s.fill = j.value("fill", ""), s.key = j.value("key", "");
  return s;
}
json listDisplays() { return json::array(); }
bool DisplayOutput::start(const DisplaySettings&, const std::string&, int, int, double, FrameSource, Tick, std::string& err) {
  return err = "display output is only available on macOS", false;
}
void DisplayOutput::stop() {}
void DisplayOutput::run() {}
json DisplayOutput::status() const { return {{"running", false}, {"available", false}}; }
#endif
