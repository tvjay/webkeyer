// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// Display output (macOS): the channel's picture in a borderless full-screen window on a display, for a
// HDMI / DisplayPort / USB-C adapter. A display carries no alpha, so the fill goes to one display (over the
// background colour) and, optionally, the key (alpha as grey) to a second one, like SDI fill + key.
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

struct DisplaySettings {
  bool enabled = false;
  std::string fill;  // display id (see listDisplays); empty = none
  std::string key;   // display id for the key; empty = no key display
  nlohmann::ordered_json toJson() const;
  static DisplaySettings fromJson(const nlohmann::ordered_json& j);
};

// Displays that can be used: [{id, name, width, height, main}]. Empty off macOS.
nlohmann::ordered_json listDisplays();

struct FramePool;  // reusable frame buffers (display_output.mm)

class DisplayOutput {
 public:
  using FrameSource = std::function<bool(std::vector<uint8_t>& dst, uint64_t& seq)>;
  using Tick = std::function<void()>;

  ~DisplayOutput() { stop(); }
  // Starts the windows. background is "#rrggbb" (what the fill is drawn over).
  bool start(const DisplaySettings& s, const std::string& background, int width, int height, double fps, FrameSource src,
             Tick tick, std::string& err);
  void stop();
  bool running() const { return running_; }
  nlohmann::ordered_json status() const;

 private:
  void run();

  int w_ = 0, h_ = 0;
  double fps_ = 25;
  FrameSource src_;
  Tick tick_;
  void* fillWin_ = nullptr;  // opaque (ObjC objects, see display_output.mm)
  void* keyWin_ = nullptr;
  std::thread th_;
  std::atomic<bool> running_{false}, stopReq_{false};
  std::atomic<uint64_t> frames_{0};
  std::atomic<uint64_t> dropped_{0};      // frames not shown because the main thread was behind
  // Frames queued for the main thread. Shared with the queued blocks, so a block that runs late never touches a freed object.
  std::shared_ptr<std::atomic<int>> fillPending_ = std::make_shared<std::atomic<int>>(0), keyPending_ = std::make_shared<std::atomic<int>>(0);
  std::shared_ptr<FramePool> pool_;
};
