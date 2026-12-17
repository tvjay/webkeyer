// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
//
// WebKeyer: OGraf (HTML5) graphics rendered off-screen in Chromium (CEF) and played out as SDI
// key + fill through Blackmagic DeckLink cards, controlled from a web page.
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>

#include "channel.h"
#include "devices.h"
#include "graphics.h"
#include "http_server.h"
#include "include/cef_app.h"
#include "util.h"

#ifndef WEBKEYER_VERSION
#define WEBKEYER_VERSION "dev"
#endif

using json = nlohmann::ordered_json;
namespace fs = std::filesystem;

namespace {

const char* kApp = "webkeyer";
const char* kName = "WebKeyer";

struct Config {
  std::string bind = "0.0.0.0";
  int port = 8400;
  bool authEnabled = false;
  std::string authUser = "admin", authPassword;
  std::string wwwDir = "/opt/webkeyer/www";
  std::string stateDir = "/var/lib/webkeyer";
  int maxChannels = 4;
  int maxUploadMB = 512;
  bool gpu = true;  // WebGL on the GPU (Vulkan); false = SwiftShader on the CPU
  int devtoolsPort = 0;
};

Config gCfg;
std::unique_ptr<GraphicsStore> gStore;
std::mutex gChMu;
std::vector<std::shared_ptr<Channel>> gChannels;
std::vector<std::shared_ptr<Channel>> gRetired;  // removed channels, kept until their browser is gone
std::atomic<bool> gQuit{false};

bool writeFileAtomic(const std::string& p, const std::string& data) {
  std::string tmp = p + ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f || !f.write(data.data(), (std::streamsize)data.size())) return false;
  }
  return rename(tmp.c_str(), p.c_str()) == 0;
}

void loadConfig(const std::string& path) {
  if (path.empty() || !fs::exists(path)) return;
  if (access(path.c_str(), R_OK) != 0) {
    fprintf(stderr, "config %s: can't read it (%s); using defaults\n", path.c_str(), strerror(errno));
    return;
  }
  try {
    json j = json::parse(readFile(path));
    if (j.contains("http")) {
      auto& h = j["http"];
      gCfg.bind = h.value("bind", gCfg.bind);
      gCfg.port = h.value("port", gCfg.port);
      if (h.contains("auth")) {
        gCfg.authEnabled = h["auth"].value("enabled", false);
        gCfg.authUser = h["auth"].value("user", gCfg.authUser);
        gCfg.authPassword = h["auth"].value("password", "");
      }
    }
    gCfg.wwwDir = j.value("wwwDir", gCfg.wwwDir);
    gCfg.stateDir = j.value("stateDir", gCfg.stateDir);
    gCfg.maxChannels = std::max(1, std::min(8, j.value("maxChannels", gCfg.maxChannels)));
    gCfg.maxUploadMB = std::max(1, j.value("maxUploadMB", gCfg.maxUploadMB));
    gCfg.gpu = j.value("gpu", true);
    gCfg.devtoolsPort = j.value("devtoolsPort", 0);
  } catch (const std::exception& e) {
    fprintf(stderr, "config %s: %s (using defaults)\n", path.c_str(), e.what());
  }
}

// ---- state (channels and their settings) ----

std::string statePath() { return gCfg.stateDir + "/state.json"; }

void saveState() {
  json chans = json::array();
  {
    std::lock_guard<std::mutex> l(gChMu);
    for (auto& c : gChannels) chans.push_back({{"id", c->id()}, {"settings", c->settings().toJson()}});
  }
  json j = {{"version", 1}, {"channels", chans}};
  if (!writeFileAtomic(statePath(), j.dump(2))) fprintf(stderr, "cannot save %s\n", statePath().c_str());
}

