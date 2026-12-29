// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// Load of the whole server's CPU, for the control page: {load, threads}; empty when the system doesn't tell.
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#include <algorithm>
#include <chrono>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>

inline nlohmann::ordered_json cpuStatus() {
  using Clock = std::chrono::steady_clock;
  static std::mutex mu;
  static nlohmann::ordered_json last = nlohmann::ordered_json::object();
  static unsigned long long total0 = 0, idle0 = 0;
  static Clock::time_point next{};
  std::lock_guard<std::mutex> l(mu);
  const auto now = Clock::now();
  if (now < next) return last;   // however many pages are open: the average since the last look, about a second ago
  next = now + std::chrono::milliseconds(900);
#ifdef __APPLE__
  static const host_t host = mach_host_self();
  host_cpu_load_info_data_t c;
  mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
  if (host_statistics(host, HOST_CPU_LOAD_INFO, (host_info_t)&c, &n) != KERN_SUCCESS) return last;
  const unsigned long long idle = c.cpu_ticks[CPU_STATE_IDLE];
  const unsigned long long total = idle + c.cpu_ticks[CPU_STATE_USER] + c.cpu_ticks[CPU_STATE_SYSTEM] + c.cpu_ticks[CPU_STATE_NICE];
#else
  std::ifstream f("/proc/stat");
  std::string cpu;
  unsigned long long v[8] = {0}, total = 0;   // user nice system idle iowait irq softirq steal
  f >> cpu;
  for (auto& x : v) f >> x, total += x;
  if (!f || cpu != "cpu") return last;
  const unsigned long long idle = v[3] + v[4];
#endif
  if (total > total0) {
    const double busy = 100.0 * (1.0 - (double)(idle - std::min(idle, idle0)) / (double)(total - total0));
    last = {{"load", (int)(std::max(0.0, busy) + 0.5)}, {"threads", std::thread::hardware_concurrency()}};
  }
  total0 = total, idle0 = idle;
  return last;
}
