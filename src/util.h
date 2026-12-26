// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// Small helpers shared by several source files.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

inline std::string readFile(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// Keeps a loop at a frame rate by sleeping, for the times when no SDK call does the pacing.
class FramePacer {
 public:
  FramePacer(int rateN, int rateD) : period_((int64_t)1000000000 * rateD / rateN) {}
  void wait() {
    next_ = std::max(next_ + period_, std::chrono::steady_clock::now());   // never tries to catch up
    std::this_thread::sleep_until(next_);
  }

 private:
  std::chrono::nanoseconds period_;
  std::chrono::steady_clock::time_point next_{};
};

// 255/a in 16.16 fixed point, to un-premultiply: c = (c_premul * recip[a] + 32768) >> 16.
inline const uint32_t* recipTable() {
  static const std::array<uint32_t, 256> t = [] {
    std::array<uint32_t, 256> r{};
    for (int a = 1; a < 256; ++a) r[a] = (uint32_t)((255u << 16) / (uint32_t)a);
    return r;
  }();
  return t.data();
}
