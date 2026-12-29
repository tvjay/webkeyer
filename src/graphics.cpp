// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "graphics.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <filesystem>
#include <fstream>
#include <random>
#include <regex>

#include "image_host.h"
#include "page_host.h"
#include "util.h"
#include "zip.h"

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string slug(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.') o += (char)c;
    else if (!o.empty() && o.back() != '-') o += '-';
  }
  while (!o.empty() && (o.back() == '-' || o.back() == '.')) o.pop_back();
  while (!o.empty() && o[0] == '.') o.erase(0, 1);
  if (o.size() > 80) o.resize(80);
  return o.empty() ? "graphic" : o;
}

bool endsWith(const std::string& s, const std::string& suf) {
  return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

std::string urlEncodePath(const std::string& s) {
  std::string o;
  char b[4];
  for (unsigned char c : s) {
    if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
    else {
      snprintf(b, sizeof b, "%%%02X", c);
      o += b;
    }
  }
  return o;
}

// Deletes a temporary folder when it goes out of scope, however that happens.
struct TempDir {
  fs::path path;
  ~TempDir() {
    std::error_code ec;
    if (!path.empty()) fs::remove_all(path, ec);
  }
};

const char kPrev[] = ".prev-";  // ".prev-<package>": the previous copy while a package is being replaced

}  // namespace

std::string Graphic::baseUrl() const {
  return "/graphics/" + urlEncodePath(package) + "/" + (dir.empty() ? "" : urlEncodePath(dir) + "/");
}
std::string Graphic::mainUrl() const {
  return baseUrl() + urlEncodePath(manifest.value("main", "")) + "?rev=" + std::to_string(rev);
}

json Graphic::toJson() const {
  json j;
  j["id"] = id;
  j["package"] = package;
  j["name"] = manifest.value("name", id);
  j["description"] = manifest.value("description", "");
  j["version"] = manifest.value("version", "");
  j["ografId"] = manifest.value("id", "");
  j["main"] = mainUrl();
  j["baseUrl"] = baseUrl();
  j["schema"] = manifest.contains("schema") ? manifest["schema"] : json::object();
  j["stepCount"] = manifest.value("stepCount", 1);
  j["customActions"] = manifest.contains("customActions") ? manifest["customActions"] : json::array();
  j["supportsRealTime"] = manifest.value("supportsRealTime", true);
  j["layer"] = manifest.value("v_layer", 0);
  j["renderRequirements"] = manifest.contains("renderRequirements") ? manifest["renderRequirements"] : json::array();
  std::string thumb;
  if (manifest.contains("thumbnails") && manifest["thumbnails"].is_array() && !manifest["thumbnails"].empty() &&
      manifest["thumbnails"][0].is_object())
    thumb = manifest["thumbnails"][0].value("file", "");
  j["thumbnail"] = thumb.empty() ? "" : baseUrl() + urlEncodePath(thumb) + "?rev=" + std::to_string(rev);
  j["uploadedAt"] = uploadedAt;
  // "ograf" for an uploaded package, "page" for a web page (URL) graphic made by addPage.
  j["kind"] = manifest.value("v_kind", "ograf");
  if (j["kind"] == "page") j["url"] = manifest.value("v_url", "");
  return j;
}

GraphicsStore::GraphicsStore(std::string root) : root_(std::move(root)) {
  std::error_code ec;
  fs::create_directories(root_, ec);
}

