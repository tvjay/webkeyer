// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "sdi_output.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <condition_variable>

#include "DeckLinkAPI.h"
#include "devices.h"
#include "util.h"

using json = nlohmann::ordered_json;

const std::vector<VideoMode>& videoModes() {
  static const std::vector<VideoMode> m = {
      {"1080i50", "1080i 50", bmdModeHD1080i50, 1920, 1080, 25000, 1000, true},
      {"1080i5994", "1080i 59.94", bmdModeHD1080i5994, 1920, 1080, 30000, 1001, true},
      {"1080i60", "1080i 60", bmdModeHD1080i6000, 1920, 1080, 30000, 1000, true},
      {"1080p2398", "1080p 23.98", bmdModeHD1080p2398, 1920, 1080, 24000, 1001, false},
      {"1080p24", "1080p 24", bmdModeHD1080p24, 1920, 1080, 24000, 1000, false},
      {"1080p25", "1080p 25", bmdModeHD1080p25, 1920, 1080, 25000, 1000, false},
      {"1080p2997", "1080p 29.97", bmdModeHD1080p2997, 1920, 1080, 30000, 1001, false},
      {"1080p30", "1080p 30", bmdModeHD1080p30, 1920, 1080, 30000, 1000, false},
      {"1080p50", "1080p 50", bmdModeHD1080p50, 1920, 1080, 50000, 1000, false},
      {"1080p5994", "1080p 59.94", bmdModeHD1080p5994, 1920, 1080, 60000, 1001, false},
      {"1080p60", "1080p 60", bmdModeHD1080p6000, 1920, 1080, 60000, 1000, false},
      {"720p50", "720p 50", bmdModeHD720p50, 1280, 720, 50000, 1000, false},
      {"720p5994", "720p 59.94", bmdModeHD720p5994, 1280, 720, 60000, 1001, false},
      {"720p60", "720p 60", bmdModeHD720p60, 1280, 720, 60000, 1000, false},
  };
  return m;
}

const VideoMode* findVideoMode(const std::string& name) {
  for (auto& m : videoModes())
    if (name == m.name) return &m;
  return nullptr;
}

json OutputSettings::toJson() const {
  return {{"mode", mode}, {"keyMode", keyMode}, {"fillDevice", fillDevice}, {"keyDevice", keyDevice},
          {"premultiplied", premultiplied}, {"keyerLevel", keyerLevel}, {"background", background}};
}

namespace {
// "#rrggbb" (any case) -> r, g, b; false for anything else.
bool parseHexColor(const std::string& s, int& r, int& g, int& b) {
  if (s.size() != 7 || s[0] != '#') return false;
  for (size_t i = 1; i < 7; ++i)
    if (!isxdigit((unsigned char)s[i])) return false;
  r = (int)strtol(s.substr(1, 2).c_str(), nullptr, 16);
  g = (int)strtol(s.substr(3, 2).c_str(), nullptr, 16);
  b = (int)strtol(s.substr(5, 2).c_str(), nullptr, 16);
  return true;
}
}  // namespace

OutputSettings OutputSettings::fromJson(const json& j) {
  OutputSettings s;
  if (!j.is_object()) return s;
  s.mode = j.value("mode", s.mode);
  s.keyMode = j.value("keyMode", s.keyMode);
  s.fillDevice = j.value("fillDevice", "");
  s.keyDevice = j.value("keyDevice", "");
  s.premultiplied = j.value("premultiplied", true);
  s.keyerLevel = std::max(0, std::min(255, j.value("keyerLevel", 255)));
  int r, g, b;
  std::string bg = j.contains("background") && j["background"].is_string() ? j["background"].get<std::string>() : s.background;
  if (parseHexColor(bg, r, g, b)) {
    char hex[8];
    snprintf(hex, sizeof hex, "#%02x%02x%02x", r, g, b);  // stored in one spelling
    s.background = hex;
  }
  return s;
}

// ---------------------------------------------------------------------------------------------

