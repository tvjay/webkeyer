// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "channel.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "include/cef_task.h"
#include "util.h"

using json = nlohmann::ordered_json;

namespace {

class FnTask : public CefTask {
 public:
  explicit FnTask(std::function<void()> f) : f_(std::move(f)) {}
  void Execute() override { f_(); }

 private:
  std::function<void()> f_;
  IMPLEMENT_REFCOUNTING(FnTask);
};

const char kTag[] = "@@wk ";

int64_t steadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

bool postToUi(std::function<void()> fn) { return CefPostTask(TID_UI, new FnTask(std::move(fn))); }

// ---------------------------------------------------------------------------------------------
// ChannelClient

void ChannelClient::GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) {
  int w, h;
  float scale;
  ch_->viewSize(w, h, scale);
  rect = CefRect(0, 0, w, h);
}

bool ChannelClient::GetScreenInfo(CefRefPtr<CefBrowser>, CefScreenInfo& info) {
  int w, h;
  float scale;
  ch_->viewSize(w, h, scale);
  info.device_scale_factor = scale;
  info.depth = 32;
  info.depth_per_component = 8;
  info.rect = CefRect(0, 0, w, h);
  info.available_rect = info.rect;
  return true;
}

bool ChannelClient::GetAudioParameters(CefRefPtr<CefBrowser>, CefAudioParameters& p) {
  p.channel_layout = CEF_CHANNEL_LAYOUT_STEREO;
  p.sample_rate = kAudioRate;
  p.frames_per_buffer = kAudioRate / 100;   // 10 ms packets
  return true;
}

void ChannelClient::OnAudioStreamStarted(CefRefPtr<CefBrowser>, const CefAudioParameters& p, int channels) {
  ch_->setAudioChannels(channels);
  fprintf(stderr, "channel: audio stream started (%d Hz, %d channels)\n", p.sample_rate, channels);
}

void ChannelClient::OnAudioStreamPacket(CefRefPtr<CefBrowser>, const float** data, int frames, int64_t) {
  ch_->onAudio(data, ch_->audioChannels(), frames);
}

void ChannelClient::OnAudioStreamError(CefRefPtr<CefBrowser>, const CefString& message) {
  ch_->audioError(message.ToString());
}

void ChannelClient::OnPaint(CefRefPtr<CefBrowser>, PaintElementType type, const RectList&, const void* buffer, int width,
                            int height) {
  if (type == PET_VIEW) ch_->onPaint(buffer, width, height);
}

bool ChannelClient::OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t level, const CefString& message,
                                     const CefString& source, int line) {
  ch_->onConsole(message.ToString(), (int)level, source.ToString(), line);
  return true;  // keep it out of CEF's own log
}

void ChannelClient::OnAfterCreated(CefRefPtr<CefBrowser> browser) { ch_->onBrowser(browser); }
void ChannelClient::OnBeforeClose(CefRefPtr<CefBrowser>) { ch_->onBrowserClosed(); }

void ChannelClient::OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, int code) {
  if (frame->IsMain() && code != 200)
    ch_->onConsole("renderer page answered HTTP " + std::to_string(code), (int)LOGSEVERITY_ERROR, "", 0);
}

void ChannelClient::OnLoadError(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, ErrorCode code,
                                const CefString& text, const CefString& url) {
  if (!frame->IsMain() || code == ERR_ABORTED) return;
  ch_->onConsole("renderer page failed to load (" + text.ToString() + "), retrying", (int)LOGSEVERITY_ERROR, url.ToString(), 0);
  CefRefPtr<CefBrowser> b = browser;
  CefPostDelayedTask(TID_UI, new FnTask([b] { b->Reload(); }), 2000);
}

void ChannelClient::OnRenderProcessTerminated(CefRefPtr<CefBrowser> browser, TerminationStatus status, int code,
                                              const CefString& why) {
  ch_->onCrash("renderer process ended (status " + std::to_string((int)status) + ", " + why.ToString() + ")");
  browser->Reload();
}

// ---------------------------------------------------------------------------------------------
// LayerState / ChannelSettings