std::vector<Graphic> GraphicsStore::scanPackage(const std::string& package, std::string* firstError) const {
  std::vector<Graphic> out;
  fs::path base = fs::path(root_) / package;
  json meta = json::object();
  try {
    if (fs::exists(base / ".webkeyer.json")) meta = json::parse(readFile(base / ".webkeyer.json"));
  } catch (...) {
  }
  std::error_code ec;
  std::vector<fs::path> manifests;
  for (auto it = fs::recursive_directory_iterator(base, fs::directory_options::skip_permission_denied, ec);
       it != fs::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) break;
    if (it.depth() > 4) {
      it.disable_recursion_pending();
      continue;
    }
    if (it->is_regular_file(ec) && endsWith(it->path().filename().string(), ".ograf.json")) manifests.push_back(it->path());
  }
  std::sort(manifests.begin(), manifests.end());
  for (auto& m : manifests) {
    Graphic g;
    g.package = package;
    g.manifestFile = m.filename().string();
    g.dir = fs::relative(m.parent_path(), base).generic_string();
    if (g.dir == ".") g.dir.clear();
    std::string err;
    try {
      g.manifest = json::parse(readFile(m));
      if (!g.manifest.is_object()) err = "manifest is not a JSON object";
      else if (!g.manifest.contains("main") || !g.manifest["main"].is_string()) err = "manifest has no \"main\" module";
      else {
        std::string main = g.manifest["main"].get<std::string>();
        fs::path mp = (m.parent_path() / main).lexically_normal();
        auto rel = mp.lexically_relative(base).generic_string();
        if (rel.empty() || rel.compare(0, 2, "..") == 0) err = "\"main\" points outside the package";
        else if (!fs::is_regular_file(mp)) err = "main module " + main + " is missing";
      }
      g.id = package + "/" + (g.dir.empty() ? "" : g.dir + "/") + g.manifestFile;
      // Fields of the wrong type throw here, so such a graphic is refused instead of breaking every listing.
      if (err.empty()) (void)g.toJson().dump();
    } catch (const std::exception& e) {
      err = std::string("manifest is not usable: ") + e.what();
    }
    if (!err.empty()) {
      if (firstError && firstError->empty()) *firstError = g.manifestFile + ": " + err;
      fprintf(stderr, "graphics: skipping %s/%s: %s\n", package.c_str(), m.filename().c_str(), err.c_str());
      continue;
    }
    g.uploadedAt = meta.value("uploadedAt", (int64_t)0);
    g.rev = meta.value("rev", (int64_t)1);
    out.push_back(std::move(g));
  }
  return out;
}

void GraphicsStore::scan() {
  std::vector<Graphic> all;
  std::error_code ec;
  // Left over from an upload that was cut off (power, crash): put back a package whose replacement never
  // arrived, delete the rest.
  std::vector<std::string> hidden;
  for (auto& e : fs::directory_iterator(root_, ec)) {
    std::string name = e.path().filename().string();
    if (name.rfind(".upload-", 0) == 0 || name.rfind(".old-", 0) == 0 || name.rfind(kPrev, 0) == 0) hidden.push_back(name);
  }
  for (auto& name : hidden) {
    fs::path p = fs::path(root_) / name;
    if (name.rfind(kPrev, 0) == 0) {
      fs::path dest = fs::path(root_) / name.substr(sizeof kPrev - 1);
      if (!fs::exists(dest, ec)) {
        fs::rename(p, dest, ec);
        continue;
      }
    }
    fs::remove_all(p, ec);
  }
  for (auto& e : fs::directory_iterator(root_, ec)) {
    std::string name = e.path().filename().string();
    if (!e.is_directory(ec) || name.empty() || name[0] == '.') continue;
    auto v = scanPackage(name, nullptr);
    all.insert(all.end(), v.begin(), v.end());
  }
  std::lock_guard<std::mutex> l(mu_);
  graphics_ = std::move(all);
}

bool GraphicsStore::upload(const std::string& zip, const std::string& fileName, std::vector<Graphic>& added, std::string& err) {
  std::lock_guard<std::mutex> ul(uploadMu_);
  std::string tmpName;
  if (!makeTemp(tmpName, err)) return false;
  fs::path tmp = fs::path(root_) / tmpName;
  TempDir cleanup{tmp};   // after the final rename there is nothing left there to delete
  auto fail = [&](const std::string& m) {
    err = m;
    return false;
  };
  if (!extractZip(zip, tmp.string(), err)) return fail(err);

  // Name the package after the first manifest's id (so re-uploading the same graphic replaces it).
  std::string firstErr;
  auto found = scanPackage(tmpName, &firstErr);
  if (found.empty())
    return fail(firstErr.empty() ? "no OGraf manifest (*.ograf.json) found in " + fileName : "not a usable OGraf graphic: " + firstErr);
  std::string pkg = slug(found[0].manifest.value("id", found[0].manifest.value("name", fileName)));
  return install(tmpName, pkg, fileName, added, err);
}

