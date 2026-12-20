// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// One keyer channel: an off-screen Chromium (CEF) page that hosts OGraf graphics on layers, and the
// SDI output its frames go to. Commands reach the page as JavaScript; the page answers through
// console messages ("@@wk {json}"), so no extra IPC is needed.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "audio.h"
#include "display_output.h"
#include "include/cef_client.h"
#include "ndi_output.h"
#include "omt_output.h"
#include "sdi_output.h"

class Channel;

class ChannelClient : public CefClient,
                      public CefAudioHandler,
                      public CefRenderHandler,
                      public CefDisplayHandler,
                      public CefLifeSpanHandler,
                      public CefLoadHandler,
                      public CefRequestHandler {
 public:
  explicit ChannelClient(Channel* ch) : ch_(ch) {}
  CefRefPtr<CefAudioHandler> GetAudioHandler() override { return this; }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

  void GetViewRect(CefRefPtr<CefBrowser> browser, CefRect& rect) override;
  bool GetScreenInfo(CefRefPtr<CefBrowser> browser, CefScreenInfo& info) override;
  // Sound the page plays, as 48 kHz stereo float (CefAudioHandler).
  bool GetAudioParameters(CefRefPtr<CefBrowser> browser, CefAudioParameters& params) override;
  void OnAudioStreamStarted(CefRefPtr<CefBrowser> browser, const CefAudioParameters& params, int channels) override;
  void OnAudioStreamPacket(CefRefPtr<CefBrowser> browser, const float** data, int frames, int64_t pts) override;
  void OnAudioStreamStopped(CefRefPtr<CefBrowser> browser) override {}
  void OnAudioStreamError(CefRefPtr<CefBrowser> browser, const CefString& message) override;
  void OnPaint(CefRefPtr<CefBrowser> browser, PaintElementType type, const RectList& dirty, const void* buffer, int width,
               int height) override;
  bool OnConsoleMessage(CefRefPtr<CefBrowser> browser, cef_log_severity_t level, const CefString& message,
                        const CefString& source, int line) override;
  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override;
  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override;
  bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int, const CefString&, const CefString&,
                     CefLifeSpanHandler::WindowOpenDisposition, bool, const CefPopupFeatures&, CefWindowInfo&, CefRefPtr<CefClient>&,
                     CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override {
    return true;  // graphics may not open windows
  }
  void OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int httpStatusCode) override;
  void OnLoadError(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, ErrorCode errorCode,
                   const CefString& errorText, const CefString& failedUrl) override;
  void OnRenderProcessTerminated(CefRefPtr<CefBrowser> browser, TerminationStatus status, int error_code,
                                 const CefString& error_string) override;

 private:
  Channel* ch_;
  IMPLEMENT_REFCOUNTING(ChannelClient);
};

struct LayerState {
  std::string graphicId, name;
  nlohmann::ordered_json data = nlohmann::ordered_json::object();
  std::string state;  // "loaded" | "playing" | "stopped"
  int step = 0;
  int stepCount = 1;
  nlohmann::ordered_json audio = nlohmann::ordered_json::object();   // sounds on this layer: {in, out, volume, loop}
  nlohmann::ordered_json toJson(int layer) const;
};

struct ChannelSettings {
  std::string label;
  OutputSettings output;
  bool outputEnabled = false;
  NdiSettings ndi;
  OmtSettings omt;
  DisplaySettings display;
  nlohmann::ordered_json toJson() const;
  static ChannelSettings fromJson(const nlohmann::ordered_json& j);
};

class Channel {
 public:
  Channel(int id, ChannelSettings s, int httpPort);
  ~Channel();
  int id() const { return id_; }

  void createBrowser();   // UI thread
  void closeBrowser();    // UI thread

  // Sends a command to the page and waits for its answer (any thread but the UI thread).
  nlohmann::ordered_json command(const nlohmann::ordered_json& cmd, int timeoutMs = 8000);

  // Applies settings: re-sizes the page for the video mode and (re)starts the SDI output.
  bool apply(const ChannelSettings& s, std::string& err);
  ChannelSettings settings() const;
  double fps() const;
  bool browserClosed() const { return closed_; }   // removed channel whose browser is gone: safe to free
  nlohmann::ordered_json status() const;
  std::vector<std::pair<std::string, std::string>> claims() const { return output_.claims(); }

