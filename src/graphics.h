// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// OGraf graphics library: uploaded .zip packages unpacked under <stateDir>/graphics/<package>/.
// A package may hold several graphics (one per *.ograf.json manifest).
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

struct Graphic {
  std::string id;        // "<package>/<path of the manifest in the package>"
  std::string package;   // folder under graphics/
  std::string dir;       // folder of the manifest inside the package ("" = package root)
  std::string manifestFile;
  nlohmann::ordered_json manifest;
  int64_t uploadedAt = 0;  // ms since epoch
  int64_t rev = 0;         // different for every upload (even after a delete), used to defeat module caching
  std::string baseUrl() const;  // "/graphics/<package>/<dir>/"
  std::string mainUrl() const;
  nlohmann::ordered_json toJson() const;
};

class GraphicsStore {
 public:
  explicit GraphicsStore(std::string root);
  void scan();
  // Unpacks and registers a package; replaces a package with the same name. Returns the graphics added.
  bool upload(const std::string& zip, const std::string& fileName, std::vector<Graphic>& added, std::string& err);
  // Creates (or replaces) a web page graphic: an OGraf package generated around a URL. spec: {name, url, ...options}.
  bool addPage(const nlohmann::ordered_json& spec, std::vector<Graphic>& added, std::string& err);
  // Turns an uploaded PNG into a graphic: an OGraf package generated around the picture (shown full frame, with a
  // fade). fileName is the name of the uploaded file; the same name replaces the earlier image.
  bool addImage(const std::string& png, const std::string& fileName, std::vector<Graphic>& added, std::string& err);
  bool removePackage(const std::string& package, std::string& err);
  bool find(const std::string& id, Graphic& out) const;
  nlohmann::ordered_json list() const;
  // Resolves a URL tail "<package>/<path>" to a file on disk, or "" when outside the library.
  std::string resolveFile(const std::string& tail) const;

 private:
  bool makeTemp(std::string& tmpName, std::string& err) const;
  bool install(const std::string& tmpName, const std::string& pkg, const std::string& fileName, std::vector<Graphic>& added, std::string& err);
  std::vector<Graphic> scanPackage(const std::string& package, std::string* firstError) const;
  std::string root_;
  std::mutex uploadMu_;  // one upload or removal at a time
  mutable std::mutex mu_;
  std::vector<Graphic> graphics_;
};