// Creates an empty hidden folder <root>/<tmpName> to prepare a package in.
bool GraphicsStore::makeTemp(std::string& tmpName, std::string& err) const {
  std::mt19937_64 rng{std::random_device{}()};
  tmpName = ".upload-" + std::to_string(rng());
  fs::path tmp = fs::path(root_) / tmpName;
  std::error_code ec;
  fs::create_directories(tmp, ec);
  if (ec) return err = "cannot create " + tmp.string() + ": " + ec.message(), false;
  return true;
}

// Moves the prepared folder <root>/<tmpName> into place as package <pkg>, replacing an older copy, and registers
// its graphics. The caller holds uploadMu_.
bool GraphicsStore::install(const std::string& tmpName, const std::string& pkg, const std::string& fileName,
                            std::vector<Graphic>& added, std::string& err) {
  std::error_code ec;
  fs::path tmp = fs::path(root_) / tmpName;
  auto fail = [&](const std::string& m) {
    err = m;
    return false;
  };
  // The renderer keeps every module it has loaded, by URL, until it restarts. A counter would start over when a
  // package is deleted and uploaded again and bring the old code back, so the revision is the upload time.
  int64_t rev = nowMs();
  fs::path dest = fs::path(root_) / pkg;
  {
    std::lock_guard<std::mutex> l(mu_);
    for (auto& g : graphics_)
      if (g.package == pkg) rev = std::max(rev, g.rev + 1);
  }
  json meta = {{"uploadedAt", nowMs()}, {"file", fileName}, {"rev", rev}};
  std::ofstream(tmp / ".webkeyer.json") << meta.dump(2, ' ', false, json::error_handler_t::replace);
  // The old copy is only deleted once the new one is in place.
  fs::path old = fs::path(root_) / (kPrev + pkg);
  fs::remove_all(old, ec);
  bool replaced = fs::exists(dest, ec);
  if (replaced) {
    fs::rename(dest, old, ec);
    if (ec) return fail("cannot replace " + pkg + ": " + ec.message());
  }
  fs::rename(tmp, dest, ec);
  if (ec) {
    std::string why = ec.message();
    if (replaced) fs::rename(old, dest, ec);
    return fail("cannot store " + pkg + ": " + why);
  }
  fs::remove_all(old, ec);

  added = scanPackage(pkg, nullptr);
  std::lock_guard<std::mutex> l(mu_);
  graphics_.erase(std::remove_if(graphics_.begin(), graphics_.end(), [&](const Graphic& g) { return g.package == pkg; }),
                  graphics_.end());
  graphics_.insert(graphics_.end(), added.begin(), added.end());
  return true;
}

