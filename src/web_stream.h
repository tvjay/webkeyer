// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// The channel's finished picture and sound as a video stream for the browser-source page (output.html).
// H.264 has no alpha, so every encoded picture is twice as high: the premultiplied color on top, the alpha
// as grey below; the page puts them together again. ffmpeg does the encoding (the picture on an NVIDIA GPU
// when there is one, else on the CPU), once per channel for all viewers, and only runs while there are any.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "audio.h"

class WebStream {
 public:
  struct Format {
    int width = 0, height = 0, rateN = 0, rateD = 1;
    bool operator==(const Format&) const = default;
  };
  // One message for a viewer: JSON text, or a piece of fragmented MP4.
  struct Msg {
    bool text = false, media = false, key = false;
    std::string data;
  };
  struct Viewer {
    std::deque<std::shared_ptr<const Msg>> q;
    bool needKey = false;   // fell behind: skip to the next key frame
    bool closed = false;
  };
  using FrameSource = std::function<bool(std::vector<uint8_t>& dst, uint64_t& seq)>;

  ~WebStream() { stop(); }
  // Set once, before the first viewer.
  void configure(AudioBus* audio, FrameSource src, std::function<Format()> format, std::function<void()> tick);

  std::shared_ptr<Viewer> join();   // starts the encoder when it is not running
  void leave(const std::shared_ptr<Viewer>& v);
  // The next message: 1 = got one, 0 = nothing within `ms`, -1 = the stream has ended.
  int next(Viewer& v, std::shared_ptr<const Msg>& out, int ms);
  void stop();
  nlohmann::ordered_json status() const;

 private:
  struct Proc {   // one ffmpeg
    int pid = -1, in = -1, out = -1;
    std::thread reader;
    std::string ftyp, moof;
    std::shared_ptr<const Msg> init;
  };
  void run();
  bool spawn(Proc& p, std::vector<std::string> args);
  bool startEncoders(const Format& f, int encoder);
  void finish(Proc& p);
  void feed(const Format& f, std::chrono::steady_clock::time_point start, bool& quit, bool& changed);
  void feedAudio(std::chrono::steady_clock::time_point start);
  void readLoop(Proc& p);
  void onBox(Proc& p, const std::string& type, std::string&& box);
  bool writeAll(int fd, const uint8_t* p, size_t n);
  void closeViewers(const std::string& error);
  void broadcast(std::shared_ptr<const Msg> m);   // mu_ held

  AudioBus* audio_ = nullptr;
  AudioBus::Reader reader_;
  FrameSource src_;
  std::function<Format()> format_;
  std::function<void()> tick_;

  std::mutex lifeMu_;   // starting and stopping
  std::thread th_;
  std::atomic<bool> stopReq_{false}, readerDone_{false}, gotInit_{false}, audioStop_{false};

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::shared_ptr<Viewer>> viewers_;
  bool running_ = false;
  std::shared_ptr<const Msg> hello_, init_;
  std::vector<std::shared_ptr<const Msg>> gop_;   // since the last key frame, so a new viewer starts at once
  Format fmt_;
  std::string encoder_, error_;
  uint64_t bytes_ = 0;
  std::atomic<uint64_t> frames_{0};
  std::atomic<int64_t> workUs_{0};

  Proc video_, sound_;
};