json LayerState::toJson(int layer) const {
  return {{"layer", layer}, {"graphicId", graphicId}, {"name", name}, {"data", data},
          {"state", state},  {"step", step},           {"stepCount", stepCount}, {"audio", audio}};
}

json ChannelSettings::toJson() const {
  return {{"label", label}, {"output", output.toJson()}, {"outputEnabled", outputEnabled}, {"ndi", ndi.toJson()}, {"omt", omt.toJson()}, {"display", display.toJson()}};
}

ChannelSettings ChannelSettings::fromJson(const json& j) {
  ChannelSettings s;
  if (!j.is_object()) return s;
  s.label = j.value("label", "");
  if (j.contains("output")) s.output = OutputSettings::fromJson(j["output"]);
  s.outputEnabled = j.value("outputEnabled", false);
  if (j.contains("ndi")) s.ndi = NdiSettings::fromJson(j["ndi"]);
  if (j.contains("omt")) s.omt = OmtSettings::fromJson(j["omt"]);
  if (j.contains("display")) s.display = DisplaySettings::fromJson(j["display"]);
  return s;
}

// ---------------------------------------------------------------------------------------------
// Channel

Channel::Channel(int id, ChannelSettings s, int httpPort) : id_(id), port_(httpPort), s_(std::move(s)) {
  const VideoMode* m = findVideoMode(s_.output.mode);
  if (!m) m = &videoModes()[0], s_.output.mode = m->name;
  width_ = m->width, height_ = m->height, fps_ = m->fps();
  frame_.assign((size_t)width_ * height_ * 4, 0);
  frameSeq_ = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  lastViewerMs_ = steadyMs();   // draw for a few seconds after start so the first preview has a picture
  client_ = new ChannelClient(this);
  output_.setAudio(&audio_);
  ndi_.setAudio(&audio_);
  omt_.setAudio(&audio_);
  stream_.configure(
      &audio_,
      [this](std::vector<uint8_t>& dst, uint64_t& seq) {
        std::lock_guard<std::mutex> l(frameMu_);
        if (seq == frameSeq_) return false;
        seq = frameSeq_;
        if (dst.size() == frame_.size()) memcpy(dst.data(), frame_.data(), dst.size());
        else std::fill(dst.begin(), dst.end(), 0);
        return true;
      },
      [this] {
        std::lock_guard<std::mutex> l(mu_);
        const VideoMode* m = findVideoMode(s_.output.mode);
        return m ? WebStream::Format{m->width, m->height, (int)m->timeScale, (int)m->frameDuration} : WebStream::Format{width_, height_, 25, 1};
      },
      [this] { noteViewer(); });   // with every output off, the idle clock draws for it
}

Channel::~Channel() {
  stream_.stop();
  idleRun_ = false;
  if (idleThread_.joinable()) idleThread_.join();
  output_.stop();
  ndi_.stop();
  omt_.stop();
  display_.stop();
}

void Channel::viewSize(int& wDip, int& hDip, float& scale) const {
  std::lock_guard<std::mutex> l(mu_);
  // OGraf graphics are laid out for 1920x1080; other rasters scale the page instead of re-flowing it.
  scale = (float)width_ / 1920.0f;
  wDip = 1920;
  hDip = (int)(height_ / scale + 0.5f);
}

void Channel::createBrowser() {
  // Not in the constructor: the clock hands out weak pointers to this channel, which need the shared one first.
  idleThread_ = std::thread([this] { idleClock(); });
  CefWindowInfo wi;
  wi.SetAsWindowless(0);
  externalFrames_ = getenv("WEBKEYER_INTERNAL_FRAMES") == nullptr;
  wi.external_begin_frame_enabled = externalFrames_;
  CefBrowserSettings bs;
  bs.windowless_frame_rate = std::max(1, (int)(fps_ + 0.5));
  bs.background_color = 0x00000000;  // transparent: alpha becomes the key
  std::string url = "http://127.0.0.1:" + std::to_string(port_) + "/render/render.html?channel=" + std::to_string(id_);
  CefBrowserHost::CreateBrowser(wi, client_, url, bs, nullptr, nullptr);
}

void Channel::closeBrowser() {
  closing_ = true;
  if (browser_) browser_->GetHost()->CloseBrowser(true);
}