// A web page graphic is a generated OGraf package: a manifest whose fields are the page options, plus the shared
// page-host module (an iframe on the layer). Everything downstream (layers, API, outputs) treats it like any graphic.
bool GraphicsStore::addPage(const json& spec, std::vector<Graphic>& added, std::string& err) {
  if (!spec.is_object()) return err = "send a JSON object {name, url}", false;
  auto str = [&](const char* k) {
    std::string s = spec.contains(k) && spec[k].is_string() ? spec[k].get<std::string>() : "";
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
  };
  std::string name = str("name"), url = str("url");
  if (name.empty() || name.size() > 80) return err = "name is required (1-80 characters)", false;
  if (url.size() > 2000 || (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) ||
      std::any_of(url.begin(), url.end(), [](unsigned char c) { return c <= ' ' || c == 127; }))
    return err = "url must be an http:// or https:// address without spaces", false;

  auto num = [&](const char* k, double def, double lo, double hi) {
    double v = spec.contains(k) && spec[k].is_number() ? spec[k].get<double>() : def;
    return std::min(hi, std::max(lo, v));
  };
  std::string transition = str("transition") == "cut" ? "cut" : "fade";
  json props = json::object();
  props["url"] = {{"type", "string"}, {"title", "Page address (URL)"},
                  {"description", "Use {{field}} in the address to fill it from the fields below."}, {"default", url}};
  props["width"] = {{"type", "number"}, {"title", "Page width (px)"}, {"default", num("width", 1920, 1, 7680)}};
  props["height"] = {{"type", "number"}, {"title", "Page height (px)"}, {"default", num("height", 1080, 1, 4320)}};
  props["x"] = {{"type", "number"}, {"title", "Left position (px)"}, {"default", num("x", 0, -7680, 7680)}};
  props["y"] = {{"type", "number"}, {"title", "Top position (px)"}, {"default", num("y", 0, -4320, 4320)}};
  props["scale"] = {{"type", "number"}, {"title", "Scale (%)"}, {"default", num("scale", 100, 1, 1000)}};
  props["transition"] = {{"type", "string"}, {"title", "Transition"}, {"enum", json::array({"fade", "cut"})}, {"default", transition}};
  props["reloadMinutes"] = {{"type", "number"}, {"title", "Reload every (minutes, 0 = never)"}, {"default", num("reloadMinutes", 0, 0, 1440)}};
  if (spec.contains("fields") && spec["fields"].is_object()) {
    static const std::regex ok("^[A-Za-z][A-Za-z0-9_]{0,39}$");
    for (auto& [k, v] : spec["fields"].items()) {
      if (!std::regex_match(k, ok) || props.contains(k)) return err = "field name '" + k + "' is not allowed (letters, digits, _; not a built-in option)", false;
      props[k] = {{"type", "string"}, {"title", k}, {"default", v.is_string() ? v.get<std::string>() : std::string()}};
    }
  }

  std::string pkg = "page-" + slug(name);
  json manifest = {{"$schema", "https://ograf.ebu.io/v1/specification/json-schemas/graphics/schema.json"},
                   {"id", pkg},
                   {"name", name},
                   {"description", "Web page: " + url},
                   {"version", "1.0.0"},
                   {"main", "graphic.mjs"},
                   {"supportsRealTime", true},
                   {"supportsNonRealTime", false},
                   {"stepCount", 1},
                   {"v_kind", "page"},
                   {"v_url", url},
                   {"customActions", json::array({{{"id", "reload"}, {"name", "Reload page"}, {"description", "Load the page again"}}})},
                   {"renderRequirements", json::array({{{"resolution", {{"width", {{"exact", 1920}}}, {"height", {{"exact", 1080}}}}},
                                                       {"accessToPublicInternet", {{"exact", true}}}}})},
                   {"schema", {{"type", "object"}, {"properties", props}}}};

  std::lock_guard<std::mutex> ul(uploadMu_);
  std::string tmpName;
  if (!makeTemp(tmpName, err)) return false;
  fs::path tmp = fs::path(root_) / tmpName;
  TempDir cleanup{tmp};
  std::ofstream(tmp / "graphic.mjs", std::ios::binary) << kPageHostModule;
  std::ofstream(tmp / (pkg + ".ograf.json"), std::ios::binary) << manifest.dump(2, ' ', false, json::error_handler_t::replace);
  return install(tmpName, pkg, name + " (web page)", added, err);
}

