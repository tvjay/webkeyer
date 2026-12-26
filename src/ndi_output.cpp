// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "ndi_output.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "util.h"

using json = nlohmann::ordered_json;

json NdiSettings::toJson() const { return {{"enabled", enabled}, {"name", name}}; }

NdiSettings NdiSettings::fromJson(const json& j) {
  NdiSettings s;
  if (!j.is_object()) return s;
  s.enabled = j.value("enabled", false);
  s.name = j.value("name", "");
  return s;
}

#ifdef WEBKEYER_NDI

#include <dlfcn.h>
#include <unistd.h>

#include "Processing.NDI.Lib.h"

namespace {

std::mutex gLibMu;
const NDIlib_v6* gNdi = nullptr;
std::string gLibError;

// Loads libndi once; the result (or the reason it failed) is kept.
const NDIlib_v6* ndiLib(std::string& err) {
  std::lock_guard<std::mutex> l(gLibMu);
  if (gNdi) return gNdi;
  if (!gLibError.empty()) return err = gLibError, nullptr;
  std::vector<std::string> tries;
  if (const char* dir = getenv(NDILIB_REDIST_FOLDER)) tries.push_back(std::string(dir) + "/" + NDILIB_LIBRARY_NAME);
  tries.push_back("$ORIGIN");  // placeholder: the folder of the executable, resolved below
  tries.push_back(NDILIB_LIBRARY_NAME);
  tries.push_back("/usr/local/lib/" NDILIB_LIBRARY_NAME);
  tries.push_back("/usr/lib/" NDILIB_LIBRARY_NAME);
  tries.push_back("/usr/lib/x86_64-linux-gnu/" NDILIB_LIBRARY_NAME);
  tries.push_back("/usr/lib/aarch64-linux-gnu/" NDILIB_LIBRARY_NAME);
  char exe[4096];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
  std::string exeDir;
  if (n > 0) {
    exe[n] = 0;
    exeDir = exe;
    exeDir = exeDir.substr(0, exeDir.rfind('/'));
  }
  void* h = nullptr;
  for (auto& t : tries) {
    std::string p = t == "$ORIGIN" ? exeDir + "/" NDILIB_LIBRARY_NAME : t;
    if ((h = dlopen(p.c_str(), RTLD_LOCAL | RTLD_LAZY))) break;
  }
  if (!h) {
    gLibError = std::string("the NDI runtime (") + NDILIB_LIBRARY_NAME + ") is not installed; get it from https://ndi.video/tools/";
    return err = gLibError, nullptr;
  }
  const NDIlib_v6* (*load)(void) = nullptr;
  *(void**)&load = dlsym(h, "NDIlib_v6_load");
  const NDIlib_v6* lib = load ? load() : nullptr;
  if (!lib || !lib->initialize || !lib->initialize()) {
    gLibError = "the NDI runtime could not be initialised (unsupported CPU or an old version)";
    return err = gLibError, nullptr;
  }
  return gNdi = lib;
}

}  // namespace

bool NdiOutput::compiledIn() { return true; }

bool NdiOutput::start(const std::string& name, int width, int height, int rateN, int rateD, FrameSource src, Tick tick,
                      std::string& err) {
  stop();
  const NDIlib_v6* lib = ndiLib(err);
  if (!lib) {
    std::lock_guard<std::mutex> l(mu_);
    error_ = err;
    return false;
  }
  // clock_video: send_video blocks to the frame rate, which paces the renderer.
  NDIlib_send_create_t c(name.c_str(), nullptr, true, false);
  NDIlib_send_instance_t s = lib->send_create(&c);
  if (!s) {
    err = "NDI sender '" + name + "' could not be created";
    std::lock_guard<std::mutex> l(mu_);
    error_ = err;
    return false;
  }
  sender_ = s;
  {
    std::lock_guard<std::mutex> l(mu_);
    name_ = name;
  }
  w_ = width, h_ = height, rateN_ = rateN, rateD_ = rateD;
  src_ = std::move(src), tick_ = std::move(tick);
  frames_ = 0, connections_ = 0;
  if (audio_) audio_->start(reader_);
  {
    std::lock_guard<std::mutex> l(mu_);
    error_.clear();
  }
  stopReq_ = false;
  running_ = true;
  th_ = std::thread([this] { run(); });
  return true;
}