std::vector<std::pair<int, ChannelSettings>> loadState() {
  std::vector<std::pair<int, ChannelSettings>> out;
  try {
    if (fs::exists(statePath())) {
      json j = json::parse(readFile(statePath()));
      for (auto& c : j.value("channels", json::array())) out.push_back({c.value("id", 1), ChannelSettings::fromJson(c["settings"])});
    }
  } catch (const std::exception& e) {
    fprintf(stderr, "state %s: %s (starting fresh)\n", statePath().c_str(), e.what());
  }
  if (out.empty()) {
    ChannelSettings s;
    s.output.mode = "1080i5994";
    out.push_back({1, s});
  }
  return out;
}

// Removed channels stay in gRetired until their browser has closed, then they are freed.
void reapRetired() {
  std::lock_guard<std::mutex> l(gChMu);
  gRetired.erase(std::remove_if(gRetired.begin(), gRetired.end(), [](const std::shared_ptr<Channel>& c) { return c->browserClosed(); }),
                 gRetired.end());
}

std::shared_ptr<Channel> channelById(int id) {
  std::lock_guard<std::mutex> l(gChMu);
  for (auto& c : gChannels)
    if (c->id() == id) return c;
  return nullptr;
}

// ---- health (for monitoring) ----

json healthJson() {
  json chans = json::array();
  bool ok = true;
  std::lock_guard<std::mutex> l(gChMu);
  for (auto& c : gChannels) {
    json st = c->status();
    json onAir = json::array();
    for (auto& ly : st["layers"])
      if (ly.value("state", "") == "playing") onAir.push_back(ly.value("name", ""));
    bool enabled = st["settings"].value("outputEnabled", false);
    bool running = st["output"].value("running", false);
    bool ndiOn = st["settings"]["ndi"].value("enabled", false);
    bool ndiRun = st["ndi"].value("running", false);
    bool omtOn = st["settings"]["omt"].value("enabled", false);
    bool omtRun = st["omt"].value("running", false);
    if ((enabled && !running) || (ndiOn && !ndiRun) || (omtOn && !omtRun)) ok = false;
    chans.push_back({{"id", std::to_string(c->id())},
                     {"label", st.value("label", "")},
                     {"output", running ? "running" : enabled ? "error" : "off"},
                     {"ndi", ndiRun ? "running" : ndiOn ? "error" : "off"},
                     {"omt", omtRun ? "running" : omtOn ? "error" : "off"},
                     {"error", st["output"].value("error", "")},
                     {"onAir", onAir}});
  }
  return {{"app", kApp}, {"name", kName}, {"ok", ok}, {"version", WEBKEYER_VERSION}, {"channels", chans}};
}

json devicesJson() {
  json devs = listDeckLinkDevices();
  json mine = json::object();
  {
    std::lock_guard<std::mutex> l(gChMu);
    for (auto& c : gChannels)
      for (auto& cl : c->claims()) mine[cl.first] = {{"channel", c->id()}, {"role", cl.second}};
  }
  for (auto& d : devs) {
    std::string id = d.value("id", "");
    d["mine"] = mine.contains(id) ? mine[id] : json(nullptr);
  }
  json modes = json::array();
  for (auto& m : videoModes()) modes.push_back({{"name", m.name}, {"label", m.label}, {"width", m.width}, {"height", m.height}});
  return {{"devices", devs}, {"modes", modes}};
}

// ---- sound library (files a layer can play when it goes in or out) ----

std::string audioDir() { return gCfg.stateDir + "/audio"; }

bool okAudioName(const std::string& n) {
  if (n.empty() || n.size() > 100 || n[0] == '.') return false;
  for (unsigned char c : n)
    if (!(isalnum(c) || c == '.' || c == '_' || c == '-' || c == ' ' || c == '(' || c == ')')) return false;
  size_t dot = n.rfind('.');
  if (dot == std::string::npos) return false;
  std::string ext = n.substr(dot + 1);
  for (auto& c : ext) c = (char)tolower((unsigned char)c);
  for (const char* e : {"wav", "mp3", "ogg", "opus", "flac", "m4a", "aac"})
    if (ext == e) return true;
  return false;
}

