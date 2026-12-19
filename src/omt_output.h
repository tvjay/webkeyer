// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// Open Media Transport (OMT) output: the channel's picture as one OMT source with alpha (premultiplied
// BGRA, as rendered), so fill and key travel together. Uses libomt (https://github.com/openmediatransport/libomt),
// loaded when the output starts; the app builds and runs without it.
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "audio.h"

struct OmtSettings {
  bool enabled = false;
  std::string name;  // OMT source name; empty = "WebKeyer <channel>"
  nlohmann::ordered_json toJson() const;
  static OmtSettings fromJson(const nlohmann::ordered_json& j);
};

class OmtOutput {
 public:
  // Copies the newest rendered frame (premultiplied BGRA, width*height*4) into dst and its number into seq.
  // When seq already is that number dst is left alone and the result is false.
  using FrameSource = std::function<bool(std::vector<uint8_t>& dst, uint64_t& seq)>;
  using Tick = std::function<void()>;

  ~OmtOutput() { stop(); }
  void setAudio(AudioBus* a) { audio_ = a; }   // sound sent with every video frame (set before start)
  bool start(const std::string& name, int width, int height, int rateN, int rateD, FrameSource src, Tick tick,
             std::string& err);
  void stop();
  bool running() const { return running_; }
  nlohmann::ordered_json status() const;

 private:
  void run();

  std::string name_, address_;
  int w_ = 0, h_ = 0, rateN_ = 30000, rateD_ = 1001;
  FrameSource src_;
  Tick tick_;
  AudioBus* audio_ = nullptr;
  AudioBus::Reader reader_;
  long long* sender_ = nullptr;  // omt_send_t*
  std::thread th_;
  std::atomic<bool> running_{false}, stopReq_{false};
  std::atomic<uint64_t> frames_{0};
  std::atomic<int> connections_{0};
  mutable std::mutex mu_;
  std::string error_;
};