void Channel::onBrowser(CefRefPtr<CefBrowser> b) {
  browser_ = b;
  // Removed while the browser was still being created. Not closed right here: Chromium is still busy
  // creating it and crashes.
  if (closing_) postToUi([b] { b->GetHost()->CloseBrowser(true); });
  // Not muted: the audio handler only hears what the page plays while it isn't.
}

void Channel::audioError(const std::string& m) {
  fprintf(stderr, "channel %d: audio: %s\n", id_, m.c_str());
  log("error: audio: " + m);
}

void Channel::onBrowserClosed() {
  browser_ = nullptr;
  pageReady_ = false;
  {
    std::lock_guard<std::mutex> l(cmdMu_);
    pageGone_ = true;
  }
  cmdCv_.notify_all();  // nobody is going to answer any more
  closed_ = true;       // last: from here on the channel may be freed
}

void Channel::requestFrame() {
  if (!externalFrames_) return;
  // At most one request queued at a time; one older than 200 ms counts as lost (never let the
  // renderer stall waiting for a request that didn't arrive).
  int64_t now = steadyMs();
  int64_t prev = frameRequestedAt_.load();
  if (prev && now - prev < 200) return;
  if (!frameRequestedAt_.compare_exchange_strong(prev, now)) return;
  // Tasks hold the channel weakly: it may have been removed by the time they run.
  bool posted = postToUi([w = weak_from_this()] {
    auto self = w.lock();
    if (!self) return;
    self->frameRequestedAt_ = 0;
    if (self->browser_) self->browser_->GetHost()->SendExternalBeginFrame();
  });
  if (!posted) frameRequestedAt_ = 0;  // CEF not running yet (or any more)
}

void Channel::noteViewer(int64_t extraMs) const {
  int64_t t = steadyMs() + extraMs, cur = lastViewerMs_.load();
  while (t > cur && !lastViewerMs_.compare_exchange_weak(cur, t)) {}
}

void Channel::idleClock() {
  // Without a running SDI output nothing paces the renderer: keep it drawing for the preview, but
  // only while a preview page has asked recently (an unwatched renderer stays idle).
  while (idleRun_) {
    double fps;
    {
      std::lock_guard<std::mutex> l(mu_);
      fps = fps_;
    }
    bool draw = !output_.running() && !ndi_.running() && !omt_.running() && !display_.running() && !closing_ && steadyMs() - lastViewerMs_ < 3000;
    if (draw) requestFrame();
    // Nothing to pace: look again a few times a second instead of at the frame rate.
    std::this_thread::sleep_for(std::chrono::microseconds(draw ? (int64_t)(1e6 / std::max(1.0, fps)) : 50000));
  }
}

void Channel::onPaint(const void* buffer, int w, int h) {
  std::lock_guard<std::mutex> l(frameMu_);
  if (paints_ == 0) fprintf(stderr, "channel %d: first frame %dx%d\n", id_, w, h);
  if ((size_t)w * h * 4 != frame_.size()) return;  // a frame from before a resize
  memcpy(frame_.data(), buffer, frame_.size());
  ++paints_;
  ++frameSeq_;
}

void Channel::log(const std::string& line) {
  std::lock_guard<std::mutex> l(mu_);
  logs_.push_back(line);
  while (logs_.size() > 40) logs_.pop_front();
}

void Channel::clearLog() {
  std::lock_guard<std::mutex> l(mu_);
  logs_.clear();
}

void Channel::onConsole(const std::string& msg, int level, const std::string& source, int line) {
  if (msg.compare(0, sizeof kTag - 1, kTag) == 0) {
    try {
      onPageEvent(json::parse(msg.substr(sizeof kTag - 1)));
    } catch (...) {
    }
    return;
  }
  if (level < (int)LOGSEVERITY_WARNING) return;
  std::string where = source.empty() ? "" : " (" + source.substr(source.rfind('/') + 1) + ":" + std::to_string(line) + ")";
  std::string text = (level >= (int)LOGSEVERITY_ERROR ? "error: " : "warning: ") + msg + where;
  fprintf(stderr, "channel %d: %s\n", id_, text.c_str());
  log(text);
}

