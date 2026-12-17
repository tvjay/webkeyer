// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// Small helpers shared by several source files.
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

inline std::string readFile(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// 255/a in 16.16 fixed point, to un-premultiply: c = (c_premul * recip[a] + 32768) >> 16.
inline const uint32_t* recipTable() {
  static const std::array<uint32_t, 256> t = [] {
    std::array<uint32_t, 256> r{};
    for (int a = 1; a < 256; ++a) r[a] = (uint32_t)((255u << 16) / (uint32_t)a);
    return r;
  }();
  return t.data();
}
