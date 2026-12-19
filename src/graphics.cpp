// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "graphics.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>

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
    g.rev = meta.value("rev", 1);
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
  std::mt19937_64 rng{std::random_device{}()};
  std::string tmpName = ".upload-" + std::to_string(rng());
  fs::path tmp = fs::path(root_) / tmpName;
  std::error_code ec;
  fs::create_directories(tmp, ec);
  if (ec) return err = "cannot create " + tmp.string() + ": " + ec.message(), false;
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

  int rev = 1;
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
