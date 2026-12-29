// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// NDI output: the channel's picture as one NDI source with alpha (BGRA), so fill and key travel
// together. The NDI runtime (libndi.so.6) is loaded when the output starts; the app builds and runs
// without it, and the NDI SDK headers are only needed at build time (build.sh, NDI_SDK_DIR).
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "audio.h"

struct NdiSettings {
  bool enabled = false;
  std::string name;  // NDI source name; empty = "WebKeyer <channel>"
  nlohmann::ordered_json toJson() const;
  static NdiSettings fromJson(const nlohmann::ordered_json& j);
};

class NdiOutput {
 public:
  // Copies the newest rendered frame (premultiplied BGRA, width*height*4) into dst and its number into seq.
  // When seq already is that number dst is left alone and the result is false.
  using FrameSource = std::function<bool(std::vector<uint8_t>& dst, uint64_t& seq)>;
  using Tick = std::function<void()>;

  ~NdiOutput() { stop(); }
  void setAudio(AudioBus* a) { audio_ = a; }   // sound sent with every video frame (set before start)
  static bool compiledIn();  // built with the NDI headers
  bool start(const std::string& name, int width, int height, int rateN, int rateD, FrameSource src, Tick tick,
             std::string& err);
  void stop();
  bool running() const { return running_; }
  nlohmann::ordered_json status() const;

 private:
  void run();

  std::string name_;
  int w_ = 0, h_ = 0, rateN_ = 30000, rateD_ = 1001;
  FrameSource src_;
  Tick tick_;
  AudioBus* audio_ = nullptr;
  AudioBus::Reader reader_;
  [[maybe_unused]] void* sender_ = nullptr;  // NDIlib_send_instance_t (only used in builds with NDI)
  std::thread th_;
  std::atomic<bool> running_{false}, stopReq_{false};
  std::atomic<uint64_t> frames_{0};
  std::atomic<int> connections_{0};
  mutable std::mutex mu_;
  std::string error_;
};
