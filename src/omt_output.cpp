// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "omt_output.h"

#include <dlfcn.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

#include "libomt.h"
#include "util.h"

using json = nlohmann::ordered_json;

json OmtSettings::toJson() const { return {{"enabled", enabled}, {"name", name}}; }

OmtSettings OmtSettings::fromJson(const json& j) {
  OmtSettings s;
  if (!j.is_object()) return s;
  s.enabled = j.value("enabled", false);
  s.name = j.value("name", "");
  return s;
}

namespace {

struct Lib {
  omt_send_t* (*create)(const char*, OMTQuality) = nullptr;
  void (*destroy)(omt_send_t*) = nullptr;
  int (*send)(omt_send_t*, OMTMediaFrame*) = nullptr;
  int (*connections)(omt_send_t*) = nullptr;
  int (*getaddress)(omt_send_t*, char*, int) = nullptr;
};

std::mutex gMu;
Lib gLib;
bool gLoaded = false;
std::string gLibError;

// Loads libomt once (the result, or the reason it failed, is kept). It finds libvmx next to itself.
bool loadLib(std::string& err) {
  std::lock_guard<std::mutex> l(gMu);
  if (gLoaded) return true;
  if (!gLibError.empty()) return err = gLibError, false;
  std::vector<std::string> tries;
  if (const char* dir = getenv("OMT_RUNTIME_DIR")) tries.push_back(std::string(dir) + "/libomt.so");
  char exe[4096];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n > 0) {
    exe[n] = 0;
    std::string d = exe;
    tries.push_back(d.substr(0, d.rfind('/')) + "/libomt.so");
  }
  tries.push_back("libomt.so");
  tries.push_back("/usr/local/lib/libomt.so");
  tries.push_back("/usr/lib/libomt.so");
  // libomt is a .NET Native AOT library, which wants ICU for culture data unless told not to; it only
  // handles ASCII/UTF-8 names here, so skip ICU (a user's own setting wins).
  setenv("DOTNET_SYSTEM_GLOBALIZATION_INVARIANT", "1", 0);
  void* h = nullptr;
  for (auto& t : tries)
    if ((h = dlopen(t.c_str(), RTLD_LOCAL | RTLD_LAZY))) break;
  if (!h) {
    gLibError = "libomt.so was not found (see the README: Open Media Transport); set OMT_RUNTIME_DIR or put it next to the program";
    return err = gLibError, false;
  }
  *(void**)&gLib.create = dlsym(h, "omt_send_create");
  *(void**)&gLib.destroy = dlsym(h, "omt_send_destroy");
  *(void**)&gLib.send = dlsym(h, "omt_send");
  *(void**)&gLib.connections = dlsym(h, "omt_send_connections");
  *(void**)&gLib.getaddress = dlsym(h, "omt_send_getaddress");
  if (!gLib.create || !gLib.destroy || !gLib.send) {
    gLibError = "libomt.so lacks the send functions (wrong or old library)";
    return err = gLibError, false;
  }
  return gLoaded = true;
}

}  // namespace

bool OmtOutput::start(const std::string& name, int width, int height, int rateN, int rateD, FrameSource src, Tick tick,
                      std::string& err) {
  stop();
  if (!loadLib(err)) {
    std::lock_guard<std::mutex> l(mu_);
    error_ = err;
    return false;
  }
  omt_send_t* s = gLib.create(name.c_str(), OMTQuality_Default);
  if (!s) {
    err = "OMT sender '" + name + "' could not be created";
    std::lock_guard<std::mutex> l(mu_);
    error_ = err;
    return false;
  }
  sender_ = s;
  w_ = width, h_ = height, rateN_ = rateN, rateD_ = rateD;
  src_ = std::move(src), tick_ = std::move(tick);
  char addr[OMT_MAX_STRING_LENGTH] = {0};
  if (gLib.getaddress && gLib.getaddress(s, addr, sizeof addr) <= 0) addr[0] = 0;
  frames_ = 0, connections_ = 0;
  if (audio_) audio_->start(reader_);
  {
    std::lock_guard<std::mutex> l(mu_);
    error_.clear();
    name_ = name;
    address_ = addr;
  }
  stopReq_ = false;
  running_ = true;
  th_ = std::thread([this] { run(); });
  return true;
}

void OmtOutput::stop() {
  stopReq_ = true;
  if (th_.joinable()) th_.join();
  if (sender_) gLib.destroy(sender_);
  sender_ = nullptr;
  running_ = false;
}

void OmtOutput::run() {
  std::vector<uint8_t> buf((size_t)w_ * h_ * 4);
  OMTMediaFrame f;
  memset(&f, 0, sizeof f);
  f.Type = OMTFrameType_Video;
  f.Timestamp = -1;  // the sender stamps and paces frames to the frame rate
  f.Codec = OMTCodec_BGRA;
  f.Width = w_, f.Height = h_, f.Stride = w_ * 4;
  f.Flags = (OMTVideoFlags)(OMTVideoFlags_Alpha | OMTVideoFlags_PreMultiplied);
  f.FrameRateN = rateN_, f.FrameRateD = rateD_;
  f.AspectRatio = (float)w_ / (float)h_;
  f.ColorSpace = OMTColorSpace_BT709;
  f.Data = buf.data();
  f.DataLength = (int)buf.size();
  // Audio: planar 32-bit float ("FPA1"), the samples of this video frame (800/801 at 59.94, exact over time).
  std::vector<float> pcm;
  OMTMediaFrame af;
  memset(&af, 0, sizeof af);
  af.Type = OMTFrameType_Audio;
  af.Timestamp = -1;
  af.Codec = (OMTCodec)OMTCodec_FPA1;
  af.SampleRate = kAudioRate;
  af.Channels = 2;
  int64_t frameNo = 0, sent = 0;
  uint64_t seq = 0;   // picture in `buf`
  FramePacer pacer(rateN_, rateD_);
  bool idle = false;
  while (!stopReq_) {
    if (tick_) tick_();
    if (gLib.connections) connections_ = gLib.connections(sender_);
    ++frames_;
    // Nobody is receiving: don't compress pictures for no one (see NdiOutput::run).
    if (gLib.connections && connections_ == 0) {
      idle = true;
      pacer.wait();
      continue;
    }
    if (idle && audio_) audio_->start(reader_);
    idle = false;
    src_(buf, seq);   // premultiplied BGRA as rendered: sent as is, flagged premultiplied
    if (audio_) {
      int64_t upTo = audioSamplesUpTo(++frameNo, rateN_, rateD_);
      int n = (int)(upTo - sent);
      sent = upTo;
      pcm.assign((size_t)n * 2, 0.f);
      audio_->pull(reader_, pcm.data(), pcm.data() + n, n);
      af.SamplesPerChannel = n;
      af.Data = pcm.data();
      af.DataLength = n * 2 * (int)sizeof(float);
      gLib.send(sender_, &af);
    }
    gLib.send(sender_, &f);   // paced: returns after about one frame period
  }
}

json OmtOutput::status() const {
  std::lock_guard<std::mutex> l(mu_);
  json j = {{"running", running_.load()}};
  if (running_) {
    j["name"] = name_;
    if (!address_.empty()) j["address"] = address_;
    j["frames"] = frames_.load();
    j["connections"] = connections_.load();
  }
  if (!error_.empty()) j["error"] = error_;
  return j;
}