struct SdiOutput::Lane : public IDeckLinkVideoOutputCallback {
  SdiOutput* owner = nullptr;
  std::string deviceId, role;
  IDeckLink* dl = nullptr;
  IDeckLinkOutput* out = nullptr;
  IDeckLinkKeyer* keyer = nullptr;
  struct Slot {
    IDeckLinkMutableVideoFrame* frame = nullptr;
    bool busy = false;
    bool filled = false;   // holds picture number `seq`, already converted for this output
    uint64_t seq = 0;
  };
  std::vector<Slot> pool;
  bool yuv = false;  // frames are 8-bit YUV 4:2:2 (the card doesn't take BGRA in this mode)
  bool enabled = false, started = false;
  bool audio = false;  // embedded audio is on this output

  ~Lane() { release(); }  // a lane that fails half-way through start must give the output back too

  HRESULT QueryInterface(REFIID, LPVOID* ppv) override {
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG AddRef() override { return 1; }
  ULONG Release() override { return 1; }
  HRESULT ScheduledFrameCompleted(IDeckLinkVideoFrame* f, BMDOutputFrameCompletionResult r) override {
    owner->onCompleted(this, f, (int)r);
    return S_OK;
  }
  HRESULT ScheduledPlaybackHasStopped() override { return S_OK; }

  Slot* slotOf(void* f) {
    for (auto& s : pool)
      if ((void*)s.frame == f) return &s;
    return nullptr;
  }
  Slot* freeSlot() {
    for (auto& s : pool)
      if (!s.busy) return &s;
    return nullptr;
  }
  void release() {
    if (out) {
      if (started) out->StopScheduledPlayback(0, nullptr, 0);
      out->SetScheduledFrameCompletionCallback(nullptr);
      if (audio) out->DisableAudioOutput();
      if (enabled) out->DisableVideoOutput();
    }
    if (keyer) {
      keyer->Disable();
      keyer->Release();
    }
    for (auto& s : pool)
      if (s.frame) s.frame->Release();
    pool.clear();
    if (out) out->Release();
    if (dl) dl->Release();
    out = nullptr, keyer = nullptr, dl = nullptr;
    enabled = started = audio = false;
  }
};

namespace {

const uint32_t* const gRecip = recipTable();  // 255/a in 16.16, to un-premultiply
uint8_t gKeyLuma[256];  // alpha -> video-level luma (16..235)
struct TablesInit {
  TablesInit() {
    for (int a = 0; a < 256; ++a) gKeyLuma[a] = (uint8_t)(16 + (a * 219 + 127) / 255);
  }
} gTablesInit;

inline void unpremul(const uint8_t* s, int& b, int& g, int& r) {
  uint32_t k = gRecip[s[3]];
  b = (int)std::min<uint32_t>(255, (s[0] * k + 32768) >> 16);
  g = (int)std::min<uint32_t>(255, (s[1] * k + 32768) >> 16);
  r = (int)std::min<uint32_t>(255, (s[2] * k + 32768) >> 16);
}

// Writes rows [y0, y1) of one output picture straight from the rendered frame (premultiplied BGRA).
//   key:      alpha as a grey picture.  fill: the picture, optionally un-premultiplied.
//   yuv:      8-bit UYVY 4:2:2, BT.709 video levels; else BGRA (the card converts).
// bg (fill only, else null): 3 x 256 bytes, the background color (B, G, R) scaled by how see-through each alpha is;
// the fill is then the picture over that color instead of over black.
void renderRows(const uint8_t* src, uint8_t* dst, int w, int y0, int y1, bool key, bool yuv, bool straight, const uint8_t* bg) {
  for (int y = y0; y < y1; ++y) {
    const uint8_t* p = src + (size_t)y * w * 4;
    if (!yuv) {
      uint8_t* o = dst + (size_t)y * w * 4;
      if (key) {
        uint32_t* k = (uint32_t*)o;
        for (int x = 0; x < w; ++x) k[x] = 0xFF000000u | ((uint32_t)p[x * 4 + 3] * 0x010101u);
      } else if (bg) {
        const uint8_t *tb = bg, *tg = bg + 256, *tr = bg + 512;
        for (int x = 0; x < w; ++x, p += 4, o += 4) {
          int inv = 255 - p[3];
          o[0] = (uint8_t)std::min(255, p[0] + tb[inv]);
          o[1] = (uint8_t)std::min(255, p[1] + tg[inv]);
          o[2] = (uint8_t)std::min(255, p[2] + tr[inv]);
          o[3] = 255;
        }
      } else if (!straight) {
        memcpy(o, p, (size_t)w * 4);
      } else {
        for (int x = 0; x < w; ++x, p += 4, o += 4) {
          int b, g, r;
          unpremul(p, b, g, r);
          o[0] = (uint8_t)b, o[1] = (uint8_t)g, o[2] = (uint8_t)r, o[3] = p[3];
        }
      }
      continue;
    }
    uint8_t* o = dst + (size_t)y * w * 2;
    if (key) {
      for (int x = 0; x < w; x += 2, p += 8, o += 4) {
        o[0] = 128, o[1] = gKeyLuma[p[3]], o[2] = 128, o[3] = gKeyLuma[p[7]];
      }
      continue;
    }
    for (int x = 0; x < w; x += 2, p += 8, o += 4) {
      int b0 = p[0], g0 = p[1], r0 = p[2], b1 = p[4], g1 = p[5], r1 = p[6];
      if (bg) {
        int i0 = 255 - p[3], i1 = 255 - p[7];
        b0 = std::min(255, b0 + bg[i0]), g0 = std::min(255, g0 + bg[256 + i0]), r0 = std::min(255, r0 + bg[512 + i0]);
        b1 = std::min(255, b1 + bg[i1]), g1 = std::min(255, g1 + bg[256 + i1]), r1 = std::min(255, r1 + bg[512 + i1]);
      } else if (straight) {
        unpremul(p, b0, g0, r0), unpremul(p + 4, b1, g1, r1);
      }
      int r = (r0 + r1) >> 1, g = (g0 + g1) >> 1, b = (b0 + b1) >> 1;
      o[0] = (uint8_t)(((-26 * r - 87 * g + 113 * b + 128) >> 8) + 128);
      o[1] = (uint8_t)(((47 * r0 + 157 * g0 + 16 * b0 + 128) >> 8) + 16);
      o[2] = (uint8_t)(((113 * r - 103 * g - 10 * b + 128) >> 8) + 128);
      o[3] = (uint8_t)(((47 * r1 + 157 * g1 + 16 * b1 + 128) >> 8) + 16);
    }
  }
}

}  // namespace

// A few parked worker threads that run one batch of jobs at a time (instead of creating threads per
// frame). run() is called with the output lock held, so batches never overlap.
class SdiOutput::StripePool {
 public:
  explicit StripePool(int n) {
    for (int i = 0; i < n; ++i) threads_.emplace_back([this] { loop(); });
  }
  ~StripePool() {
    {
      std::lock_guard<std::mutex> l(mu_);
      quit_ = true;
    }
    cv_.notify_all();
    for (auto& t : threads_) t.join();
  }
  void run(const std::vector<std::function<void()>>& jobs) {
    if (jobs.empty()) return;
    std::unique_lock<std::mutex> l(mu_);
    jobs_ = &jobs;
    next_ = 0;
    pending_ = jobs.size();
    cv_.notify_all();
    done_.wait(l, [&] { return pending_ == 0; });
    jobs_ = nullptr;
  }

