// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "gpu.h"

#include <dlfcn.h>

#include <chrono>
#include <mutex>

using json = nlohmann::ordered_json;
using Clock = std::chrono::steady_clock;

namespace {

// The few parts of NVML used here (its interface is stable), so its header is not needed to build.
using Device = void*;
struct Utilization { unsigned gpu, memory; };
struct Memory { unsigned long long total, free, used; };

struct Nvml {
  int (*init)() = nullptr;
  int (*count)(unsigned*) = nullptr;
  int (*device)(unsigned, Device*) = nullptr;
  int (*name)(Device, char*, unsigned) = nullptr;
  int (*utilization)(Device, Utilization*) = nullptr;
  int (*memory)(Device, Memory*) = nullptr;
  int (*encoder)(Device, unsigned*, unsigned*) = nullptr;
  bool ready = false;

  void open() {
    static void* lib = nullptr;
    if (!lib) lib = dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return;
    auto get = [](auto& f, const char* n) { return (f = reinterpret_cast<std::decay_t<decltype(f)>>(dlsym(lib, n))) != nullptr; };
    ready = get(init, "nvmlInit_v2") && get(count, "nvmlDeviceGetCount_v2") && get(device, "nvmlDeviceGetHandleByIndex_v2") &&
            get(name, "nvmlDeviceGetName") && get(utilization, "nvmlDeviceGetUtilizationRates") &&
            get(memory, "nvmlDeviceGetMemoryInfo") && get(encoder, "nvmlDeviceGetEncoderUtilization") && init() == 0;
  }
};

}  // namespace

json gpuStatus() {
  static std::mutex mu;
  static Nvml nv;
  static json last = json::array();
  static Clock::time_point next{};
  std::lock_guard<std::mutex> l(mu);
  const auto now = Clock::now();
  if (now < next) return last;   // however many pages are open, the driver is asked once a second
  if (!nv.ready) nv.open();
  next = now + std::chrono::milliseconds(nv.ready ? 900 : 60000);   // no driver (yet): look again now and then
  last = json::array();
  unsigned n = 0;
  if (!nv.ready || nv.count(&n) != 0) return last;
  for (unsigned i = 0; i < n; ++i) {
    Device d = nullptr;
    Utilization u{};
    if (nv.device(i, &d) != 0 || nv.utilization(d, &u) != 0) continue;
    char name[96] = "GPU";
    nv.name(d, name, sizeof name);
    json g = {{"name", name}, {"load", u.gpu}};
    unsigned enc = 0, period = 0;
    if (nv.encoder(d, &enc, &period) == 0) g["encoder"] = enc;
    Memory m{};
    if (nv.memory(d, &m) == 0) g["memoryUsedMB"] = m.used >> 20, g["memoryTotalMB"] = m.total >> 20;
    last.push_back(g);
  }
  return last;
}
