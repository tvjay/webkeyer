// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

#include <chrono>
#include <cstring>
#include <mutex>

#include "display_output.h"

using json = nlohmann::ordered_json;

json DisplaySettings::toJson() const { return {{"enabled", enabled}, {"fill", fill}, {"key", key}}; }

DisplaySettings DisplaySettings::fromJson(const json& j) {
  DisplaySettings s;
  if (!j.is_object()) return s;
  s.enabled = j.value("enabled", false);
  s.fill = j.value("fill", "");
  s.key = j.value("key", "");
  return s;
}

static NSString* screenId(NSScreen* sc) {
  NSNumber* n = sc.deviceDescription[@"NSScreenNumber"];
  return [NSString stringWithFormat:@"%u", n.unsignedIntValue];
}

static NSScreen* findScreen(const std::string& id) {
  for (NSScreen* sc in NSScreen.screens)
    if (id == screenId(sc).UTF8String) return sc;
  return nil;
}

// Runs fn on the main thread and waits (or just runs it when already there).
static void onMainSync(void (^fn)(void)) {
  if ([NSThread isMainThread]) fn();
  else dispatch_sync(dispatch_get_main_queue(), fn);
}

// The display list is cached: HTTP threads would otherwise wait on the main thread at every /api/devices.
// The cache is dropped when macOS reports that the displays changed.
static std::mutex gDispMu;
static json gDispCache;
static bool gDispValid = false;
static bool gDispObserving = false;

json listDisplays() {
  {
    std::lock_guard<std::mutex> l(gDispMu);
    if (gDispValid) return gDispCache;
  }
  __block json out = json::array();
  onMainSync(^{
    if (!gDispObserving) {
      gDispObserving = true;
      [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                        object:nil
                                                         queue:nil
                                                    usingBlock:^(NSNotification*) {
                                                      std::lock_guard<std::mutex> l(gDispMu);
                                                      gDispValid = false;
                                                    }];
    }
    for (NSScreen* sc in NSScreen.screens) {
      NSRect px = [sc convertRectToBacking:sc.frame];
      out.push_back({{"id", screenId(sc).UTF8String},
                     {"name", sc.localizedName.UTF8String},
                     {"width", (int)px.size.width},
                     {"height", (int)px.size.height},
                     {"main", sc == NSScreen.screens.firstObject}});
    }
  });
  std::lock_guard<std::mutex> l(gDispMu);
  gDispCache = out;
  gDispValid = true;
  return out;
}

static NSWindow* makeWindow(NSScreen* sc, uint32_t bg) {
  NSWindow* w = [[NSWindow alloc] initWithContentRect:sc.frame styleMask:NSWindowStyleMaskBorderless
                                              backing:NSBackingStoreBuffered defer:NO screen:sc];
  w.releasedWhenClosed = NO;
  w.level = NSMainMenuWindowLevel + 1;  // above the menu bar and the Dock
  w.opaque = YES;
  w.hasShadow = NO;
  w.ignoresMouseEvents = YES;
  w.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorStationary |
                         NSWindowCollectionBehaviorFullScreenAuxiliary | NSWindowCollectionBehaviorIgnoresCycle;
  NSView* v = [[NSView alloc] initWithFrame:w.contentView.bounds];
  v.wantsLayer = YES;
  v.layer.contentsGravity = kCAGravityResize;
  v.layer.magnificationFilter = kCAFilterLinear;
  CGColorRef bgColor = CGColorCreateGenericRGB(((bg >> 16) & 255) / 255.0, ((bg >> 8) & 255) / 255.0, (bg & 255) / 255.0, 1);
  v.layer.backgroundColor = bgColor;
  CGColorRelease(bgColor);  // Core Foundation object: ARC does not release it, the layer keeps its own reference
  v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [w setContentView:v];
  [w setFrame:sc.frame display:YES];
  [w orderFrontRegardless];
  return w;
}

static void setImage(NSWindow* w, CGImageRef img) {
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  w.contentView.layer.contents = (__bridge id)img;
  [CATransaction commit];
  CGImageRelease(img);
}

// Frame buffers are reused: a picture handed to the layer keeps its buffer until Core Animation lets the image go,
// and only then does the buffer return to the pool. No copy is made for the display.
struct FramePool {
  std::mutex m;
  std::vector<std::vector<uint8_t>*> free;
  size_t bytes;
  explicit FramePool(size_t n) : bytes(n) {}
  ~FramePool() { for (auto* b : free) delete b; }
  std::vector<uint8_t>* get() {
    {
      std::lock_guard<std::mutex> l(m);
      if (!free.empty()) {
        auto* b = free.back();
        free.pop_back();
        return b;
      }
    }
    return new std::vector<uint8_t>(bytes, 0);
  }
  void put(std::vector<uint8_t>* b) {
    {
      std::lock_guard<std::mutex> l(m);
      if (free.size() < 6) return free.push_back(b);
    }
    delete b;
  }
};

struct ImageBuf {
  std::shared_ptr<FramePool> pool;
  std::vector<uint8_t>* buf;
};

static void releaseImageBuf(void* info, const void*, size_t) {
  auto* c = static_cast<ImageBuf*>(info);
  c->pool->put(c->buf);
  delete c;
}