 private:
  void loop() {
    std::unique_lock<std::mutex> l(mu_);
    for (;;) {
      cv_.wait(l, [&] { return quit_ || (jobs_ && next_ < jobs_->size()); });
      if (quit_) return;
      const auto& job = (*jobs_)[next_++];
      l.unlock();
      job();
      l.lock();
      if (--pending_ == 0) done_.notify_all();
    }
  }
  std::mutex mu_;
  std::condition_variable cv_, done_;
  std::vector<std::thread> threads_;
  const std::vector<std::function<void()>>* jobs_ = nullptr;
  size_t next_ = 0, pending_ = 0;
  bool quit_ = false;
};

SdiOutput::SdiOutput() = default;
SdiOutput::~SdiOutput() { stop(); }

bool SdiOutput::start(const OutputSettings& s, FrameSource src, Tick tick, std::string& err) {
  stop();
  {
    std::lock_guard<std::mutex> l(mu_);
    s_ = s;
    mode_ = findVideoMode(s.mode);
  }
  if (!mode_) return err = "unknown video mode " + s.mode, false;
  if (s.fillDevice.empty()) return err = "choose a fill output", false;
  if (s.keyMode == "dual") {
    if (s.keyDevice.empty()) return err = "choose a key output", false;
    if (s.keyDevice == s.fillDevice) return err = "fill and key must be different outputs", false;
  } else if (s.keyMode != "keyer" && s.keyMode != "fill") {
    return err = "unknown key mode " + s.keyMode, false;
  }
  err = cardProfileProblem(s.keyMode, s.fillDevice, s.keyDevice);
  if (!err.empty()) {
    std::lock_guard<std::mutex> l(mu_);
    lastError_ = err;
    return false;
  }
  src_ = std::move(src);
  tick_ = std::move(tick);
  resyncs_ = 0;
  if (!startOnce(err)) {
    teardown();
    std::lock_guard<std::mutex> l(mu_);
    lastError_ = err;
    return false;
  }
  {
    std::lock_guard<std::mutex> l(mu_);
    lastError_.clear();
  }
  {
    std::lock_guard<std::mutex> ml(monMu_);
    monitorRun_ = true;
  }
  monitor_ = std::thread([this] { monitor(); });
  return true;
}

bool SdiOutput::startOnce(std::string& err) {
  std::lock_guard<std::mutex> l(mu_);
  size_t px = (size_t)mode_->width * mode_->height * 4;
  latest_.assign(px, 0);
  latestSeq_ = 0;
  late_ = dropped_ = scheduled_ = 0;
  offsetKnown_ = false;
  keyFrameOffset_ = 0;
  keyPhaseUs_ = 0;

  std::vector<std::pair<std::string, std::string>> want = {{s_.fillDevice, s_.keyMode == "keyer" ? "keyer" : "fill"}};
  if (s_.keyMode == "dual") want.push_back({s_.keyDevice, "key"});
  for (auto& w : want) {
    auto lane = std::make_unique<Lane>();
    lane->owner = this;
    lane->deviceId = w.first;
    lane->role = w.second;
    lane->dl = openDeckLink(w.first);
    if (!lane->dl) return err = "DeckLink output " + w.first + " not found", false;
    if (lane->dl->QueryInterface(IID_IDeckLinkOutput, (void**)&lane->out) != S_OK)
      return err = w.first + " cannot output video in the card's current profile", false;
    BMDSupportedVideoModeFlags flags = w.second == "keyer" ? bmdSupportedVideoModeKeying : bmdSupportedVideoModeDefault;
    auto supports = [&](BMDPixelFormat pf) {
      bool ok = false;
      return lane->out->DoesSupportVideoMode(bmdVideoConnectionUnspecified, mode_->bmd, pf, bmdNoVideoOutputConversion,
                                             flags, nullptr, &ok) == S_OK &&
             ok;
    };
    // BGRA when the card takes it (it converts to YUV itself); else our own 8-bit 4:2:2 conversion.
    // The card keyer needs BGRA: the alpha channel is the key.
    if (!supports(bmdFormat8BitBGRA)) {
      if (w.second == "keyer" || !supports(bmdFormat8BitYUV))
        return err = std::string(mode_->label) + (w.second == "keyer" ? " with keying" : "") + " is not supported on " + w.first,
               false;
      lane->yuv = true;
    }
    if (w.second == "keyer") {
      if (lane->dl->QueryInterface(IID_IDeckLinkKeyer, (void**)&lane->keyer) != S_OK)
        return err = "the card keyer is not available on " + w.first +
                     " (external keying needs the full-duplex profile; use two outputs instead)",
               false;
    }
    HRESULT hr = lane->out->EnableVideoOutput(mode_->bmd, bmdVideoOutputFlagDefault);
    if (hr != S_OK)
      return err = w.first + " is in use by another application (or the output cannot be enabled)", false;
    lane->enabled = true;
    // Embedded audio goes out on the fill (or keyer) output, scheduled in step with the video.
    if (audio_ && w.second != "key") {
      HRESULT ah = lane->out->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, 2,
                                                bmdAudioOutputStreamTimestamped);
      if (ah == S_OK) lane->audio = true;
      else fprintf(stderr, "output: audio could not be enabled on %s (0x%08x); video only\n", w.first.c_str(), (unsigned)ah);
    }
    if (lane->keyer) {
      if (lane->keyer->Enable(true) != S_OK)
        return err = "cannot turn on external keying on " + w.first + " (needs the full-duplex profile)", false;
      lane->keyer->SetLevel((uint8_t)s_.keyerLevel);
    }
    lane->out->SetScheduledFrameCompletionCallback(lane.get());
    lane->pool.resize(10);
    for (auto& slot : lane->pool) {
      if (lane->out->CreateVideoFrame(mode_->width, mode_->height, mode_->width * (lane->yuv ? 2 : 4),
                                      lane->yuv ? bmdFormat8BitYUV : bmdFormat8BitBGRA, bmdFrameFlagDefault,
                                      &slot.frame) != S_OK)
        return err = "cannot allocate video frames on " + w.first, false;
    }
    lanes_.push_back(std::move(lane));
  }