json audioList() {
  json a = json::array();
  std::error_code ec;
  for (auto& e : fs::directory_iterator(audioDir(), ec)) {
    std::string n = e.path().filename().string();
    if (e.is_regular_file(ec) && okAudioName(n)) a.push_back({{"name", n}, {"size", (int64_t)e.file_size(ec)}});
  }
  std::sort(a.begin(), a.end(), [](const json& x, const json& y) { return x.value("name", "") < y.value("name", ""); });
  return a;
}

// {in, out, volume, loop} as sent by the control page: only known files and sane values go on.
json cleanAudio(const json& in, std::string& err) {
  json out = json::object();
  if (!in.is_object()) return out;
  for (const char* k : {"in", "out"}) {
    std::string f = in.value(k, "");
    if (f.empty()) continue;
    if (!okAudioName(f) || !fs::exists(fs::path(audioDir()) / f)) return err = "no such sound: " + f, json::object();
    out[k] = f;
  }
  if (out.empty()) return out;
  double v = in.contains("volume") && in["volume"].is_number() ? in["volume"].get<double>() : 1.0;
  out["volume"] = std::max(0.0, std::min(1.0, v));
  out["loop"] = in.value("loop", false);
  return out;
}

// ---- layer commands ----

json fillDefaults(const json& schema, json data) {
  if (!data.is_object()) data = json::object();
  if (!schema.is_object() || !schema.contains("properties") || !schema["properties"].is_object()) return data;
  for (auto& [k, p] : schema["properties"].items())
    if (!data.contains(k) && p.is_object() && p.contains("default")) data[k] = p["default"];
  return data;
}