void Channel::onPageEvent(const json& ev) {
  std::string event = ev.value("event", "");
  if (event == "ready") {
    failWaiting("the renderer restarted");   // sent to the page before this one
    pageReady_ = true;
    fprintf(stderr, "channel %d: renderer ready\n", id_);
    return;
  }
  if (event == "recycle") {   // nothing on air and many old graphics in memory: start with a fresh page
    if (!browser_) return;
    pageReady_ = false;
    fprintf(stderr, "channel %d: reloading the idle renderer to free memory\n", id_);
    browser_->Reload();
    return;
  }
  if (event == "reply") {
    std::lock_guard<std::mutex> l(cmdMu_);
    std::string rid = ev.value("id", "");
    if (!waiting_.count(rid)) return;   // the caller gave up on it already
    replies_[rid] = ev;
    cmdCv_.notify_all();
    return;
  }
  if (event == "log") log(ev.value("text", ""));
}

void Channel::onCrash(const std::string& why) {
  fprintf(stderr, "channel %d: %s; reloading, layers cleared\n", id_, why.c_str());
  log("error: " + why + "; layers cleared");
  pageReady_ = false;
  {
    std::lock_guard<std::mutex> ml(mirMu_);
    journal_.clear();
    mirEpoch_ = std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
  }
  mirCv_.notify_all();
  failWaiting(why);
  std::lock_guard<std::mutex> l(mu_);
  layers_.clear();
}

void Channel::failWaiting(const std::string& why) {
  {
    std::lock_guard<std::mutex> l(cmdMu_);
    for (auto& id : waiting_)
      if (!replies_.count(id)) replies_[id] = {{"ok", false}, {"error", why}};
  }
  cmdCv_.notify_all();
}

uint64_t Channel::journalAdd(const json& cmdIn, std::vector<json>& replaced) {
  std::string op = cmdIn.value("op", "");
  int layer = cmdIn.value("layer", -1);
  json c = cmdIn;
  c.erase("id");
  std::lock_guard<std::mutex> l(mirMu_);
  if (mirEpoch_.empty()) mirEpoch_ = std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
  if (op == "swap") {
    // The kept commands move to their new layer numbers instead of the swap being kept as well (the list
    // would grow with every move). Pages that are open start over with the new epoch.
    int other = cmdIn.value("other", -1);
    for (auto& e : journal_) {
      int n = e.value("layer", -1);
      if (n == layer) e["layer"] = other;
      else if (n == other) e["layer"] = layer;
    }
    mirEpoch_ = std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
    mirCv_.notify_all();
    return 0;
  }
  // Keep only what is needed to rebuild the picture: a load or clear replaces everything earlier on
  // that layer; otherwise a command replaces the earlier ones of its own kind (update, or play/stop).
  auto sameKind = [&](const std::string& o) {
    if (op == "load" || op == "clear") return true;
    if (op == "update") return o == "update";
    return o == "play" || o == "stop";
  };
  if (op != "custom") {
    std::vector<json> keep;
    for (auto& e : journal_)
      (e.value("layer", -1) == layer && sameKind(e.value("op", "")) ? replaced : keep).push_back(std::move(e));
    journal_ = std::move(keep);
  } else {
    // Custom actions (timer start/pause, ...) change state, so a viewer must see them in order;
    // keep the newest 32 per layer.
    size_t n = 0;
    for (auto it = journal_.rbegin(); it != journal_.rend(); ++it)
      if (it->value("layer", -1) == layer && it->value("op", "") == "custom" && ++n >= 32) {
        journal_.erase(std::next(it).base());
        break;
      }
  }
  c["seq"] = ++mirSeq_;
  journal_.push_back(c);
  mirCv_.notify_all();
  return mirSeq_;
}

void Channel::journalUndo(uint64_t seq, const std::vector<json>& replaced) {
  std::lock_guard<std::mutex> l(mirMu_);
  auto seqOf = [](const json& e) { return e.value("seq", (uint64_t)0); };
  auto it = std::find_if(journal_.begin(), journal_.end(), [&](const json& e) { return seqOf(e) == seq; });
  if (it == journal_.end()) return;   // already replaced by a newer command, or the renderer restarted
  journal_.erase(it);
  journal_.insert(journal_.end(), replaced.begin(), replaced.end());
  std::sort(journal_.begin(), journal_.end(), [&](const json& a, const json& b) { return seqOf(a) < seqOf(b); });
}