  // Preroll: a few frames on every lane at the same stream times, then start the lanes back to back
  // so they all begin on the same frame boundary of the card's clock.
  nextFrame_ = 0;
  audioSent_ = 0;
  if (audio_) audio_->start(reader_);
  for (int i = 0; i < 4; ++i) scheduleNext();
  for (auto& lane : lanes_) {
    if (lane->out->StartScheduledPlayback(0, mode_->timeScale, 1.0) != S_OK)
      return err = "cannot start playback on " + lane->deviceId, false;
    lane->started = true;
  }
  running_ = true;
  return true;
}

// Sub-frame phase of the key output against the fill output, from each output's own video timing
// (GetHardwareReferenceClock: time into the current frame). Called with mu_ held.
bool SdiOutput::phaseLocked(int64_t& phaseUs) const {
  if (lanes_.size() < 2) return false;
  BMDTimeValue hw[2], tif[2], tpf[2];
  for (int i = 0; i < 2; ++i)
    if (lanes_[i]->out->GetHardwareReferenceClock(1000000, &hw[i], &tif[i], &tpf[i]) != S_OK || tpf[i] <= 0) return false;
  int64_t dur = tpf[0];
  int64_t d = ((hw[1] - tif[1]) - (hw[0] - tif[0])) % dur;
  if (d < 0) d += dur;
  if (d > dur / 2) d -= dur;
  phaseUs = d;
  return true;
}