HttpResponse layerOp(const std::shared_ptr<Channel>& ch, int layer, const std::string& op, const json& body) {
  LayerState st;
  bool have = ch->layer(layer, st);
  json cmd = {{"layer", layer}};
  json r;

  if (op == "load") {
    std::string gid = body.value("graphicId", "");
    Graphic g;
    if (!gStore->find(gid, g)) return HttpResponse::error(404, "no such graphic: " + gid);
    json data = fillDefaults(g.manifest.value("schema", json::object()), body.value("data", json::object()));
    std::string aerr;
    json audio = cleanAudio(body.value("audio", json::object()), aerr);
    if (!aerr.empty()) return HttpResponse::error(400, aerr);
    cmd["op"] = "load";
    cmd["url"] = g.mainUrl();
    cmd["data"] = data;
    cmd["audio"] = audio;
    cmd["fps"] = ch->fps();
    r = ch->command(cmd, 15000);
    if (!r.value("ok", false)) return HttpResponse::json(r.dump(), 409);
    st = LayerState();
    st.graphicId = g.id;
    st.name = g.manifest.value("name", g.id);
    st.data = data;
    st.audio = audio;
    st.state = "loaded";
    st.stepCount = g.manifest.value("stepCount", 1);
    ch->setLayer(layer, st);
    if (body.value("play", false)) return layerOp(ch, layer, "play", json::object());
  } else if (op == "play" || op == "next") {
    if (!have) return HttpResponse::error(409, "nothing loaded on layer " + std::to_string(layer));
    cmd["op"] = "play";
    cmd["delta"] = body.value("delta", 1);
    if (body.contains("goto")) cmd["goto"] = body["goto"];
    cmd["skipAnimation"] = body.value("skipAnimation", false);
    r = ch->command(cmd);
    if (!r.value("ok", false)) return HttpResponse::json(r.dump(), 409);
    st.state = "playing";
    if (r.contains("result") && r["result"].is_object() && r["result"].contains("currentStep") &&
        r["result"]["currentStep"].is_number())
      st.step = r["result"]["currentStep"];
    ch->setLayer(layer, st);
  } else if (op == "update") {
    if (!have) return HttpResponse::error(409, "nothing loaded on layer " + std::to_string(layer));
    json data = body.value("data", json::object());
    cmd["op"] = "update";
    cmd["data"] = data;
    cmd["skipAnimation"] = body.value("skipAnimation", false);
    r = ch->command(cmd);
    if (!r.value("ok", false)) return HttpResponse::json(r.dump(), 409);
    st.data = data;
    ch->setLayer(layer, st);
  } else if (op == "stop") {
    if (!have) return HttpResponse::error(409, "nothing loaded on layer " + std::to_string(layer));
    cmd["op"] = "stop";
    cmd["skipAnimation"] = body.value("skipAnimation", false);
    r = ch->command(cmd);
    if (!r.value("ok", false)) return HttpResponse::json(r.dump(), 409);
    st.state = "stopped";
    st.step = 0;
    ch->setLayer(layer, st);
  } else if (op == "custom") {
    if (!have) return HttpResponse::error(409, "nothing loaded on layer " + std::to_string(layer));
    cmd["op"] = "custom";
    cmd["actionId"] = body.value("id", "");
    cmd["payload"] = body.value("payload", json::object());
    r = ch->command(cmd);
    if (!r.value("ok", false)) return HttpResponse::json(r.dump(), 409);
  } else if (op == "move") {
    // Stacking order: delta > 0 brings the layer forward (swaps numbers with the next higher layer),
    // delta < 0 sends it back. The page keeps its elements; only their layer numbers change.
    if (!have) return HttpResponse::error(409, "nothing loaded on layer " + std::to_string(layer));
    int delta = body.value("delta", 1);
    json s = ch->status();
    int other = -1;
    for (auto& ly : s["layers"]) {
      int n = ly.value("layer", -1);
      if (delta > 0 && n > layer && (other < 0 || n < other)) other = n;
      if (delta < 0 && n < layer && (other < 0 || n > other)) other = n;
    }
    if (other < 0) return HttpResponse::json(json({{"ok", true}, {"moved", false}}).dump());
    LayerState so;
    if (!ch->layer(other, so)) return HttpResponse::error(409, "layer " + std::to_string(other) + " vanished");
    cmd["op"] = "swap";
    cmd["other"] = other;
    r = ch->command(cmd);
    if (!r.value("ok", false)) return HttpResponse::json(r.dump(), 409);
    ch->setLayer(layer, so);
    ch->setLayer(other, st);
    return HttpResponse::json(json({{"ok", true}, {"moved", true}, {"layer", other}}).dump());
  } else if (op == "clear") {
    cmd["op"] = "clear";
    r = ch->command(cmd);
    ch->eraseLayer(layer);
    if (!r.value("ok", false)) return HttpResponse::json(r.dump(), 409);
  } else {
    return HttpResponse::error(404, "unknown action " + op);
  }
  json out = {{"ok", true}, {"result", r.value("result", json(nullptr))}};
  if (ch->layer(layer, st)) out["layer"] = st.toJson(layer);
  return HttpResponse::json(out.dump());
}

json parseBody(const HttpRequest& r) {
  if (r.body.empty()) return json::object();
  try {
    return json::parse(r.body);
  } catch (...) {
    return json(nullptr);
  }
}

std::vector<std::string> split(const std::string& s, char c) {
  std::vector<std::string> v;
  size_t i = 0;
  while (i <= s.size()) {
    size_t j = s.find(c, i);
    if (j == std::string::npos) j = s.size();
    if (j > i) v.push_back(s.substr(i, j - i));
    i = j + 1;
  }
  return v;
}