  // Downscaled preview of the newest frame as straight-alpha RGBA (for a canvas).
  // frame = number of the picture; when it equals `since` (not 0) nothing is sampled and the result is empty.
  std::string preview(int width, int& outW, int& outH, uint64_t since, uint64_t& frame) const;

  // Commands that built the current picture, so a browser page (OBS, vMix) can mirror it.
  // Returns {epoch, seq, reset, cmds:[{seq, ...cmd}]} with the commands after `since`.
  nlohmann::ordered_json mirror(uint64_t since, const std::string& epoch) const;

  // Layer bookkeeping after a command succeeded.
  void setLayer(int layer, const LayerState& st);
  void eraseLayer(int layer);
  bool layer(int layer, LayerState& out) const;

  // --- called by ChannelClient (UI thread) ---
  void onBrowser(CefRefPtr<CefBrowser> b);
  void onBrowserClosed();
  void onPaint(const void* buffer, int w, int h);
  void onConsole(const std::string& msg, int level, const std::string& source, int line);
  void onPageEvent(const nlohmann::ordered_json& ev);
  void onAudio(const float** data, int channels, int frames) { audio_.push(data, channels, frames); }
  void setAudioGain(float g) { audio_.setGain(g); }
  void audioError(const std::string& m);
  void setAudioChannels(int n) { audioChannels_ = n; }
  int audioChannels() const { return audioChannels_; }
  void onCrash(const std::string& why);
  void viewSize(int& wDip, int& hDip, float& scale) const;

 private:
  void requestFrame();  // ask Chromium for the next frame (external begin frame)
  void idleClock();
  void log(const std::string& line);

  std::mutex applyMu_;  // one apply() at a time: it stops and starts the output threads
  const int id_;
  const int port_;
  mutable std::mutex mu_;
  ChannelSettings s_;
  int width_ = 1920, height_ = 1080;
  double fps_ = 25;

  CefRefPtr<ChannelClient> client_;
  CefRefPtr<CefBrowser> browser_;  // UI thread
  std::atomic<bool> pageReady_{false};
  std::atomic<int64_t> frameRequestedAt_{0};  // when the queued begin-frame request was made (ms), 0 = none
  std::atomic<bool> closing_{false};
  std::atomic<bool> closed_{false};
  mutable std::atomic<int64_t> lastViewerMs_{0};  // last time a preview or mirror page asked (steady ms)
  void noteViewer(int64_t extraMs = 0) const;   // keep the renderer drawing for a while longer
  bool externalFrames_ = true;  // frames paced by the output clock (SendExternalBeginFrame)

  mutable std::mutex frameMu_;
  std::vector<uint8_t> frame_;  // newest painted frame, premultiplied BGRA
  uint64_t frameSeq_;           // changes with every new picture (and a resize); starts from the clock, never 0
  std::atomic<uint64_t> paints_{0};

  std::mutex cmdMu_;
  std::condition_variable cmdCv_;
  std::map<std::string, nlohmann::ordered_json> replies_;
  bool pageGone_ = false;           // the browser has closed
  std::set<std::string> waiting_;  // command ids someone is waiting for; any other reply is dropped
  std::atomic<uint64_t> cmdSeq_{0};

  mutable std::mutex mirMu_;
  std::vector<nlohmann::ordered_json> journal_;  // successful commands, each with "seq"
  uint64_t mirSeq_ = 0;
  std::string mirEpoch_;
  void journalAdd(const nlohmann::ordered_json& cmd);

  std::map<int, LayerState> layers_;
  std::deque<std::string> logs_;

  AudioBus audio_;   // what the page plays; read by the three outputs
  std::atomic<int> audioChannels_{2};
  SdiOutput output_;
  NdiOutput ndi_;
  OmtOutput omt_;
  DisplayOutput display_;
  std::thread idleThread_;
  std::atomic<bool> idleRun_{true};
};

// Runs fn on the CEF UI thread.
bool postToUi(std::function<void()> fn);  // false when CEF isn't running