json Channel::mirror(uint64_t since, const std::string& epoch) const {
  std::lock_guard<std::mutex> l(mirMu_);
  bool reset = (!epoch.empty() && epoch != mirEpoch_) || since > mirSeq_;
  json cmds = json::array();
  // Replaced entries leave gaps in seq; a client just takes whatever is newer than it.
  for (const auto& e : journal_)
    if (e.value("seq", (uint64_t)0) > since) cmds.push_back(e);
  return {{"epoch", mirEpoch_}, {"seq", mirSeq_}, {"reset", reset}, {"cmds", cmds}};
}

bool Channel::waitMirror(uint64_t since, const std::string& epoch, int ms) const {
  std::unique_lock<std::mutex> l(mirMu_);
  return mirCv_.wait_for(l, std::chrono::milliseconds(ms), [&] { return mirSeq_ != since || mirEpoch_ != epoch; });
}

json Channel::command(const json& cmdIn, int timeoutMs) {
  // The page may just be reloading.
  for (int i = 0; i < 150 && !pageReady_ && !closing_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  if (!pageReady_) return {{"ok", false}, {"error", "the renderer is not ready yet"}};
  json cmd = cmdIn;
  std::string id = std::to_string(id_) + "-" + std::to_string(++cmdSeq_);
  cmd["id"] = id;
  std::string js = "window.wkHost && window.wkHost.cmd(" + cmd.dump() + ");";
  {
    std::lock_guard<std::mutex> l(cmdMu_);
    waiting_.insert(id);
  }
  // Mirror pages get the command now, not after the answer: play and stop only answer when their animation
  // has finished, which would put the mirrors behind by the length of the animation.
  uint64_t seq;
  std::vector<json> replaced;
  {
    std::lock_guard<std::mutex> sl(sendMu_);   // mirrors see commands in the order the renderer gets them
    seq = journalAdd(cmd, replaced);
    postToUi([w = weak_from_this(), js] {
      auto self = w.lock();
      if (self && self->browser_) self->browser_->GetMainFrame()->ExecuteJavaScript(js, "webkeyer://command", 0);
    });
  }
  // A load that fails has already taken the old graphic off its layer, so nothing comes back for it.
  const bool isLoad = cmd.value("op", "") == "load";
  auto undo = [&] {
    if (seq) journalUndo(seq, isLoad ? std::vector<json>{} : replaced);
    else journalAdd(cmd, replaced);   // a swap: swapping again puts the numbers back
  };
  std::unique_lock<std::mutex> l(cmdMu_);
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  bool got = false;
  while (!got && std::chrono::steady_clock::now() < until) {
    noteViewer(5000);   // a graphic needs frames to finish loading and animating, and a little after that
    got = cmdCv_.wait_until(l, std::min(until, std::chrono::steady_clock::now() + std::chrono::seconds(1)),
                            [&] { return replies_.count(id) > 0 || pageGone_; });
  }
  waiting_.erase(id);
  if (!got || !replies_.count(id)) {
    l.unlock();
    if (isLoad) undo();   // anything else is most likely still running (a long animation): keep it
    return {{"ok", false}, {"error", "the graphic did not answer in time"}, {"timedOut", true}};
  }
  json r = replies_[id];
  replies_.erase(id);
  l.unlock();
  // An action that ran out of time is still on screen, so it stays in the journal.
  if (!r.value("ok", false) && (isLoad || !r.value("timedOut", false))) undo();
  return r;
}

bool Channel::apply(const ChannelSettings& s, std::string& err) {
  const VideoMode* m = findVideoMode(s.output.mode);
  if (!m) return err = "unknown video mode " + s.output.mode, false;
  std::lock_guard<std::mutex> applyLock(applyMu_);
  bool resized = false;
  ChannelSettings old;
  {
    std::lock_guard<std::mutex> l(mu_);
    old = s_;
    s_ = s;
    if (m->width != width_ || m->height != height_ || m->fps() != fps_) {
      width_ = m->width, height_ = m->height, fps_ = m->fps();
      resized = true;
    }
  }
  // An output that is running with these very settings stays on air.
  auto sourceName = [this](const std::string& name, const ChannelSettings& c) {
    return name.empty() ? "WebKeyer " + (c.label.empty() ? std::to_string(id_) : c.label) : name;
  };
  const std::string ndiName = sourceName(s.ndi.name, s), omtName = sourceName(s.omt.name, s);
  const bool keepSdi = !resized && s.outputEnabled && old.outputEnabled && output_.running() && s.output.toJson() == old.output.toJson();
  const bool keepNdi = !resized && s.ndi.enabled && old.ndi.enabled && ndi_.running() && ndiName == sourceName(old.ndi.name, old);
  const bool keepOmt = !resized && s.omt.enabled && old.omt.enabled && omt_.running() && omtName == sourceName(old.omt.name, old);
  const bool keepDisplay = !resized && s.display.enabled && old.display.enabled && display_.running() &&
                           s.display.toJson() == old.display.toJson() && s.output.background == old.output.background;
  if (!keepSdi) output_.stop();
  if (!keepNdi) ndi_.stop();
  if (!keepOmt) omt_.stop();
  if (!keepDisplay) display_.stop();
  if (resized) {
    {
      std::lock_guard<std::mutex> l(frameMu_);
      frame_.assign((size_t)m->width * m->height * 4, 0);
      ++frameSeq_;
    }
    int fps = std::max(1, (int)(m->fps() + 0.5));
    postToUi([w = weak_from_this(), fps] {
      auto self = w.lock();
      if (!self || !self->browser_) return;
      auto host = self->browser_->GetHost();
      host->SetWindowlessFrameRate(fps);
      host->NotifyScreenInfoChanged();
      host->WasResized();
      host->Invalidate(PET_VIEW);
    });
  }
  auto src = [this](std::vector<uint8_t>& dst, uint64_t& seq) {
    std::lock_guard<std::mutex> l(frameMu_);
    if (seq == frameSeq_) return false;
    seq = frameSeq_;
    if (dst.size() == frame_.size()) memcpy(dst.data(), frame_.data(), dst.size());
    else std::fill(dst.begin(), dst.end(), 0);
    return true;
  };
  bool ok = true;
  if (s.ndi.enabled && !keepNdi) {
    // The NDI sender is paced by its own clock; when SDI is also on, the SDI clock drives the renderer.
    auto tick = [this] {
      if (!output_.running()) requestFrame();
    };
    std::string nerr;
    if (!ndi_.start(ndiName, m->width, m->height, (int)m->timeScale, (int)m->frameDuration, src, tick, nerr)) {
      log("error: NDI: " + nerr);
      err = "NDI: " + nerr;
      ok = false;
    }
  }
  if (s.omt.enabled && !keepOmt) {
    // Frames are requested by the SDI clock if SDI is on, else by NDI, else by this sender.
    auto tick = [this] {
      if (!output_.running() && !ndi_.running()) requestFrame();
    };
    std::string oerr;
    if (!omt_.start(omtName, m->width, m->height, (int)m->timeScale, (int)m->frameDuration, src, tick, oerr)) {
      log("error: OMT: " + oerr);
      err = "OMT: " + oerr;
      ok = false;
    }
  }
  if (s.display.enabled && !keepDisplay) {
    // Frames are requested by the SDI clock if SDI is on, else by NDI, else by OMT, else by this output.
    auto tick = [this] {
      if (!output_.running() && !ndi_.running() && !omt_.running()) requestFrame();
    };
    std::string derr;
    if (!display_.start(s.display, s.output.background, m->width, m->height, m->fps(), src, tick, derr)) {
      log("error: display: " + derr);
      err = "Display: " + derr;
      ok = false;
    }
  }
  if (!s.outputEnabled || keepSdi) return ok;
  if (!output_.start(s.output, src, [this] { requestFrame(); }, err)) {
    log("error: output: " + err);
    return false;
  }
  return ok;
}

ChannelSettings Channel::settings() const {
  std::lock_guard<std::mutex> l(mu_);
  return s_;
}

double Channel::fps() const {
  std::lock_guard<std::mutex> l(mu_);
  return fps_;
}

json Channel::status() const {
  json j;
  json layers = layersJson();
  {
    std::lock_guard<std::mutex> l(mu_);
    j["id"] = id_;
    j["label"] = s_.label.empty() ? "Keyer " + std::to_string(id_) : s_.label;
    j["settings"] = s_.toJson();
    j["log"] = json(std::vector<std::string>(logs_.begin(), logs_.end()));
    j["width"] = width_;
    j["height"] = height_;
    j["fps"] = fps_;
  }
  j["layers"] = layers;
  j["audio"] = {{"active", audio_.active()}, {"peak", audio_.peak()}, {"packets", audio_.packets()}, {"channels", audioChannels_.load()}};
  j["rendererReady"] = pageReady_.load();
  j["paints"] = paints_.load();
  j["output"] = output_.status();
  j["ndi"] = ndi_.status();
  j["omt"] = omt_.status();
  j["display"] = display_.status();
  j["browser"] = stream_.status();
  return j;
}

std::string Channel::preview(int width, int& outW, int& outH, uint64_t since, uint64_t& frame) const {
  noteViewer();
  {
    std::lock_guard<std::mutex> l(frameMu_);
    frame = frameSeq_;
  }
  if (since && since == frame) return "";
  int sw, sh;
  {
    std::lock_guard<std::mutex> l2(mu_);
    sw = width_, sh = height_;
  }
  width = std::max(64, std::min(sw, width));
  outW = width;
  outH = (int)((int64_t)sh * width / sw);
  std::vector<int> xs((size_t)outW), ys((size_t)outH);
  for (int x = 0; x < outW; ++x) xs[x] = (int)((int64_t)x * sw / outW) * 4;
  for (int y = 0; y < outH; ++y) ys[y] = (int)((int64_t)y * sh / outH);
  std::string out((size_t)outW * outH * 4, '\0');
  uint8_t* d = (uint8_t*)out.data();
  {
    // Sample under the lock (no divisions, no per-pixel branching); the SDI frame copy waits at most this long.
    std::lock_guard<std::mutex> l(frameMu_);
    if ((size_t)sw * sh * 4 != frame_.size()) return "";
    frame = frameSeq_;
    for (int y = 0; y < outH; ++y) {
      const uint8_t* row = frame_.data() + (size_t)ys[y] * sw * 4;
      for (int x = 0; x < outW; ++x, d += 4) memcpy(d, row + xs[x], 4);
    }
  }
  // Premultiplied BGRA -> straight RGBA, outside the lock.
  const uint32_t* recip = recipTable();
  d = (uint8_t*)out.data();
  for (size_t i = 0, n = (size_t)outW * outH; i < n; ++i, d += 4) {
    uint32_t a = d[3];
    uint8_t b = d[0], g = d[1], r = d[2];
    if (a == 0) { d[0] = d[1] = d[2] = 0; continue; }
    uint32_t k = recip[a];
    d[0] = (uint8_t)std::min<uint32_t>(255, (r * k + 32768) >> 16);
    d[1] = (uint8_t)std::min<uint32_t>(255, (g * k + 32768) >> 16);
    d[2] = (uint8_t)std::min<uint32_t>(255, (b * k + 32768) >> 16);
  }
  return out;
}

void Channel::setLayer(int layer, const LayerState& st) {
  std::lock_guard<std::mutex> l(mu_);
  layers_[layer] = st;
}
void Channel::eraseLayer(int layer) {
  std::lock_guard<std::mutex> l(mu_);
  layers_.erase(layer);
}
void Channel::editLayer(int layer, const std::function<void(LayerState&)>& f) {
  std::lock_guard<std::mutex> l(mu_);
  auto it = layers_.find(layer);
  if (it != layers_.end()) f(it->second);
}
json Channel::layersJson() const {
  std::lock_guard<std::mutex> l(mu_);
  json a = json::array();
  for (auto& kv : layers_) a.push_back(kv.second.toJson(kv.first));
  return a;
}
bool Channel::layer(int layer, LayerState& out) const {
  std::lock_guard<std::mutex> l(mu_);
  auto it = layers_.find(layer);
  if (it == layers_.end()) return false;
  out = it->second;
  return true;
}