HttpResponse channelsRoute(const HttpRequest& r) {
  reapRetired();
  auto parts = split(r.tail, '/');
  if (parts.empty()) return HttpResponse::error(404, "not found");
  int id = atoi(parts[0].c_str());
  auto ch = channelById(id);
  if (!ch) return HttpResponse::error(404, "no channel " + parts[0]);
  json body = parseBody(r);
  if (body.is_null()) return HttpResponse::error(400, "body is not valid JSON");

  if (parts.size() == 1) {
    if (r.method == "GET") return HttpResponse::json(ch->status().dump());
    if (r.method == "DELETE") {
      std::lock_guard<std::mutex> l(gChMu);
      if (gChannels.size() <= 1) return HttpResponse::error(409, "the last channel cannot be removed");
      gChannels.erase(std::remove(gChannels.begin(), gChannels.end(), ch), gChannels.end());
      gRetired.push_back(ch);
      ChannelSettings s = ch->settings();
      s.outputEnabled = false;
      s.ndi.enabled = false;
      s.omt.enabled = false;
      std::string err;
      ch->apply(s, err);
      postToUi([ch] { ch->closeBrowser(); });
    } else return HttpResponse::error(405, "method not allowed");
    saveState();
    return HttpResponse::json("{\"ok\":true}");
  }
  const std::string& what = parts[1];
  if (what == "settings" && r.method == "PUT") {
    ChannelSettings s = ChannelSettings::fromJson(body);
    std::string err;
    bool ok = ch->apply(s, err);
    saveState();
    json out = {{"ok", ok}, {"channel", ch->status()}};
    if (!ok) out["error"] = err;
    return HttpResponse::json(out.dump(), ok ? 200 : 409);
  }
  if (what == "preview" && r.method == "GET") {
    int w = r.query.count("w") ? atoi(r.query.at("w").c_str()) : 480, ow = 0, oh = 0;
    HttpResponse res;
    res.body = ch->preview(w, ow, oh);
    if (res.body.empty()) return HttpResponse::error(503, "no frame yet");
    res.contentType = "application/octet-stream";
    res.headers = "X-Width: " + std::to_string(ow) + "\r\nX-Height: " + std::to_string(oh) + "\r\n";
    return res;
  }
  if (what == "mirror" && r.method == "GET") {
    uint64_t since = r.query.count("since") ? strtoull(r.query.at("since").c_str(), nullptr, 10) : 0;
    std::string epoch = r.query.count("epoch") ? r.query.at("epoch") : "";
    return HttpResponse::json(ch->mirror(since, epoch).dump());
  }
  if (what == "clear" && r.method == "POST") {
    json st = ch->status();
    for (auto& ly : st["layers"]) layerOp(ch, ly.value("layer", 0), "clear", json::object());
    return HttpResponse::json("{\"ok\":true}");
  }
  if (what == "layers" && parts.size() == 4 && r.method == "POST") {
    int layer = atoi(parts[2].c_str());
    if (layer < 0 || layer > 99) return HttpResponse::error(400, "layers are numbered 0-99");
    return layerOp(ch, layer, parts[3], body);
  }
  return HttpResponse::error(404, "not found");
}

