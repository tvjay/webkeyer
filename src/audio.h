// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// Audio of one channel: what the page plays (graphics' own sounds, sounds attached to layers) is
// captured from Chromium as 48 kHz stereo float and kept in a ring. The SDI, NDI and OMT outputs each
// read it with a cursor of their own, one video frame's worth of samples per frame, so the three
// outputs carry the same sound and never wait for each other.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

constexpr int kAudioRate = 48000;

// Samples that belong to video frame `frame` (0-based) of a stream with the frame rate rateN/rateD:
// the sample count is exact over time, so 59.94 fps alternates 800 and 801 samples.
inline int64_t audioSamplesUpTo(int64_t frame, int64_t rateN, int64_t rateD) { return frame * kAudioRate * rateD / rateN; }

class AudioBus {
 public:
  struct Reader {
    uint64_t cursor = 0;
    bool primed = false;
  };

  AudioBus() : buf_{std::vector<float>(kCap, 0.f), std::vector<float>(kCap, 0.f)} {}

  // Producer (the CEF audio thread): planar float, any channel count (mono is doubled, more than two
  // channels: the first two).
  void push(const float* const* data, int channels, int frames) {
    if (channels < 1 || frames < 1 || !data) return;
    float pk = 0;
    const float g = gain_.load();
    std::lock_guard<std::mutex> l(mu_);
    for (int i = 0; i < frames; ++i) {
      float a = data[0][i] * g, b = (channels > 1 ? data[1][i] : data[0][i]) * g;
      size_t p = (size_t)((write_ + i) % kCap);
      buf_[0][p] = a, buf_[1][p] = b;
      pk = std::max(pk, std::max(std::fabs(a), std::fabs(b)));
    }
    write_ += frames;
    packets_++;
    peak_ = std::max(pk, peak_ * 0.9f);
    lastPushMs_ = nowMs();
  }

  // Consumer: exactly n samples per channel into l and r (silence when nothing is playing).
  // A reader waits until a small cushion has built up before it starts playing, and starts over when it
  // runs dry, so a late packet never produces a crackle; if it falls far behind it skips ahead.
  void pull(Reader& rd, float* l, float* r, int n) {
    std::lock_guard<std::mutex> l2(mu_);
    uint64_t avail = write_ > rd.cursor ? write_ - rd.cursor : 0;
    if (avail > (uint64_t)kMaxLag) {   // far behind: jump to just behind the newest sound
      rd.cursor = write_ - kTarget;
      avail = kTarget;
    }
    if (!rd.primed) {
      if (avail >= (uint64_t)n + kCushion) rd.primed = true;
      else {
        if (avail == 0) rd.cursor = write_;   // nothing playing: stay level with the producer
        std::memset(l, 0, sizeof(float) * n);
        std::memset(r, 0, sizeof(float) * n);
        return;
      }
    }
    int have = (int)std::min<uint64_t>(avail, (uint64_t)n);
    for (int i = 0; i < have; ++i) {
      size_t p = (size_t)((rd.cursor + i) % kCap);
      l[i] = buf_[0][p], r[i] = buf_[1][p];
    }
    rd.cursor += have;
    if (have < n) {   // ran dry
      std::memset(l + have, 0, sizeof(float) * (n - have));
      std::memset(r + have, 0, sizeof(float) * (n - have));
      rd.primed = false;
    }
  }

  // Gain on everything captured (0 = silent): the on/off and volume of a web page graphic.
  void setGain(float g) { gain_ = std::max(0.f, std::min(1.f, g)); }

  void start(Reader& rd) {
    std::lock_guard<std::mutex> l(mu_);
    rd.cursor = write_;
    rd.primed = false;
  }

  // Status: is sound arriving (within the last second), and how loud (0..1, peak).
  bool active() const { return nowMs() - lastPushMs_.load() < 1000; }
  float peak() const {
    std::lock_guard<std::mutex> l(mu_);
    return active() ? peak_ : 0.f;
  }
  uint64_t packets() const {
    std::lock_guard<std::mutex> l(mu_);
    return packets_;
  }

 private:
  static int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  static constexpr size_t kCap = kAudioRate * 2;            // two seconds
  static constexpr int kCushion = kAudioRate * 30 / 1000;   // 30 ms
  static constexpr int kTarget = kAudioRate * 50 / 1000;
  static constexpr int kMaxLag = kAudioRate * 250 / 1000;
  mutable std::mutex mu_;
  std::vector<float> buf_[2];
  uint64_t write_ = 0, packets_ = 0;
  float peak_ = 0;
  std::atomic<int64_t> lastPushMs_{0};
  std::atomic<float> gain_{1.f};
};

// 16-bit interleaved from planar float (clipped), as DeckLink takes it.
inline void audioToS16(const float* l, const float* r, int n, int16_t* out) {
  auto cv = [](float v) { return (int16_t)std::lrintf(std::max(-1.f, std::min(1.f, v)) * 32767.f); };
  for (int i = 0; i < n; ++i) out[2 * i] = cv(l[i]), out[2 * i + 1] = cv(r[i]);
}