void SdiOutput::teardown() {
  std::vector<std::unique_ptr<Lane>> lanes;
  {
    std::lock_guard<std::mutex> l(mu_);
    running_ = false;
    lanes.swap(lanes_);
  }
  // Release outside the lock: StopScheduledPlayback waits for callbacks that take the lock.
  for (auto& lane : lanes) lane->release();
}

void SdiOutput::stop() {
  {
    std::lock_guard<std::mutex> l(monMu_);
    monitorRun_ = false;
  }
  monCv_.notify_all();
  if (monitor_.joinable()) monitor_.join();
  teardown();
}

// Called with mu_ held.
void SdiOutput::scheduleNext() {
  if (lanes_.empty()) return;
  std::vector<Lane::Slot*> slots;
  for (auto& lane : lanes_) {
    Lane::Slot* s = lane->freeSlot();
    if (!s) return;  // all frames still queued: skip this tick, the next completion retries
    slots.push_back(s);
  }
  auto t0 = std::chrono::steady_clock::now();
  if (src_) src_(latest_, latestSeq_);

  // Write every lane's picture straight into its DeckLink frame, in horizontal stripes on a few
  // threads (two 1080p pictures at 59.94 must fit well inside one frame time).
  std::vector<IDeckLinkVideoBuffer*> bufs(lanes_.size(), nullptr);
  std::vector<uint8_t*> dst(lanes_.size(), nullptr);
  for (size_t i = 0; i < lanes_.size(); ++i) {
    if (slots[i]->filled && slots[i]->seq == latestSeq_) continue;   // the picture has not changed: it is still in there
    void* p = nullptr;
    if (slots[i]->frame->QueryInterface(IID_IDeckLinkVideoBuffer, (void**)&bufs[i]) == S_OK &&
        bufs[i]->StartAccess(bmdBufferAccessWrite) == S_OK && bufs[i]->GetBytes(&p) == S_OK)
      dst[i] = (uint8_t*)p;
  }
  const int stripes = 4, w = mode_->width, h = mode_->height;
  if (!pool_) pool_ = std::make_unique<StripePool>(4);
  // Fill only with a background color: the fill is the picture over that color (not over black).
  uint8_t bgTab[768];
  const uint8_t* bgp = nullptr;
  int bgR = 0, bgG = 0, bgB = 0;
  if (s_.keyMode == "fill" && parseHexColor(s_.background, bgR, bgG, bgB) && (bgR || bgG || bgB)) {
    for (int inv = 0; inv < 256; ++inv) {
      bgTab[inv] = (uint8_t)((bgB * inv + 127) / 255);
      bgTab[256 + inv] = (uint8_t)((bgG * inv + 127) / 255);
      bgTab[512 + inv] = (uint8_t)((bgR * inv + 127) / 255);
    }
    bgp = bgTab;
  }
  std::vector<std::function<void()>> jobs;
  for (size_t i = 0; i < lanes_.size(); ++i) {
    if (!dst[i]) continue;
    bool key = lanes_[i]->role == "key", yuv = lanes_[i]->yuv, straight = !s_.premultiplied && !key;
    for (int s = 0; s < stripes; ++s) {
      int y0 = h * s / stripes, y1 = h * (s + 1) / stripes;
      jobs.emplace_back([=, this] { renderRows(latest_.data(), dst[i], w, y0, y1, key, yuv, straight, key ? nullptr : bgp); });
    }
  }
  pool_->run(jobs);
  for (size_t i = 0; i < lanes_.size(); ++i) {
    if (!bufs[i]) continue;
    if (dst[i]) {
      bufs[i]->EndAccess(bmdBufferAccessWrite);
      slots[i]->filled = true;
      slots[i]->seq = latestSeq_;
    }
    bufs[i]->Release();
  }

  for (size_t i = 0; i < lanes_.size(); ++i) {
    Lane* lane = lanes_[i].get();
    if (lane->out->ScheduleVideoFrame(slots[i]->frame, nextFrame_ * mode_->frameDuration, mode_->frameDuration,
                                      mode_->timeScale) == S_OK) {
      slots[i]->busy = true;
    }
  }
  // Audio of this frame: its share of 48 kHz samples (800/801 at 59.94); stream time = sample count.
  if (audio_ && lanes_[0]->audio) {
    int64_t upTo = audioSamplesUpTo(nextFrame_ + 1, mode_->timeScale, mode_->frameDuration);
    int n = (int)(upTo - audioSent_);
    if (n > 0) {
      pcm_.assign((size_t)n * 2, 0.f);
      pcm16_.resize((size_t)n * 2);
      audio_->pull(reader_, pcm_.data(), pcm_.data() + n, n);
      audioToS16(pcm_.data(), pcm_.data() + n, n, pcm16_.data());
      uint32_t written = 0;
      lanes_[0]->out->ScheduleAudioSamples(pcm16_.data(), (uint32_t)n, (BMDTimeValue)audioSent_, kAudioRate, &written);
    }
    audioSent_ = upTo;
  }
  ++nextFrame_;
  workUs_ = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
  ++scheduled_;
}