void setupRoutes(HttpServer& http) {
  http.route("GET", "/api/health", [](const HttpRequest&) { return HttpResponse::json(healthJson().dump()); });
  http.route("GET", "/api/devices", [](const HttpRequest&) { return HttpResponse::json(devicesJson().dump()); });
  http.route("GET", "/api/status", [](const HttpRequest&) {
    reapRetired();
    json chans = json::array();
    {
      std::lock_guard<std::mutex> l(gChMu);
      for (auto& c : gChannels) chans.push_back(c->status());
    }
    char host[256] = {0};
    gethostname(host, sizeof host - 1);
    return HttpResponse::json(json{{"app", kApp},
                                   {"name", kName},
                                   {"version", WEBKEYER_VERSION},
                                   {"server", host},
                                   {"maxChannels", gCfg.maxChannels},
                                   {"maxUploadMB", gCfg.maxUploadMB},
                                   {"channels", chans}}
                                  .dump());
  });
  http.route("GET", "/api/graphics", [](const HttpRequest&) { return HttpResponse::json(gStore->list().dump()); });
  http.route("POST", "/api/graphics", [](const HttpRequest& r) {
    std::string name = r.query.count("name") ? r.query.at("name") : "upload.zip";
    if (r.body.empty()) return HttpResponse::error(400, "send the .zip as the request body");
    std::vector<Graphic> added;
    std::string err;
    if (!gStore->upload(r.body, name, added, err)) return HttpResponse::error(400, err);
    json a = json::array();
    for (auto& g : added) a.push_back(g.toJson());
    fprintf(stderr, "graphics: uploaded %s (%zu graphic%s)\n", name.c_str(), added.size(), added.size() == 1 ? "" : "s");
    return HttpResponse::json(json{{"ok", true}, {"added", a}}.dump());
  });
  http.prefix("DELETE", "/api/graphics/", [](const HttpRequest& r) {
    std::string err;
    if (!gStore->removePackage(r.tail, err)) return HttpResponse::error(404, err);
    return HttpResponse::json("{\"ok\":true}");
  });
  http.route("GET", "/api/audio", [](const HttpRequest&) { return HttpResponse::json(audioList().dump()); });
  http.route("POST", "/api/audio", [](const HttpRequest& r) {
    std::string name = r.query.count("name") ? r.query.at("name") : "";
    if (!okAudioName(name)) return HttpResponse::error(400, "the file name may use letters, digits, space . _ - ( ) and must end in .wav .mp3 .ogg .opus .flac .m4a or .aac");
    if (r.body.empty()) return HttpResponse::error(400, "send the sound file as the request body");
    std::error_code ec;
    fs::create_directories(audioDir(), ec);
    if (!writeFileAtomic(audioDir() + "/" + name, r.body)) return HttpResponse::error(500, "cannot save " + name);
    fprintf(stderr, "audio: uploaded %s (%zu bytes)\n", name.c_str(), r.body.size());
    return HttpResponse::json(json{{"ok", true}, {"name", name}}.dump());
  });
  http.prefix("DELETE", "/api/audio/", [](const HttpRequest& r) {
    std::string name = HttpServer::urlDecode(r.tail);
    std::error_code ec;
    if (!okAudioName(name) || !fs::remove(fs::path(audioDir()) / name, ec)) return HttpResponse::error(404, "no such sound");
    return HttpResponse::json("{\"ok\":true}");
  });
  http.prefix("GET", "/audio/", [](const HttpRequest& r) {
    std::string name = HttpServer::urlDecode(r.tail);
    if (!okAudioName(name) || !fs::exists(fs::path(audioDir()) / name)) return HttpResponse::error(404, "not found");
    HttpResponse res;
    res.file = audioDir() + "/" + name;
    res.contentType = "";
    res.cache = false;
    return res;
  });
  http.route("GET", "/api/channels", [](const HttpRequest&) {
    json chans = json::array();
    std::lock_guard<std::mutex> l(gChMu);
    for (auto& c : gChannels) chans.push_back(c->status());
    return HttpResponse::json(chans.dump());
  });
  http.route("POST", "/api/channels", [](const HttpRequest&) {
    std::shared_ptr<Channel> ch;
    {
      std::lock_guard<std::mutex> l(gChMu);
      if ((int)gChannels.size() >= gCfg.maxChannels)
        return HttpResponse::error(409, "at most " + std::to_string(gCfg.maxChannels) + " channels (maxChannels in the config file)");
      int id = 1;
      for (bool taken = true; taken; ++id) {
        taken = false;
        for (auto& c : gChannels) taken |= c->id() == id;
        if (!taken) break;
      }
      ChannelSettings s;
      if (!gChannels.empty()) s.output.mode = gChannels[0]->settings().output.mode;
      ch = std::make_shared<Channel>(id, s, gCfg.port);
      gChannels.push_back(ch);
      std::sort(gChannels.begin(), gChannels.end(), [](auto& a, auto& b) { return a->id() < b->id(); });
    }
    postToUi([ch] { ch->createBrowser(); });
    saveState();
    return HttpResponse::json(ch->status().dump());
  });
  for (const char* m : {"GET", "PUT", "POST", "DELETE"}) http.prefix(m, "/api/channels/", channelsRoute);

  http.prefix("GET", "/graphics/", [](const HttpRequest& r) {
    std::string f = gStore->resolveFile(r.tail);
    if (f.empty()) return HttpResponse::error(404, "not found");
    HttpResponse res;
    res.file = f;
    res.contentType = "";
    res.cache = true;
    return res;
  });
  http.prefix("GET", "/", [](const HttpRequest& r) {
    std::string rel = r.path == "/" ? "index.html" : r.path.substr(1);
    fs::path p = (fs::path(gCfg.wwwDir) / rel).lexically_normal();
    auto check = p.lexically_relative(fs::path(gCfg.wwwDir).lexically_normal()).generic_string();
    if (check.empty() || check.compare(0, 2, "..") == 0) return HttpResponse::error(404, "not found");
    HttpResponse res;
    res.file = p.string();
    res.contentType = "";
    res.cache = true;
    return res;
  });
}