void NdiOutput::stop() {
  stopReq_ = true;
  if (th_.joinable()) th_.join();
  if (sender_ && gNdi) {
    gNdi->send_destroy((NDIlib_send_instance_t)sender_);
  }
  sender_ = nullptr;
  running_ = false;
}

void NdiOutput::run() {
  const NDIlib_v6* lib = gNdi;
  NDIlib_send_instance_t s = (NDIlib_send_instance_t)sender_;
  std::vector<uint8_t> in((size_t)w_ * h_ * 4), out(in.size());
  const uint32_t* recip = recipTable();
  NDIlib_video_frame_v2_t vf(w_, h_, NDIlib_FourCC_video_type_BGRA, rateN_, rateD_, (float)w_ / (float)h_,
                             NDIlib_frame_format_type_progressive, NDIlib_send_timecode_synthesize, out.data(), w_ * 4);
  // Audio: planar 32-bit float (FLTP), the samples of this video frame (800/801 at 59.94, exact over time).
  std::vector<float> pcm;
  int64_t frameNo = 0, sent = 0;
  uint64_t seq = 0;   // picture in `out`
  FramePacer pacer(rateN_, rateD_);
  bool idle = false;
  while (!stopReq_) {
    if (tick_) tick_();
    // Nobody is receiving: don't copy, convert and compress pictures for no one. The source stays visible on the
    // network, and the renderer keeps its pace.
    connections_ = lib->send_get_no_connections(s, 0);
    ++frames_;
    if (connections_ == 0) {
      idle = true;
      pacer.wait();
      continue;
    }
    if (idle && audio_) audio_->start(reader_);   // sound from now on, not what was played meanwhile
    idle = false;
    const bool fresh = src_(in, seq);
    if (audio_) {
      int64_t upTo = audioSamplesUpTo(++frameNo, rateN_, rateD_);
      int n = (int)(upTo - sent);
      sent = upTo;
      pcm.assign((size_t)n * 2, 0.f);
      audio_->pull(reader_, pcm.data(), pcm.data() + n, n);
      NDIlib_audio_frame_v3_t af(kAudioRate, 2, n, NDIlib_send_timecode_synthesize, NDIlib_FourCC_audio_type_FLTP,
                                 (uint8_t*)pcm.data(), n * (int)sizeof(float));
      lib->send_send_audio_v3(s, &af);
    }
    // Premultiplied BGRA from the renderer -> straight BGRA, which is what NDI carries. A picture that has
    // not changed is still there from last time.
    const uint8_t* p = in.data();
    uint8_t* d = out.data();
    for (size_t i = 0, n = fresh ? (size_t)w_ * h_ : 0; i < n; ++i, p += 4, d += 4) {
      uint32_t a = p[3];
      if (a == 255) { memcpy(d, p, 4); continue; }
      if (a == 0) { d[0] = d[1] = d[2] = d[3] = 0; continue; }
      uint32_t k = recip[a];
      d[0] = (uint8_t)std::min<uint32_t>(255, (p[0] * k + 32768) >> 16);
      d[1] = (uint8_t)std::min<uint32_t>(255, (p[1] * k + 32768) >> 16);
      d[2] = (uint8_t)std::min<uint32_t>(255, (p[2] * k + 32768) >> 16);
      d[3] = (uint8_t)a;
    }
    lib->send_send_video_v2(s, &vf);   // clocked: returns after one frame period
  }
}

#else  // built without the NDI headers

bool NdiOutput::compiledIn() { return false; }
bool NdiOutput::start(const std::string&, int, int, int, int, FrameSource, Tick, std::string& err) {
  err = "this build has no NDI support (rebuild with NDI_SDK_DIR set)";
  std::lock_guard<std::mutex> l(mu_);
  error_ = err;
  return false;
}
void NdiOutput::stop() { running_ = false; }
void NdiOutput::run() {}

#endif

json NdiOutput::status() const {
  std::lock_guard<std::mutex> l(mu_);
  json j = {{"available", compiledIn()}, {"running", running_.load()}};
  if (running_) {
    j["name"] = name_;
    j["frames"] = frames_.load();
    j["connections"] = connections_.load();
  }
  if (!error_.empty()) j["error"] = error_;
  return j;
}
