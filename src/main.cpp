// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
//
// WebKeyer: OGraf (HTML5) graphics rendered off-screen in Chromium (CEF) and played out as SDI
// key + fill through Blackmagic DeckLink cards, controlled from a web page.
#include <signal.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "channel.h"
#include "devices.h"
#include "graphics.h"
#include "http_server.h"
#include "include/cef_app.h"
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include "include/wrapper/cef_library_loader.h"
#include "mac_app.h"
#endif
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
  std::string authUser = "admin", authPassword, authApiKey;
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
// Held by a card profile switch; shared by everything that starts or stops an output.
std::shared_mutex gSwitchMu;
std::atomic<bool> gRestarting{false};
const char* kSwitchBusy = "outputs or the card profile are being changed right now; try again in a moment";
std::vector<std::shared_ptr<Channel>> gChannels;
std::vector<std::shared_ptr<Channel>> gRetired;  // removed channels, kept until their browser is gone
std::atomic<bool> gQuit{false};

bool writeFileAtomic(const std::string& p, const std::string& data) {
  static std::atomic<unsigned> seq{0};
  std::string tmp = p + ".tmp" + std::to_string(++seq);  // two writers never share a temporary file
  std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
  f.write(data.data(), (std::streamsize)data.size());
  f.close();  // flushes: a full disk shows up here, before the good file is replaced
  if (f.fail() || rename(tmp.c_str(), p.c_str()) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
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
        gCfg.authApiKey = h["auth"].value("apiKey", "");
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
  static std::mutex saveMu;  // saves happen one after the other, so the newest settings are what stays on disk
  std::lock_guard<std::mutex> sl(saveMu);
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
    bool dispOn = st["settings"]["display"].value("enabled", false);
    bool dispRun = st["display"].value("running", false);
    if ((enabled && !running) || (ndiOn && !ndiRun) || (omtOn && !omtRun) || (dispOn && !dispRun)) ok = false;
    chans.push_back({{"id", std::to_string(c->id())},
                     {"label", st.value("label", "")},
                     {"output", running ? "running" : enabled ? "error" : "off"},
                     {"ndi", ndiRun ? "running" : ndiOn ? "error" : "off"},
                     {"omt", omtRun ? "running" : omtOn ? "error" : "off"},
                     {"display", dispRun ? "running" : dispOn ? "error" : "off"},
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
  return {{"devices", devs}, {"displays", listDisplays()}, {"modes", modes}};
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

// ---- layer names: a channel's layer can be called by name instead of number ----

std::mutex gNameMu;
std::map<int, std::map<std::string, int>> gLayerNames;  // channel -> name -> layer number

std::string layerNamesPath() { return gCfg.stateDir + "/layernames.json"; }

void saveLayerNames() {  // caller holds gNameMu
  json j = json::object();
  for (auto& [c, m] : gLayerNames) {
    json o = json::object();
    for (auto& [n, l] : m) o[n] = l;
    j[std::to_string(c)] = o;
  }
  if (!writeFileAtomic(layerNamesPath(), j.dump(2))) fprintf(stderr, "cannot save %s\n", layerNamesPath().c_str());
}

void loadLayerNames() {
  try {
    json j = json::parse(readFile(layerNamesPath()));
    std::lock_guard<std::mutex> l(gNameMu);
    for (auto& [c, o] : j.items())
      for (auto& [n, v] : o.items())
        if (v.is_number_integer()) gLayerNames[atoi(c.c_str())][n] = v.get<int>();
  } catch (...) {
  }
}

bool isDigits(const std::string& s) {
  if (s.empty()) return false;
  for (unsigned char c : s)
    if (!isdigit(c)) return false;
  return true;
}

bool validLayerName(const std::string& n) {
  if (n.empty() || n.size() > 32 || isDigits(n) || n == "names") return false;
  for (unsigned char c : n)
    if (!(isalnum(c) || c == '_' || c == '-')) return false;
  return true;
}

std::string nameOfLayer(int chId, int layer) {
  std::lock_guard<std::mutex> l(gNameMu);
  for (auto& [n, num] : gLayerNames[chId])
    if (num == layer) return n;
  return "";
}

bool layerByName(int chId, const std::string& name, int& layer) {
  std::lock_guard<std::mutex> l(gNameMu);
  auto& m = gLayerNames[chId];
  for (auto& [n, num] : m) {
    if (strcasecmp(n.c_str(), name.c_str()) == 0) { layer = num; return true; }
  }
  return false;
}

// Gives a layer a name (an empty name removes it). A name belongs to one layer: reusing it moves it.
bool setLayerName(int chId, int layer, const std::string& name, std::string& err) {
  if (!name.empty() && !validLayerName(name)) {
    err = "a layer name is 1-32 letters, digits, - or _, not only digits, and not \"names\"";
    return false;
  }
  std::lock_guard<std::mutex> l(gNameMu);
  auto& m = gLayerNames[chId];
  for (auto it = m.begin(); it != m.end();) {
    if (it->second == layer || (!name.empty() && strcasecmp(it->first.c_str(), name.c_str()) == 0)) it = m.erase(it);
    else ++it;
  }
  if (!name.empty()) m[name] = layer;
  saveLayerNames();
  return true;
}

json layerJson(int chId, int layer, const LayerState& st) {
  json j = st.toJson(layer);
  std::string n = nameOfLayer(chId, layer);
  if (!n.empty()) j["layerName"] = n;
  return j;
}

HttpResponse layerOp(const std::shared_ptr<Channel>& ch, int layer, const std::string& op, const json& body) {
  LayerState st;
  bool have = ch->layer(layer, st);
  json cmd = {{"layer", layer}};
  json r;

  if (op == "name") {
    std::string nm = body.value("name", ""), nerr;
    if (!setLayerName(ch->id(), layer, nm, nerr)) return HttpResponse::error(400, nerr);
    return HttpResponse::json(json{{"ok", true}, {"layer", layer}, {"layerName", nm}}.dump());
  }
  if (op == "load") {
    std::string gid = body.value("graphicId", "");
    if (body.contains("layerName") && body["layerName"].is_string()) {
      std::string nerr;
      if (!setLayerName(ch->id(), layer, body["layerName"].get<std::string>(), nerr)) return HttpResponse::error(400, nerr);
    }
    Graphic g;
    if (!gStore->find(gid, g)) return HttpResponse::error(404, "no such graphic: " + gid);
    json data = fillDefaults(g.manifest.value("schema", json::object()), body.value("data", json::object()));
    std::string aerr;
    json audio;
    const bool isPage = g.manifest.value("v_kind", "") == "page";
    if (isPage) {
      // A web page has no in/out/loop sounds, only on/off and volume. Its sound is captured together with
      // everything else on the channel, so the setting is a gain on the channel's captured audio.
      json a = body.value("audio", json::object());
      bool on = a.is_object() ? a.value("on", true) : true;
      double v = a.is_object() && a.contains("volume") && a["volume"].is_number() ? a["volume"].get<double>() : 1.0;
      v = std::max(0.0, std::min(1.0, v));
      audio = json{{"on", on}, {"volume", v}};
      ch->setAudioGain(on ? (float)v : 0.f);
    } else {
      audio = cleanAudio(body.value("audio", json::object()), aerr);
      if (!aerr.empty()) return HttpResponse::error(400, aerr);
      ch->setAudioGain(1.f);
    }
    cmd["op"] = "load";
    cmd["url"] = g.mainUrl();
    cmd["data"] = data;
    cmd["audio"] = isPage ? json::object() : audio;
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
    // Fields not named in the request keep their current value, so {"data":{"name":"Alex"}} changes one field.
    json data = st.data.is_object() ? json(st.data) : json::object();
    json patch = body.value("data", json::object());
    if (patch.is_object())
      for (auto& [k, v] : patch.items()) data[k] = v;
    cmd["op"] = "update";
    cmd["data"] = data;
    cmd["skipAnimation"] = body.value("skipAnimation", false);
    r = ch->command(cmd);
    if (!r.value("ok", false)) return HttpResponse::json(r.dump(), 409);
    st.data = data;
    ch->setLayer(layer, st);
    // "play": true brings it in as well, unless it is already on air (play again would be the next step).
    if (body.value("play", false) && st.state != "playing") return layerOp(ch, layer, "play", json{{"skipAnimation", body.value("skipAnimation", false)}});
  } else if (op == "on") {
    // Idempotent "bring on air": optional fields first, then play unless already playing.
    if (!have) return HttpResponse::error(409, "nothing loaded on layer " + std::to_string(layer));
    if (body.contains("data") && body["data"].is_object() && !body["data"].empty()) {
      HttpResponse u = layerOp(ch, layer, "update", json{{"data", body["data"]}, {"skipAnimation", body.value("skipAnimation", false)}});
      if (u.status != 200) return u;
    }
    if (!ch->layer(layer, st)) return HttpResponse::error(409, "layer " + std::to_string(layer) + " vanished");
    if (st.state == "playing") return HttpResponse::json(json{{"ok", true}, {"layer", layerJson(ch->id(), layer, st)}}.dump());
    return layerOp(ch, layer, "play", json{{"skipAnimation", body.value("skipAnimation", false)}});
  } else if (op == "off") {
    // Idempotent "take off air" (animates out; the graphic stays loaded, so "on" brings it back).
    if (!have) return HttpResponse::error(409, "nothing loaded on layer " + std::to_string(layer));
    if (st.state != "playing") return HttpResponse::json(json{{"ok", true}, {"layer", layerJson(ch->id(), layer, st)}}.dump());
    return layerOp(ch, layer, "stop", json{{"skipAnimation", body.value("skipAnimation", false)}});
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
  if (ch->layer(layer, st)) out["layer"] = layerJson(ch->id(), layer, st);
  return HttpResponse::json(out.dump());
}

// One layer: its state and fields, plus what the loaded graphic offers (field schema, custom actions).
HttpResponse layerInfo(const std::shared_ptr<Channel>& ch, int layer) {
  LayerState st;
  if (!ch->layer(layer, st)) return HttpResponse::error(404, "nothing loaded on layer " + std::to_string(layer));
  json j = layerJson(ch->id(), layer, st);
  Graphic g;
  if (gStore->find(st.graphicId, g)) {
    json gj = g.toJson();
    j["schema"] = gj["schema"];
    j["customActions"] = gj["customActions"];
  }
  return HttpResponse::json(j.dump());
}

// Query string -> request body for GET calls. play, skipAnimation, delta and goto are options; every
// other parameter is a field of the graphic (or write data.<field> to be explicit). Values are typed by
// the graphic's schema (number, integer, boolean), everything else stays text.
json bodyFromQuery(const std::shared_ptr<Channel>& ch, int layer, const HttpRequest& r) {
  json props = json::object();
  LayerState st;
  Graphic g;
  if (ch->layer(layer, st) && gStore->find(st.graphicId, g)) {
    json s = g.manifest.value("schema", json::object());
    if (s.is_object() && s.contains("properties") && s["properties"].is_object()) props = s["properties"];
  }
  auto truthy = [](const std::string& v) { return v.empty() || v == "1" || v == "true" || v == "yes" || v == "on"; };
  json b = json::object(), data = json::object();
  for (auto& [k, v] : r.query) {
    if (k == "play" || k == "skipAnimation") { b[k] = truthy(v); continue; }
    if (k == "delta") { b[k] = atoi(v.c_str()); continue; }
    if (k == "goto") { b[k] = atoi(v.c_str()); continue; }
    std::string field = k.rfind("data.", 0) == 0 ? k.substr(5) : k;
    std::string type = "string";
    if (props.contains(field) && props[field].is_object() && props[field].contains("type") && props[field]["type"].is_string())
      type = props[field]["type"].get<std::string>();
    if (type == "boolean") data[field] = truthy(v);
    else if (type == "integer") data[field] = (long long)atoll(v.c_str());
    else if (type == "number") data[field] = atof(v.c_str());
    else data[field] = v;
  }
  if (!data.empty()) b["data"] = data;
  return b;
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

HttpResponse channelsHandler(const HttpRequest& r) {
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
      std::shared_lock<std::shared_mutex> sw(gSwitchMu, std::try_to_lock);
      if (!sw.owns_lock() || gRestarting) return HttpResponse::error(409, kSwitchBusy);
      {
        std::lock_guard<std::mutex> l(gChMu);
        auto it = std::find(gChannels.begin(), gChannels.end(), ch);
        if (it == gChannels.end()) return HttpResponse::error(404, "no channel " + parts[0]);
        if (gChannels.size() <= 1) return HttpResponse::error(409, "the last channel cannot be removed");
        gChannels.erase(it);
        gRetired.push_back(ch);
      }
      // Stopping the outputs takes a moment: not under the lock, which status and health need.
      ChannelSettings s = ch->settings();
      s.outputEnabled = false;
      s.ndi.enabled = false;
      s.omt.enabled = false;
      s.display.enabled = false;
      std::string err;
      ch->apply(s, err);
      postToUi([ch] { ch->closeBrowser(); });
      // A new channel may get this number again; it must not inherit the layer names.
      std::lock_guard<std::mutex> l(gNameMu);
      if (gLayerNames.erase(ch->id())) saveLayerNames();
    } else return HttpResponse::error(405, "method not allowed");
    saveState();
    return HttpResponse::json("{\"ok\":true}");
  }
  const std::string& what = parts[1];
  if (what == "settings" && r.method == "PUT") {
    std::shared_lock<std::shared_mutex> sw(gSwitchMu, std::try_to_lock);
    if (!sw.owns_lock() || gRestarting) return HttpResponse::error(409, kSwitchBusy);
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
    // ?since=<X-Frame of the last answer>: an empty answer with X-Unchanged when the picture is still the same.
    uint64_t since = r.query.count("since") ? strtoull(r.query.at("since").c_str(), nullptr, 10) : 0, frame = 0;
    HttpResponse res;
    res.body = ch->preview(w, ow, oh, since, frame);
    res.contentType = "application/octet-stream";
    res.headers = "X-Frame: " + std::to_string(frame) + "\r\n";
    if (since && since == frame) {
      res.headers += "X-Unchanged: 1\r\n";
      return res;
    }
    if (res.body.empty()) return HttpResponse::error(503, "no frame yet");
    res.headers += "X-Width: " + std::to_string(ow) + "\r\nX-Height: " + std::to_string(oh) + "\r\n";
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
  if (what == "layers" && r.method == "GET" && parts.size() == 2) {
    json st = ch->status();
    json out = json::array();
    for (auto& ly : st["layers"]) {
      std::string n = nameOfLayer(id, ly.value("layer", -1));
      if (!n.empty()) ly["layerName"] = n;
      out.push_back(ly);
    }
    return HttpResponse::json(out.dump());
  }
  if (what == "layers" && parts.size() == 3 && parts[2] == "names" && r.method == "GET") {
    std::lock_guard<std::mutex> l(gNameMu);
    json o = json::object();
    for (auto& [n, num] : gLayerNames[id]) o[n] = num;
    return HttpResponse::json(o.dump());
  }
  if (what == "layers" && parts.size() >= 3 && (r.method == "GET" || r.method == "POST")) {
    // The layer is a number, or a name given with POST .../layers/<n>/name or "layerName" in load.
    std::string tok = HttpServer::urlDecode(parts[2]);
    int layer = -1;
    if (isDigits(tok)) layer = atoi(tok.c_str());
    else if (!layerByName(id, tok, layer))
      return HttpResponse::error(404, "no layer named \"" + tok + "\" (name one with POST .../layers/<number>/name {\"name\":\"" + tok + "\"})");
    if (layer < 0 || layer > 99) return HttpResponse::error(400, "layers are numbered 0-99");
    if (parts.size() == 3 && r.method == "GET") return layerInfo(ch, layer);
    if (parts.size() == 4) {
      // GET works too (Companion, Stream Deck, a browser): the query string carries the fields.
      if (r.method == "GET" && (parts[3] == "load" || parts[3] == "name")) return HttpResponse::error(405, parts[3] + " needs POST");
      return layerOp(ch, layer, parts[3], r.method == "GET" ? bodyFromQuery(ch, layer, r) : body);
    }
  }
  return HttpResponse::error(404, "not found");
}

// A value of the wrong type in a request ({"delta":"x"}, a list instead of an object, broken UTF-8) is the
// caller's mistake.
HttpResponse channelsRoute(const HttpRequest& r) {
  try {
    return channelsHandler(r);
  } catch (const json::exception& e) {
    fprintf(stderr, "http: %s %s: %s\n", r.method.c_str(), r.path.c_str(), e.what());
    return HttpResponse::error(400, "a value in the request has the wrong type or is not valid text");
  }
}

// ---- API key managed from the settings page; kept in the state folder, applied without a restart ----

std::string apiKeyPath() { return gCfg.stateDir + "/auth.json"; }

std::string loadApiKeyFile() {
  try {
    return json::parse(readFile(apiKeyPath())).value("apiKey", "");
  } catch (...) {
    return "";
  }
}

bool validApiKey(const std::string& k) {  // letters, digits and - _ . ~ only, so it is safe in a header and a cookie
  if (k.size() < 8 || k.size() > 128) return false;
  for (unsigned char c : k)
    if (!(isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')) return false;
  return true;
}

void setupRoutes(HttpServer& http) {
  http.route("GET", "/api/auth", [&http](const HttpRequest&) {
    std::string k = http.apiKey();
    return HttpResponse::json(json{{"keySet", !k.empty()}, {"key", k}}.dump());
  });
  http.route("PUT", "/api/auth", [&http](const HttpRequest& r) {
    std::string k;
    try {
      k = json::parse(r.body).value("apiKey", "");
    } catch (...) {
      return HttpResponse::error(400, "expected JSON like {\"apiKey\":\"...\"}");
    }
    if (!k.empty() && !validApiKey(k)) return HttpResponse::error(400, "the key needs 8 to 128 letters, digits or - _ . ~");
    if (!writeFileAtomic(apiKeyPath(), json{{"apiKey", k}}.dump())) return HttpResponse::error(500, "cannot save the key");
    chmod(apiKeyPath().c_str(), 0600);
    http.setApiKey(k);
    return HttpResponse::json(json{{"ok", true}, {"keySet", !k.empty()}}.dump());
  });
  http.route("GET", "/api/health", [](const HttpRequest&) { return HttpResponse::json(healthJson().dump()); });
  http.route("GET", "/api/devices", [](const HttpRequest&) { return HttpResponse::json(devicesJson().dump()); });
  // Switches a card to the full-duplex keying profile (card keyer) or the half-duplex one (two outputs), only with
  // {"confirm":true}: every connector on the card changes and whatever uses it is interrupted. The SDI outputs on
  // the card are turned off first; they come back when the switch fails.
  auto switchProfile = [](const HttpRequest& r, bool full) -> HttpResponse {
    json body = parseBody(r);
    if (!body.is_object()) return HttpResponse::error(400, "body is not valid JSON");
    if (!body.contains("confirm") || body["confirm"] != json(true))
      return HttpResponse::error(400, "switching the card profile interrupts everything that uses the card; send {\"confirm\":true} to go ahead");
    std::unique_lock<std::shared_mutex> sw(gSwitchMu, std::try_to_lock);
    if (!sw.owns_lock() || gRestarting) return HttpResponse::error(409, kSwitchBusy);

    std::string card = body.contains("card") && body["card"].is_string() ? body["card"].get<std::string>() : "";
    const json devs = listDeckLinkDevices();
    if (card.empty()) {
      for (auto& d : devs) {
        if (!d.value("cardSwitchable", false) || d.value("cardId", "") == card) continue;
        if (!card.empty()) return HttpResponse::error(400, "there is more than one card: name one with \"card\" (cardId in /api/devices)");
        card = d.value("cardId", "");
      }
      if (card.empty()) return HttpResponse::error(409, "no DeckLink card here has a choice of profiles");
    }
    auto onCard = [&](const std::string& dev) {
      for (auto& d : devs)
        if (d.value("id", "") == dev || std::to_string(d.value("index", 0)) == dev) return d.value("cardId", "") == card;
      return false;
    };
    bool already = false;
    for (auto& d : devs) already = already || (d.value("cardId", "") == card && d.value("cardProfile", "") == (full ? "full" : "half"));
    std::string err;
    bool ok = true, restart = false;
    if (!already) {
      std::vector<std::shared_ptr<Channel>> chans;
      {
        std::lock_guard<std::mutex> l(gChMu);
        chans = gChannels;
      }
      std::vector<std::pair<std::shared_ptr<Channel>, ChannelSettings>> stopped;
      for (auto& c : chans) {
        ChannelSettings s = c->settings();
        if (!s.outputEnabled || !(onCard(s.output.fillDevice) || (s.output.keyMode == "dual" && onCard(s.output.keyDevice)))) continue;
        stopped.push_back({c, s});
        s.outputEnabled = false;
        std::string e;
        c->apply(s, e);
      }
      ok = switchCardProfile(card, full, err, restart);
      fprintf(stderr, "card %s: switch to %s duplex: %s\n", card.c_str(), full ? "full" : "half", ok ? "done" : err.c_str());
      if (!ok)
        for (auto& [c, s] : stopped) {  // as it was; after a restart the outputs start from the saved settings
          std::string e;
          if (!c->apply(s, e)) fprintf(stderr, "channel %d: output not started: %s\n", c->id(), e.c_str());
        }
      saveState();
    }
    json out = devicesJson();
    out["ok"] = ok;
    out["restarting"] = restart;
    if (!ok) out["error"] = err;
    if (restart) {  // the service manager starts us again
      gRestarting = true;
      std::thread([] { std::this_thread::sleep_for(std::chrono::milliseconds(800)); _exit(1); }).detach();
    }
    return HttpResponse::json(out.dump(), ok ? 200 : 409);
  };
  http.route("POST", "/api/devices/keyer-profile", [switchProfile](const HttpRequest& r) { return switchProfile(r, true); });
  http.route("POST", "/api/devices/dual-profile", [switchProfile](const HttpRequest& r) { return switchProfile(r, false); });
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
  // A web page (URL) as a graphic: {name, url, width?, height?, x?, y?, scale?, transition?, reloadMinutes?, fields?}.
  // The same name replaces the earlier page. It then loads like any graphic (graphicId from /api/graphics).
  http.route("POST", "/api/pages", [](const HttpRequest& r) {
    json spec;
    try {
      spec = json::parse(r.body);
    } catch (...) {
      return HttpResponse::error(400, "send a JSON body {\"name\":\"...\",\"url\":\"https://...\"}");
    }
    std::vector<Graphic> added;
    std::string err;
    if (!gStore->addPage(spec, added, err)) return HttpResponse::error(400, err);
    fprintf(stderr, "graphics: web page %s\n", added.empty() ? "?" : added[0].id.c_str());
    json a = json::array();
    for (auto& g : added) a.push_back(g.toJson());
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
#ifdef __APPLE__
    // macOS: ANGLE runs on Metal; no ozone layer. "gpu": false still falls back to SwiftShader.
    if (!gCfg.gpu) {
      cl->AppendSwitchWithValue("use-angle", "swiftshader");
      cl->AppendSwitch("enable-unsafe-swiftshader");
    } else {
      cl->AppendSwitchWithValue("use-angle", "metal");
    }
    cl->AppendSwitch("use-mock-keychain");
#else
    cl->AppendSwitchWithValue("ozone-platform", "headless");
    if (!gCfg.gpu) {
      cl->AppendSwitchWithValue("use-angle", "swiftshader");
      cl->AppendSwitch("enable-unsafe-swiftshader");
    } else {
      cl->AppendSwitchWithValue("use-angle", "vulkan");
    }
#endif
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
#ifdef __APPLE__
  // The CEF framework is inside the app bundle (Contents/Frameworks), loaded at run time.
  CefScopedLibraryLoader libraryLoader;
  if (!libraryLoader.LoadInMain()) {
    fprintf(stderr, "cannot load the Chromium Embedded Framework (run webkeyer from its .app bundle)\n");
    return 1;
  }
  wkMacCreateApplication();
#endif
  CefMainArgs mainArgs(argc, argv);
  CefRefPtr<WkApp> app = new WkApp();
  // Chromium's helper processes run this same binary; they return here.
  int code = CefExecuteProcess(mainArgs, app, nullptr);
  if (code >= 0) return code;

#ifdef __APPLE__
  {
    // Defaults for the app bundle: web files in Contents/Resources/www, settings in Application Support.
    char exe[4096];
    uint32_t sz = sizeof exe;
    if (_NSGetExecutablePath(exe, &sz) == 0) {
      std::string dir = fs::path(exe).parent_path().string();  // .../WebKeyer.app/Contents/MacOS
      std::string www = fs::path(dir).parent_path().string() + "/Resources/www";
      if (fs::exists(www)) gCfg.wwwDir = www;
    }
    if (const char* h = getenv("HOME")) gCfg.stateDir = std::string(h) + "/Library/Application Support/WebKeyer";
  }
  std::string configPath = gCfg.stateDir + "/config.json";
#else
  std::string configPath = "/etc/webkeyer/config.json";
#endif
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
#ifdef __APPLE__
  wkMacSetPort(gCfg.port);
  wkMacSetStatusProvider([] {
    // "Keyer 1: display on, SDI off" for each channel, read when the menu opens
    std::string out;
    json h = healthJson();
    for (auto& c : h["channels"]) {
      if (!out.empty()) out += "  ·  ";
      out += c.value("label", "") + ": ";
      std::string parts;
      for (const char* k : {"output", "display", "ndi", "omt"}) {
        std::string v = c.value(k, "off");
        if (v == "off") continue;
        parts += (parts.empty() ? "" : ", ") + std::string(k == std::string("output") ? "SDI" : k) + (v == "running" ? " on" : " error");
      }
      out += parts.empty() ? "outputs off" : parts;
    }
    return out;
  });
#endif
  if (!wwwOverride.empty()) gCfg.wwwDir = wwwOverride;
  if (!stateOverride.empty()) gCfg.stateDir = stateOverride;
  std::error_code ec;
  fs::create_directories(gCfg.stateDir, ec);

  gStore = std::make_unique<GraphicsStore>(gCfg.stateDir + "/graphics");
  gStore->scan();
  loadLayerNames();

  HttpServer http;
  http.setMaxBody((size_t)gCfg.maxUploadMB << 20);
  if (gCfg.authEnabled && !gCfg.authPassword.empty()) http.setAuth(gCfg.authUser, gCfg.authPassword);
  if (gCfg.authEnabled && !gCfg.authApiKey.empty()) http.setApiKey(gCfg.authApiKey);
  { std::string k = loadApiKeyFile(); if (!k.empty()) http.setApiKey(k); }  // the one set on the settings page wins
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
  std::thread starter([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    std::vector<std::shared_ptr<Channel>> chans;
    {
      std::lock_guard<std::mutex> l(gChMu);
      chans = gChannels;
    }
    for (auto& c : chans) {
      if (gQuit) return;
      std::shared_lock<std::shared_mutex> sw(gSwitchMu);
      ChannelSettings s = c->settings();
      std::string err;
      if ((s.outputEnabled || s.ndi.enabled || s.omt.enabled || s.display.enabled) && !c->apply(s, err)) fprintf(stderr, "channel %d: output not started: %s\n", c->id(), err.c_str());
    }
  });

  signal(SIGTERM, onSignal);
  signal(SIGINT, onSignal);
  std::thread stopper([&] {
    while (!gQuit) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    fprintf(stderr, "stopping\n");
    starter.join();
    http.stop();  // first, so no request can turn an output back on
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
      s.display.enabled = false;
      std::string err;
      c->apply(s, err);  // stops the SDI output (settings on disk keep it enabled)
    }
    postToUi([chans] {
      for (auto& c : chans) c->closeBrowser();
    });
    {
      std::lock_guard<std::mutex> l(gChMu);
      chans.insert(chans.end(), gRetired.begin(), gRetired.end());
    }
    // Chromium wants every browser closed before it shuts down; don't wait for ever on one that hangs.
    auto allClosed = [&] { return std::all_of(chans.begin(), chans.end(), [](auto& c) { return c->browserClosed(); }); };
    for (int i = 0; i < 100 && !allClosed(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (!allClosed()) fprintf(stderr, "a renderer did not close in time\n");
    postToUi([] { CefQuitMessageLoop(); });
  });

  fprintf(stderr, "WebKeyer %s on port %d\n", WEBKEYER_VERSION, gCfg.port);
#ifdef __APPLE__
  wkMacRunLoop();  // CefRunMessageLoop inside the NSApplication
#else
  CefRunMessageLoop();
#endif
  gQuit = true;
  stopper.join();
  {
    std::lock_guard<std::mutex> l(gChMu);
    gChannels.clear();
    gRetired.clear();
  }
  CefShutdown();
  return 0;
}