// ---- CEF application ----

class WkApp : public CefApp, public CefBrowserProcessHandler {
 public:
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  void OnBeforeCommandLineProcessing(const CefString& processType, CefRefPtr<CefCommandLine> cl) override {
    if (!processType.empty()) return;
    // Headless server: no display. WebGL (OGraf shader backgrounds need WebGL 2) runs on the CPU
    // through ANGLE + SwiftShader unless "gpu" is set; the GPU may be shared with other software.
    cl->AppendSwitchWithValue("ozone-platform", "headless");
    if (!gCfg.gpu) {
      cl->AppendSwitchWithValue("use-angle", "swiftshader");
      cl->AppendSwitch("enable-unsafe-swiftshader");
    } else {
      cl->AppendSwitchWithValue("use-angle", "vulkan");
    }
    cl->AppendSwitch("ignore-gpu-blocklist");
    cl->AppendSwitch("disable-background-timer-throttling");
    cl->AppendSwitch("disable-renderer-backgrounding");
    cl->AppendSwitch("disable-backgrounding-occluded-windows");
    cl->AppendSwitchWithValue("autoplay-policy", "no-user-gesture-required");
    cl->AppendSwitchWithValue("password-store", "basic");
    cl->AppendSwitch("disable-component-update");
    cl->AppendSwitch("no-first-run");
  }
  void OnContextInitialized() override {
    std::lock_guard<std::mutex> l(gChMu);
    for (auto& c : gChannels) c->createBrowser();
  }

 private:
  IMPLEMENT_REFCOUNTING(WkApp);
};

void onSignal(int) { gQuit = true; }

void usage() {
  printf(
      "WebKeyer %s: OGraf HTML graphics to DeckLink SDI key + fill\n"
      "  --config FILE   config file (default /etc/webkeyer/config.json)\n"
      "  --port N        web page port (overrides the config)\n"
      "  --www DIR       web page files\n"
      "  --state DIR     graphics library and settings\n"
      "  --list          list DeckLink devices and exit\n",
      WEBKEYER_VERSION);
}

}  // namespace