void SdiOutput::onCompleted(Lane* lane, void* frame, int result) {
  bool master;
  {
    std::lock_guard<std::mutex> l(mu_);
    if (!running_ && lanes_.empty()) return;
    master = !lanes_.empty() && lanes_[0].get() == lane;
    if (Lane::Slot* slot = lane->slotOf(frame)) slot->busy = false;
    if (result == bmdOutputFrameDisplayedLate) ++late_;
    else if (result == bmdOutputFrameDropped) ++dropped_;
    if (!running_ || result == bmdOutputFrameFlushed || !master) return;
    // Keep 3-4 frames queued (catches up after a hiccup), then let the renderer draw the next frame.
    uint32_t buffered = 0;
    lanes_[0]->out->GetBufferedVideoFrameCount(&buffered);
    int toSchedule = buffered < 3 ? (int)(4 - buffered) : 1;
    for (int i = 0; i < toSchedule; ++i) scheduleNext();
  }
  if (tick_) tick_();
}

// Key/fill alignment (dual mode), measured twice a second on a thread of its own:
//  - frames: which stream frame each output is showing now (GetScheduledStreamTime) must match;
//  - phase:  the sub-frame offset of the two outputs' video timing (the card keeps its outputs
//            phase-locked; a few microseconds is normal).
// One frame or more out: both outputs are restarted (never from inside an SDK callback).
bool SdiOutput::measure(int64_t& frameOffset, int64_t& phaseUs) const {
  if (lanes_.size() < 2) return false;
  BMDTimeValue st[2];
  double speed;
  for (int i = 0; i < 2; ++i)
    if (lanes_[i]->out->GetScheduledStreamTime(mode_->timeScale, &st[i], &speed) != S_OK) return false;
  if (!phaseLocked(phaseUs)) return false;
  frameOffset = (int64_t)std::llround((double)(st[0] - st[1]) / (double)mode_->frameDuration);
  return true;
}