// Takes over buf: it goes back to the pool when the image is released.
static CGImageRef makeImage(const std::shared_ptr<FramePool>& pool, std::vector<uint8_t>* buf, int w, int h, bool alpha) {
  CGDataProviderRef p = CGDataProviderCreateWithData(new ImageBuf{pool, buf}, buf->data(), buf->size(), releaseImageBuf);
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGBitmapInfo bi = (CGBitmapInfo)(alpha ? kCGImageAlphaPremultipliedFirst : kCGImageAlphaNoneSkipFirst) | kCGBitmapByteOrder32Little;
  CGImageRef img = CGImageCreate(w, h, 8, 32, (size_t)w * 4, cs, bi, p, nullptr, false, kCGRenderingIntentDefault);
  CGColorSpaceRelease(cs);
  CGDataProviderRelease(p);
  return img;
}

// Key picture: the alpha of each BGRA pixel as an opaque grey pixel.
static void alphaToGrey(const uint8_t* s, uint8_t* d, size_t bytes) {
  for (size_t i = 0; i < bytes; i += 4) {
    uint32_t px;
    memcpy(&px, s + i, 4);
    uint32_t g = ((px >> 24) * 0x00010101u) | 0xff000000u;
    memcpy(d + i, &g, 4);
  }
}

bool DisplayOutput::start(const DisplaySettings& s, const std::string& background, int width, int height, double fps,
                          FrameSource src, Tick tick, std::string& err) {
  stop();
  if (s.fill.empty() && s.key.empty()) return err = "no display chosen", false;
  if (!s.fill.empty() && s.fill == s.key) return err = "the fill and the key need different displays", false;
  w_ = width, h_ = height, fps_ = fps;
  src_ = std::move(src);
  tick_ = std::move(tick);
  unsigned rgb = 0;
  if (background.size() == 7 && background[0] == '#') sscanf(background.c_str() + 1, "%x", &rgb);
  __block std::string bad;
  __block void* fw = nullptr;
  __block void* kw = nullptr;
  onMainSync(^{
    if (!s.fill.empty()) {
      NSScreen* sc = findScreen(s.fill);
      if (!sc) bad = "the fill display is not connected";
      else fw = (void*)CFBridgingRetain(makeWindow(sc, rgb));
    }
    if (bad.empty() && !s.key.empty()) {
      NSScreen* sc = findScreen(s.key);
      if (!sc) bad = "the key display is not connected";
      else kw = (void*)CFBridgingRetain(makeWindow(sc, 0));
    }
  });
  fillWin_ = fw;
  keyWin_ = kw;
  if (!bad.empty()) {
    stop();
    return err = bad, false;
  }
  pool_ = std::make_shared<FramePool>((size_t)w_ * h_ * 4);
  frames_ = 0;
  dropped_ = 0;
  fillPending_ = std::make_shared<std::atomic<int>>(0);
  keyPending_ = std::make_shared<std::atomic<int>>(0);
  stopReq_ = false;
  running_ = true;
  th_ = std::thread([this] { run(); });
  return true;
}

void DisplayOutput::run() {
  using clk = std::chrono::steady_clock;
  uint64_t seq = 0;
  auto period = std::chrono::duration_cast<clk::duration>(std::chrono::duration<double>(1.0 / std::max(1.0, fps_)));
  auto next = clk::now();
  NSWindow* fw = (__bridge NSWindow*)fillWin_;
  NSWindow* kw = (__bridge NSWindow*)keyWin_;
  auto fillPending = fillPending_, keyPending = keyPending_;
  auto pool = pool_;
  while (!stopReq_) {
    next += period;
    if (tick_) tick_();
    std::vector<uint8_t>* buf = pool->get();
    bool owned = true;  // still ours: not handed to an image
    if (src_(*buf, seq)) {
      // At most two frames wait for the main thread: if it stalls, frames are dropped instead of piling up.
      if (kw) {
        if (keyPending->load() >= 2) {
          ++dropped_;
        } else {
          auto* g = pool->get();
          alphaToGrey(buf->data(), g->data(), buf->size());
          CGImageRef img = makeImage(pool, g, w_, h_, false);
          ++*keyPending;
          dispatch_async(dispatch_get_main_queue(), ^{ setImage(kw, img); --*keyPending; });
        }
      }
      if (fw) {
        if (fillPending->load() >= 2) {
          ++dropped_;
        } else {
          CGImageRef img = makeImage(pool, buf, w_, h_, true);
          owned = false;
          ++*fillPending;
          dispatch_async(dispatch_get_main_queue(), ^{ setImage(fw, img); --*fillPending; });
        }
      }
      ++frames_;
    }
    if (owned) pool->put(buf);
    std::this_thread::sleep_until(next);
    if (clk::now() > next + period * 4) next = clk::now();  // fell behind: don't burst to catch up
  }
  running_ = false;
}

void DisplayOutput::stop() {
  stopReq_ = true;
  if (th_.joinable()) th_.join();
  running_ = false;
  void* f = fillWin_;
  void* k = keyWin_;
  fillWin_ = keyWin_ = nullptr;
  if (!f && !k) return;
  onMainSync(^{
    for (void* p : {f, k}) {
      if (!p) continue;
      NSWindow* w = (NSWindow*)CFBridgingRelease(p);
      [w orderOut:nil];
      [w close];
    }
  });
}

json DisplayOutput::status() const {
  json j = {{"running", running_.load()}};
  if (running_) j["frames"] = frames_.load(), j["dropped"] = dropped_.load();
  return j;
}
