// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// Small dependency-free HTTP/1.1 server (POSIX sockets) for WebKeyer: exact and prefix routes,
// request bodies (uploads), static files with Range, optional Basic auth.
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

struct HttpRequest {
  std::string method, path, body;
  std::map<std::string, std::string> query;
  std::map<std::string, std::string> headers;  // lower-case names
  std::string tail;                             // for prefix routes: the path after the prefix
  std::string header(const std::string& lcName) const {
    auto it = headers.find(lcName);
    return it == headers.end() ? std::string() : it->second;
  }
};

// An open WebSocket, server side. Only sends; what the browser sends is read and ignored.
class WsConn {
 public:
  explicit WsConn(int fd) : fd_(fd) {}
  bool send(bool text, const std::string& data);
  bool alive();   // false once the browser has closed it
 private:
  int fd_;
};

struct HttpResponse {
  int status = 200;
  std::string contentType = "application/json";
  std::string body;
  std::string headers;      // extra response headers, each ending in "\r\n"
  std::string file;         // when set, the server streams this file (Range supported) instead of body
  bool cache = false;       // allow caching (static files)
  std::function<void(WsConn&)> ws;   // when set (and the request asks for one), the connection becomes a WebSocket
  static HttpResponse json(const std::string& j, int status = 200) {
    HttpResponse r;
    r.status = status;
    r.body = j;
    return r;
  }
  static HttpResponse error(int status, const std::string& msg);
};

class HttpServer {
 public:
  using Handler = std::function<HttpResponse(const HttpRequest&)>;
  ~HttpServer() { stop(); }

  void route(const std::string& method, const std::string& path, Handler h) { routes_[method + " " + path] = std::move(h); }
  // Prefix route: "/graphics/" matches "/graphics/a/b.js" with req.tail = "a/b.js". Longest prefix wins.
  void prefix(const std::string& method, const std::string& pre, Handler h) { prefixes_.push_back({method, pre, std::move(h)}); }
  void setAuth(const std::string& user, const std::string& password) { authUser_ = user, authPass_ = password; }
  // An API key is accepted as "Authorization: Bearer <key>" or "X-API-Key: <key>", for scripts and tools.
  // Changeable while running (the settings page does it). A browser can keep it in the "wk_key" cookie.
  void setApiKey(const std::string& key) { std::lock_guard<std::mutex> l(keyMu_); apiKey_ = key; }
  std::string apiKey() const { std::lock_guard<std::mutex> l(keyMu_); return apiKey_; }
  void setMaxBody(size_t n) { maxBody_ = n; }

  bool listenTcp(const std::string& bind, int port);  // false if it can't be bound
  void stop();

  static std::string mimeType(const std::string& path);
  static std::string urlDecode(const std::string& s);

 private:
  void acceptLoop(int fd);
  void serve(int fd, const std::string& peer);
  HttpResponse dispatch(HttpRequest& r);
  HttpResponse safeDispatch(HttpRequest& r);  // a handler that throws answers 500 instead of ending the program
  struct Prefix {
    std::string method, pre;
    Handler h;
  };
  std::map<std::string, Handler> routes_;
  std::vector<Prefix> prefixes_;
  std::string authUser_, authPass_, apiKey_;
  mutable std::mutex keyMu_;
  size_t maxBody_ = 1 << 20;
  std::vector<int> listenFds_;
  std::vector<std::thread> acceptThreads_;
  std::atomic<bool> running_{false};
  std::atomic<int> active_{0};
  std::mutex connMu_;
  std::set<int> conns_;  // open connections, so stop() can wake the idle ones
  std::atomic<size_t> bodyBytes_{0};   // big request bodies held in memory right now, all together at most maxBody_
  static constexpr int kMaxConnections = 64;
};