void SdiOutput::monitor() {
  while (monitorRun_) {
    {
      std::unique_lock<std::mutex> ml(monMu_);
      monCv_.wait_for(ml, std::chrono::milliseconds(500), [&] { return !monitorRun_.load(); });
    }
    if (!monitorRun_ || !running_ || s_.keyMode != "dual") continue;
    int64_t frames = 0, phase = 0;
    bool ok;
    {
      std::lock_guard<std::mutex> l(mu_);
      ok = scheduled_ > 8 && measure(frames, phase);
    }
    if (!ok) continue;
    keyFrameOffset_ = frames;
    keyPhaseUs_ = phase;
    offsetKnown_ = true;
    double durUs = 1e6 * (double)mode_->frameDuration / (double)mode_->timeScale;
    if ((frames != 0 || std::fabs((double)phase) > durUs / 4) && resyncs_ < 3) {
      ++resyncs_;
      fprintf(stderr, "output: key is %lld frame(s) and %lld us off fill; restarting both outputs (try %d)\n",
              (long long)frames, (long long)phase, resyncs_.load());
      offsetKnown_ = false;
      teardown();
      std::string err;
      if (!startOnce(err)) {
        fprintf(stderr, "output: restart failed: %s\n", err.c_str());
        teardown();
        std::lock_guard<std::mutex> l(mu_);
        lastError_ = err;
      }
    }
  }
}

json SdiOutput::status() const {
  std::lock_guard<std::mutex> l(mu_);
  json j;
  j["running"] = running_.load();
  j["settings"] = s_.toJson();
  j["error"] = lastError_;
  if (mode_) {
    j["width"] = mode_->width;
    j["height"] = mode_->height;
    j["fps"] = mode_->fps();
  }
  j["frames"] = scheduled_.load();
  j["late"] = late_.load();
  j["dropped"] = dropped_.load();
  j["frameWorkUs"] = workUs_.load();
  if (s_.keyMode == "dual" && running_ && offsetKnown_) {
    j["keyFrameOffset"] = keyFrameOffset_.load();
    j["keyPhaseUs"] = keyPhaseUs_.load();
    double durUs = mode_ ? 1e6 * (double)mode_->frameDuration / (double)mode_->timeScale : 40000;
    j["keyAligned"] = keyFrameOffset_ == 0 && std::fabs((double)keyPhaseUs_) <= durUs / 4;
    j["resyncs"] = resyncs_.load();
  }
  // Reference input (genlock) on the fill device.
  j["audio"] = !lanes_.empty() && lanes_[0]->audio;
  if (j["audio"].get<bool>()) {
    uint32_t queued = 0;   // samples the card holds ready to play (should stay at a few frames' worth)
    if (lanes_[0]->out->GetBufferedAudioSampleFrameCount(&queued) == S_OK) j["audioQueued"] = queued;
  }
  if (!lanes_.empty()) j["pixelFormat"] = lanes_[0]->yuv ? "8-bit YUV 4:2:2" : "8-bit BGRA";
  if (!lanes_.empty() && lanes_[0]->dl) {
    IDeckLinkStatus* st = nullptr;
    if (lanes_[0]->dl->QueryInterface(IID_IDeckLinkStatus, (void**)&st) == S_OK) {
      bool locked = false;
      if (st->GetFlag(bmdDeckLinkStatusReferenceSignalLocked, &locked) == S_OK) j["referenceLocked"] = locked;
      st->Release();
    }
  }
  return j;
}

std::vector<std::pair<std::string, std::string>> SdiOutput::claims() const {
  std::vector<std::pair<std::string, std::string>> c;
  std::lock_guard<std::mutex> l(mu_);
  if (!running_) return c;
  if (s_.keyMode == "keyer") c.push_back({s_.fillDevice, "keyer"});
  else c.push_back({s_.fillDevice, "fill"});
  if (s_.keyMode == "dual") c.push_back({s_.keyDevice, "key"});
  return c;
}
