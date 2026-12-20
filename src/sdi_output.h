// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// SDI fill + key output through the DeckLink SDK (scheduled playback).
//   keyMode "dual":  fill on one output, key (alpha as luma) on a second output of the same card,
//                    scheduled frame-for-frame and checked against the card's reference clock.
//                    Needs the card in half duplex (Quad 2: 8 x half duplex).
//   keyMode "keyer": the card's own external keyer (IDeckLinkKeyer): one sub-device, fill on its
//                    output connector and key on its partner. Needs a profile with external keying
//                    (Quad 2: 4 x full duplex).
//   keyMode "fill":  fill only, over black (no key).
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "audio.h"

struct VideoMode {
  const char* name;      // "1080i50"
  const char* label;     // "1080i 50"
  uint32_t bmd;          // BMDDisplayMode
  int width, height;
  int64_t timeScale, frameDuration;  // frame rate = timeScale / frameDuration
  bool interlaced;
  double fps() const { return (double)timeScale / (double)frameDuration; }
};
const std::vector<VideoMode>& videoModes();
const VideoMode* findVideoMode(const std::string& name);

struct OutputSettings {
  std::string mode = "1080i50";
  std::string keyMode = "dual";
  std::string fillDevice, keyDevice;  // "pid-xxxxxxxx"
  bool premultiplied = true;          // fill as rendered (premultiplied by alpha) or un-premultiplied
  int keyerLevel = 255;               // card keyer only
  std::string background = "#000000"; // keyMode "fill" only: the color behind the graphics, "#rrggbb"
  nlohmann::ordered_json toJson() const;
  static OutputSettings fromJson(const nlohmann::ordered_json& j);
};

class SdiOutput {
 public:
  // Copies the newest rendered frame (premultiplied BGRA, width*height*4) into dst and its number into seq.
  // When seq already is that number dst is left alone and the result is false.
  using FrameSource = std::function<bool(std::vector<uint8_t>& dst, uint64_t& seq)>;
  // Called once per output frame, so the renderer can draw the next one in step with the output.
  using Tick = std::function<void()>;

  SdiOutput();
  ~SdiOutput();   // defined where StripePool is complete
  bool start(const OutputSettings& s, FrameSource src, Tick tick, std::string& err);
  void stop();
  bool running() const { return running_; }
  // Sound embedded in the fill output (48 kHz stereo, 16 bit); set before start. The key output carries none.
  void setAudio(AudioBus* a) { audio_ = a; }
  nlohmann::ordered_json status() const;
  // Device ids this output occupies, with their role ("fill", "key", "keyer").
  std::vector<std::pair<std::string, std::string>> claims() const;

  struct Lane;  // one DeckLink sub-device
  class StripePool;

 private:
  friend struct Lane;
  bool startOnce(std::string& err);
  void teardown();
  bool phaseLocked(int64_t& phaseUs) const;
  bool measure(int64_t& frameOffset, int64_t& phaseUs) const;
  void monitor();
  void onCompleted(Lane* lane, void* frame, int result);
  void scheduleNext();


  OutputSettings s_;
  const VideoMode* mode_ = nullptr;
  FrameSource src_;
  Tick tick_;
  AudioBus* audio_ = nullptr;
  AudioBus::Reader reader_;
  int64_t audioSent_ = 0;   // samples scheduled so far (stream time of the next audio)
  std::vector<float> pcm_;
  std::vector<int16_t> pcm16_;
  std::vector<std::unique_ptr<Lane>> lanes_;  // [0] = fill (master), [1] = key (dual mode)
  std::vector<uint8_t> latest_;
  uint64_t latestSeq_ = 0;   // number of the picture in latest_
  std::atomic<int64_t> workUs_{0};  // time to prepare the last output frame(s)
  mutable std::mutex mu_;   // also guards s_, mode_ and lastError_ against status()
  std::atomic<bool> running_{false};
  int64_t nextFrame_ = 0;
  std::atomic<uint64_t> late_{0}, dropped_{0}, scheduled_{0};
  std::atomic<int64_t> keyFrameOffset_{0}, keyPhaseUs_{0};
  std::atomic<bool> offsetKnown_{false};
  std::atomic<int> resyncs_{0};
  std::thread monitor_;
  std::atomic<bool> monitorRun_{false};
  std::mutex monMu_;
  std::condition_variable monCv_;   // wakes the monitor early on stop()
  std::unique_ptr<StripePool> pool_;   // persistent workers that convert the picture in stripes
  std::string lastError_;
};