int main(int argc, char* argv[]) {
  CefMainArgs mainArgs(argc, argv);
  CefRefPtr<WkApp> app = new WkApp();
  // Chromium's helper processes run this same binary; they return here.
  int code = CefExecuteProcess(mainArgs, app, nullptr);
  if (code >= 0) return code;

  std::string configPath = "/etc/webkeyer/config.json";
  int portOverride = 0;
  std::string wwwOverride, stateOverride;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--config") configPath = next();
    else if (a == "--port") portOverride = atoi(next().c_str());
    else if (a == "--www") wwwOverride = next();
    else if (a == "--state") stateOverride = next();
    else if (a == "--list") {
      printf("%s\n", listDeckLinkDevices().dump(2).c_str());
      return 0;
    } else if (a == "--version") {
      printf("webkeyer %s\n", WEBKEYER_VERSION);
      return 0;
    } else if (a == "--help" || a == "-h") {
      usage();
      return 0;
    }
  }
  loadConfig(configPath);
  if (portOverride) gCfg.port = portOverride;
  if (!wwwOverride.empty()) gCfg.wwwDir = wwwOverride;
  if (!stateOverride.empty()) gCfg.stateDir = stateOverride;
  std::error_code ec;
  fs::create_directories(gCfg.stateDir, ec);

  gStore = std::make_unique<GraphicsStore>(gCfg.stateDir + "/graphics");
  gStore->scan();

  HttpServer http;
  http.setMaxBody((size_t)gCfg.maxUploadMB << 20);
  if (gCfg.authEnabled && !gCfg.authPassword.empty()) http.setAuth(gCfg.authUser, gCfg.authPassword);
  setupRoutes(http);
  if (!http.listenTcp(gCfg.bind, gCfg.port)) return 1;

  for (auto& [id, s] : loadState()) gChannels.push_back(std::make_shared<Channel>(id, s, gCfg.port));

  CefSettings settings;
  settings.windowless_rendering_enabled = true;
  settings.no_sandbox = true;
  settings.multi_threaded_message_loop = false;
  // Chromium logs harmless desktop-session errors (D-Bus, UPower) on a server; WebKeyer reports what
  // matters itself, so keep Chromium to fatal errors unless WEBKEYER_CEF_LOG is set.
  settings.log_severity = getenv("WEBKEYER_CEF_LOG") ? LOGSEVERITY_WARNING : LOGSEVERITY_FATAL;
  settings.remote_debugging_port = gCfg.devtoolsPort;
  CefString(&settings.root_cache_path) = gCfg.stateDir + "/cef";
  CefString(&settings.log_file) = gCfg.stateDir + "/cef.log";
  if (!CefInitialize(mainArgs, settings, app, nullptr)) {
    fprintf(stderr, "Chromium (CEF) failed to start\n");
    return 1;
  }

  // Outputs start once the pages exist; they show transparent (key black) until a graphic plays.
  std::thread([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    std::vector<std::shared_ptr<Channel>> chans;
    {
      std::lock_guard<std::mutex> l(gChMu);
      chans = gChannels;
    }
    for (auto& c : chans) {
      ChannelSettings s = c->settings();
      std::string err;
      if ((s.outputEnabled || s.ndi.enabled || s.omt.enabled) && !c->apply(s, err)) fprintf(stderr, "channel %d: output not started: %s\n", c->id(), err.c_str());
    }
  }).detach();

  signal(SIGTERM, onSignal);
  signal(SIGINT, onSignal);
  std::thread([] {
    while (!gQuit) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    fprintf(stderr, "stopping\n");
    std::vector<std::shared_ptr<Channel>> chans;
    {
      std::lock_guard<std::mutex> l(gChMu);
      chans = gChannels;
    }
    for (auto& c : chans) {
      ChannelSettings s = c->settings();
      s.outputEnabled = false;
      s.ndi.enabled = false;
      s.omt.enabled = false;
      std::string err;
      c->apply(s, err);  // stops the SDI output (settings on disk keep it enabled)
    }
    postToUi([chans] {
      for (auto& c : chans) c->closeBrowser();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    postToUi([] { CefQuitMessageLoop(); });
  }).detach();

  fprintf(stderr, "WebKeyer %s on port %d\n", WEBKEYER_VERSION, gCfg.port);
  CefRunMessageLoop();
  http.stop();
  CefShutdown();
  return 0;
}