bool GraphicsStore::addImage(const std::string& png, const std::string& fileName, std::vector<Graphic>& added, std::string& err) {
  // PNG or JPEG, told apart by the first bytes; the picture's size is read from the header (1920x1080 fills the frame).
  static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  auto u8 = [&](size_t o) { return (uint32_t)(uint8_t)png[o]; };
  uint32_t w = 0, h = 0;
  std::string ext;
  if (png.size() >= 33 && memcmp(png.data(), sig, 8) == 0) {
    ext = "png";
    w = (u8(16) << 24) | (u8(17) << 16) | (u8(18) << 8) | u8(19);
    h = (u8(20) << 24) | (u8(21) << 16) | (u8(22) << 8) | u8(23);
  } else if (png.size() >= 4 && u8(0) == 0xFF && u8(1) == 0xD8 && u8(2) == 0xFF) {
    ext = "jpg";
    // Walk the marker segments to the start-of-frame one (SOF0..SOF15 except DHT, JPG and DAC).
    size_t o = 2;
    while (o + 9 < png.size()) {
      if (u8(o) != 0xFF) { ++o; continue; }
      uint32_t m = u8(o + 1);
      if (m == 0xFF) { ++o; continue; }
      if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { o += 2; continue; }
      uint32_t len = (u8(o + 2) << 8) | u8(o + 3);
      if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
        h = (u8(o + 5) << 8) | u8(o + 6);
        w = (u8(o + 7) << 8) | u8(o + 8);
        break;
      }
      if (len < 2) break;
      o += 2 + len;
    }
  } else {
    return err = fileName + " is not a PNG or JPG image", false;
  }
  if (w == 0 || h == 0 || w > 16384 || h > 16384) return err = fileName + ": the picture size is not usable", false;

  std::string base = fileName;
  size_t slash = base.find_last_of("/\\");
  if (slash != std::string::npos) base = base.substr(slash + 1);
  for (const char* e : {".png", ".jpeg", ".jpg"}) {
    size_t n = strlen(e);
    if (base.size() > n && strcasecmp(base.c_str() + base.size() - n, e) == 0) { base.resize(base.size() - n); break; }
  }
  if (base.size() > 80) base.resize(80);
  if (base.empty()) base = "Image";
  std::string pkg = "image-" + slug(base);
  json manifest = json::parse(kImageManifest);
  manifest["id"] = pkg;
  manifest["name"] = base;
  manifest["description"] = "Image " + fileName + " (" + std::to_string(w) + "x" + std::to_string(h) + ") shown full screen with a fade.";
  manifest["v_kind"] = "image";
  manifest["schema"]["properties"]["image"]["default"] = "image." + ext;

  std::lock_guard<std::mutex> ul(uploadMu_);
  std::string tmpName;
  if (!makeTemp(tmpName, err)) return false;
  fs::path tmp = fs::path(root_) / tmpName;
  TempDir cleanup{tmp};
  std::ofstream(tmp / "graphic.mjs", std::ios::binary) << kImageModule;
  std::ofstream(tmp / ("image." + ext), std::ios::binary).write(png.data(), (std::streamsize)png.size());
  std::ofstream(tmp / (pkg + ".ograf.json"), std::ios::binary) << manifest.dump(2, ' ', false, json::error_handler_t::replace);
  return install(tmpName, pkg, fileName, added, err);
}

bool GraphicsStore::removePackage(const std::string& package, std::string& err) {
  if (package.empty() || package[0] == '.' || package.find('/') != std::string::npos)
    return err = "no such package", false;
  std::lock_guard<std::mutex> ul(uploadMu_);
  fs::path p = fs::path(root_) / package;
  std::error_code ec;
  if (!fs::is_directory(p)) return err = "no such package", false;
  fs::remove_all(p, ec);
  if (ec) return err = ec.message(), false;
  std::lock_guard<std::mutex> l(mu_);
  graphics_.erase(std::remove_if(graphics_.begin(), graphics_.end(), [&](const Graphic& g) { return g.package == package; }),
                  graphics_.end());
  return true;
}

bool GraphicsStore::find(const std::string& id, Graphic& out) const {
  std::lock_guard<std::mutex> l(mu_);
  for (auto& g : graphics_)
    if (g.id == id) return out = g, true;
  return false;
}

json GraphicsStore::list() const {
  std::lock_guard<std::mutex> l(mu_);
  json a = json::array();
  for (auto& g : graphics_) a.push_back(g.toJson());
  return a;
}

std::string GraphicsStore::resolveFile(const std::string& tail) const {
  if (tail.empty() || tail[0] == '.' || tail[0] == '/') return "";
  fs::path p = (fs::path(root_) / tail).lexically_normal();
  auto rel = p.lexically_relative(fs::path(root_).lexically_normal()).generic_string();
  if (rel.empty() || rel.compare(0, 2, "..") == 0 || rel[0] == '.') return "";
  // No hidden files (package metadata, upload temp folders).
  if (rel.find("/.") != std::string::npos) return "";
  return p.string();
}
