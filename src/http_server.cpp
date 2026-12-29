// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "http_server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // macOS: SIGPIPE is ignored for the whole process (see listenTcp)
#endif
#ifndef MSG_MORE
#define MSG_MORE 0
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif

namespace {

bool sendAll(int fd, const char* p, size_t n) {
  size_t off = 0;
  while (off < n) {
    ssize_t k = send(fd, p + off, n - off, MSG_NOSIGNAL);
    if (k <= 0) return false;
    off += (size_t)k;
  }
  return true;
}
bool sendAll(int fd, const std::string& s) { return sendAll(fd, s.data(), s.size()); }

const char* reason(int status) {
  switch (status) {
    case 200: return "OK";
    case 206: return "Partial Content";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 416: return "Range Not Satisfiable";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return "Error";
  }
}

void parseQuery(const std::string& q, std::map<std::string, std::string>& out) {
  size_t pos = 0;
  while (pos < q.size()) {
    size_t amp = q.find('&', pos);
    if (amp == std::string::npos) amp = q.size();
    std::string kv = q.substr(pos, amp - pos);
    size_t eq = kv.find('=');
    if (eq == std::string::npos) out[HttpServer::urlDecode(kv)] = "";
    else out[HttpServer::urlDecode(kv.substr(0, eq))] = HttpServer::urlDecode(kv.substr(eq + 1));
    pos = amp + 1;
  }
}

std::string lower(std::string s) {
  for (auto& c : s) c = (char)tolower((unsigned char)c);
  return s;
}
std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t\r");
  return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

std::string base64Decode(const std::string& in) {
  static const std::string tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  int val = 0, bits = -8;
  for (char c : in) {
    size_t p = tbl.find(c);
    if (p == std::string::npos) break;
    val = (val << 6) + (int)p;
    bits += 6;
    if (bits >= 0) {
      out += (char)((val >> bits) & 0xFF);
      bits -= 8;
    }
  }
  return out;
}

std::string base64Encode(const uint8_t* p, size_t n) {
  static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string o;
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
    o += tbl[v >> 18], o += tbl[v >> 12 & 63];
    o += i + 1 < n ? tbl[v >> 6 & 63] : '=';
    o += i + 2 < n ? tbl[v & 63] : '=';
  }
  return o;
}

// SHA-1, which the WebSocket handshake (RFC 6455) asks for; not used for anything secret.
std::string sha1Base64(std::string m) {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  const uint64_t bits = (uint64_t)m.size() * 8;
  m += (char)0x80;
  while (m.size() % 64 != 56) m += '\0';
  for (int i = 7; i >= 0; --i) m += (char)(bits >> (8 * i));
  auto rol = [](uint32_t v, int n) { return v << n | v >> (32 - n); };
  for (size_t o = 0; o < m.size(); o += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      const uint8_t* p = (const uint8_t*)&m[o + (size_t)i * 4];
      w[i] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      const uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 ? b ^ c ^ d : i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
      const uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
      const uint32_t t = rol(a, 5) + f + e + k + w[i];
      e = d, d = c, c = rol(b, 30), b = a, a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
  }
  uint8_t out[20];
  for (int i = 0; i < 20; ++i) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
  return base64Encode(out, 20);
}

bool constEq(const std::string& a, const std::string& b) {
  unsigned char d = a.size() != b.size();
  for (size_t i = 0; i < std::max(a.size(), b.size()); ++i)
    d |= (unsigned char)((i < a.size() ? a[i] : 0) ^ (i < b.size() ? b[i] : 0));
  return d == 0;
}

// A big request body's share of the memory all of them may use together; given back when the request is done.
struct BodyShare {
  std::atomic<size_t>& used;
  size_t n = 0;
  bool take(size_t want, size_t limit) {
    if (used.fetch_add(want) + want > limit) {
      used -= want;
      return false;
    }
    n = want;
    return true;
  }
  ~BodyShare() { used -= n; }
};

// The value of one cookie from a "Cookie:" header, or "".
std::string cookieValue(const std::string& header, const std::string& name) {
  size_t pos = 0;
  while (pos < header.size()) {
    size_t end = header.find(';', pos);
    if (end == std::string::npos) end = header.size();
    std::string kv = trim(header.substr(pos, end - pos));
    if (kv.compare(0, name.size() + 1, name + "=") == 0) return HttpServer::urlDecode(kv.substr(name.size() + 1));
    pos = end + 1;
  }
  return "";
}

// Shown to a browser that has no valid key: it keeps the key in a cookie and tries again.
const char* kSignInPage =
    "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>WebKeyer sign in</title><style>"
    "body{margin:0;min-height:100vh;display:grid;place-items:center;background:#0f1115;color:#e6e8ec;font:14px system-ui,\"Segoe UI\",sans-serif}"
    "form{background:#171a21;border:1px solid #2a2f3a;border-radius:8px;padding:22px;width:min(360px,90vw)}"
    "h1{font-size:17px;margin:0 0 6px}p{color:#8b93a3;margin:0 0 14px;font-size:13px}"
    "input{width:100%;box-sizing:border-box;background:#1e222b;border:1px solid #2a2f3a;border-radius:6px;padding:8px;color:inherit;font:inherit}"
    "button{margin-top:12px;background:#3e63dd;border:1px solid #3e63dd;border-radius:6px;color:#fff;padding:7px 16px;font:inherit;cursor:pointer}"
    "</style></head><body><form id=\"f\"><h1>WebKeyer</h1><p>Enter the API key to open this page.</p>"
    "<input id=\"k\" type=\"password\" autocomplete=\"off\" autofocus placeholder=\"API key\"><button>Sign in</button></form>"
    "<script>document.getElementById('f').onsubmit=function(e){e.preventDefault();"
    "document.cookie='wk_key='+encodeURIComponent(document.getElementById('k').value.trim())+'; path=/; SameSite=Strict; max-age=31536000';"
    "location.reload();};</script></body></html>";

// "Date: ...\r\n" (graphics read the time of day from it).
std::string dateHeader() {
  time_t t = time(nullptr);
  tm g{};
  gmtime_r(&t, &g);
  char b[64];
  strftime(b, sizeof b, "Date: %a, %d %b %Y %H:%M:%S GMT\r\n", &g);
  return b;
}

std::string jsonEscape(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') o += '\\', o += (char)c;
    else if (c < 0x20) {
      char b[8];
      snprintf(b, sizeof b, "\\u%04x", c);
      o += b;
    } else o += (char)c;
  }
  return o;
}

}  // namespace

bool WsConn::send(bool text, const std::string& data) {
  uint8_t h[10] = {(uint8_t)(0x80 | (text ? 1 : 2))};
  size_t n = 2;
  if (data.size() < 126) h[1] = (uint8_t)data.size();
  else if (data.size() < 65536) h[1] = 126, h[2] = (uint8_t)(data.size() >> 8), h[3] = (uint8_t)data.size(), n = 4;
  else {
    h[1] = 127, n = 10;
    for (int i = 0; i < 8; ++i) h[2 + i] = (uint8_t)((uint64_t)data.size() >> (56 - 8 * i));
  }
  if (::send(fd_, h, n, MSG_NOSIGNAL | MSG_MORE) != (ssize_t)n) return false;
  return sendAll(fd_, data);
}

bool WsConn::alive() {
  char b[4096];
  for (;;) {
    ssize_t n = recv(fd_, b, sizeof b, MSG_DONTWAIT);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    if (n == 0 || (b[0] & 0x0f) == 8) return false;
  }
}

HttpResponse HttpResponse::error(int status, const std::string& msg) {
  return json("{\"error\":\"" + jsonEscape(msg) + "\"}", status);
}

std::string HttpServer::urlDecode(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
      o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16);
      i += 2;
    } else if (s[i] == '+') o += ' ';
    else o += s[i];
  }
  return o;
}

std::string HttpServer::mimeType(const std::string& path) {
  static const std::map<std::string, std::string> m = {
      {"html", "text/html; charset=utf-8"}, {"htm", "text/html; charset=utf-8"}, {"js", "text/javascript; charset=utf-8"},
      {"mjs", "text/javascript; charset=utf-8"}, {"css", "text/css; charset=utf-8"}, {"json", "application/json"},
      {"svg", "image/svg+xml"}, {"png", "image/png"}, {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"},
      {"gif", "image/gif"}, {"webp", "image/webp"}, {"avif", "image/avif"}, {"ico", "image/x-icon"},
      {"woff", "font/woff"}, {"woff2", "font/woff2"}, {"ttf", "font/ttf"}, {"otf", "font/otf"},
      {"mp4", "video/mp4"}, {"webm", "video/webm"}, {"mov", "video/quicktime"}, {"mp3", "audio/mpeg"},
      {"wav", "audio/wav"}, {"ogg", "audio/ogg"}, {"opus", "audio/ogg"}, {"flac", "audio/flac"}, {"m4a", "audio/mp4"},
      {"aac", "audio/aac"}, {"txt", "text/plain; charset=utf-8"}, {"wasm", "application/wasm"},
      {"lottie", "application/json"}};
  size_t dot = path.rfind('.');
  if (dot == std::string::npos) return "application/octet-stream";
  auto it = m.find(lower(path.substr(dot + 1)));
  return it == m.end() ? "application/octet-stream" : it->second;
}

bool HttpServer::listenTcp(const std::string& bindAddr, int port) {
  signal(SIGPIPE, SIG_IGN);
  int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons((uint16_t)port);
  if (inet_pton(AF_INET, bindAddr.empty() ? "0.0.0.0" : bindAddr.c_str(), &a.sin_addr) != 1) {
    fprintf(stderr, "bad bind address %s\n", bindAddr.c_str());
    close(fd);
    return false;
  }
  if (bind(fd, (sockaddr*)&a, sizeof a) < 0 || listen(fd, 64) < 0) {
    fprintf(stderr, "cannot listen on %s:%d: %s\n", bindAddr.c_str(), port, strerror(errno));
    close(fd);
    return false;
  }
  running_ = true;
  listenFds_.push_back(fd);
  acceptThreads_.emplace_back([this, fd] { acceptLoop(fd); });
  return true;
}

void HttpServer::acceptLoop(int lfd) {
  while (running_) {
    pollfd p{lfd, POLLIN, 0};
    if (poll(&p, 1, 200) <= 0) continue;
    sockaddr_storage ss{};
    socklen_t sl = sizeof ss;
    int fd = accept(lfd, (sockaddr*)&ss, &sl);
    if (fd < 0) continue;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef __APPLE__
    { int on = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on); }
#endif
    std::string peer = "local";
    if (ss.ss_family == AF_INET) {
      char b[INET_ADDRSTRLEN];
      inet_ntop(AF_INET, &((sockaddr_in*)&ss)->sin_addr, b, sizeof b);
      peer = b;
    }
    if (active_ >= kMaxConnections) {   // overloaded: refuse instead of piling up threads
      static const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      send(fd, busy, sizeof busy - 1, MSG_NOSIGNAL);
      close(fd);
      continue;
    }
    ++active_;
    {
      std::lock_guard<std::mutex> l(connMu_);
      conns_.insert(fd);
    }
    std::thread([this, fd, peer] {
      try {
        serve(fd, peer);
      } catch (const std::exception& e) {
        fprintf(stderr, "http: connection dropped: %s\n", e.what());
      }
      {
        std::lock_guard<std::mutex> l(connMu_);
        conns_.erase(fd);
      }
      close(fd);
      --active_;
    }).detach();
  }
}

void HttpServer::stop() {
  if (!running_.exchange(false)) return;
  for (auto& t : acceptThreads_)
    if (t.joinable()) t.join();
  for (int fd : listenFds_) close(fd);
  listenFds_.clear();
  {
    // Idle keep-alive connections stop waiting for a next request; answers being sent still go out.
    std::lock_guard<std::mutex> l(connMu_);
    for (int fd : conns_) shutdown(fd, SHUT_RD);
  }
  for (int i = 0; i < 30 && active_ > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

HttpResponse HttpServer::safeDispatch(HttpRequest& r) {
  try {
    return dispatch(r);
  } catch (const std::exception& e) {
    fprintf(stderr, "http: %s %s: %s\n", r.method.c_str(), r.path.c_str(), e.what());
    return HttpResponse::error(500, "internal error");
  }
}

HttpResponse HttpServer::dispatch(HttpRequest& r) {
  // HEAD is answered like GET without the body, for pages and files only: some /api/ GETs are commands.
  const std::string method = r.method == "HEAD" && r.path.compare(0, 5, "/api/") != 0 ? "GET" : r.method;
  auto it = routes_.find(method + " " + r.path);
  if (it != routes_.end()) return it->second(r);
  const Prefix* best = nullptr;
  bool pathKnown = false;
  for (auto& p : prefixes_) {
    if (r.path.compare(0, p.pre.size(), p.pre) != 0) continue;
    pathKnown = true;
    if (p.method != method) continue;
    if (!best || p.pre.size() > best->pre.size()) best = &p;
  }
  if (best) {
    r.tail = r.path.substr(best->pre.size());
    return best->h(r);
  }
  for (auto& kv : routes_)
    if (kv.first.substr(kv.first.find(' ') + 1) == r.path) pathKnown = true;
  return pathKnown ? HttpResponse::error(405, "method not allowed") : HttpResponse::error(404, "not found");
}

void HttpServer::serve(int fd, const std::string& peer) {
  timeval tv{15, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);  // a client that stops reading must not hold the thread

  std::string buf;
  char tmp[65536];
  using Clock = std::chrono::steady_clock;
  for (int keep = 0; keep < 100 && running_; ++keep) {
    BodyShare share{bodyBytes_};
    size_t hdrEnd;
    // The socket timeout starts again with every byte, so a whole request gets a time limit as well.
    bool begun = !buf.empty();
    auto t0 = Clock::now();
    while ((hdrEnd = buf.find("\r\n\r\n")) == std::string::npos) {
      if (buf.size() > 32768) return;
      ssize_t n = recv(fd, tmp, sizeof tmp, 0);
      if (n <= 0) return;
      if (!begun) begun = true, t0 = Clock::now();
      if (Clock::now() - t0 > std::chrono::seconds(20)) return;
      buf.append(tmp, (size_t)n);
    }
    HttpRequest r;
    std::string head = buf.substr(0, hdrEnd);
    buf.erase(0, hdrEnd + 4);
    size_t eol = head.find("\r\n");
    std::string line = head.substr(0, eol);
    size_t s1 = line.find(' '), s2 = line.find(' ', s1 + 1);
    if (s1 == std::string::npos || s2 == std::string::npos) return;
    r.method = line.substr(0, s1);
    std::string target = line.substr(s1 + 1, s2 - s1 - 1);
    bool http10 = line.compare(s2 + 1, std::string::npos, "HTTP/1.0") == 0;
    size_t qm = target.find('?');
    r.path = urlDecode(target.substr(0, qm));
    if (qm != std::string::npos) parseQuery(target.substr(qm + 1), r.query);
    size_t pos = eol == std::string::npos ? head.size() : eol + 2;
    while (pos < head.size()) {
      size_t e = head.find("\r\n", pos);
      if (e == std::string::npos) e = head.size();
      std::string h = head.substr(pos, e - pos);
      size_t c = h.find(':');
      if (c != std::string::npos) r.headers[lower(trim(h.substr(0, c)))] = trim(h.substr(c + 1));
      pos = e + 2;
    }
    bool keepAlive = !http10 && lower(r.header("connection")) != "close";

    HttpResponse res;
    size_t clen = r.header("content-length").empty() ? 0 : strtoull(r.header("content-length").c_str(), nullptr, 10);
    // Sign-in is checked before the body is read, so a stranger can't make the server hold a big upload.
    // Local requests (the renderer loading its page and graphics) need no sign-in.
    bool allowed = true;
    const std::string apiKey = this->apiKey();
    bool needAuth = !authUser_.empty() || !apiKey.empty();
    if (peer != "127.0.0.1" && needAuth) {
      std::string a = r.header("authorization");
      allowed = false;
      if (!apiKey.empty()) {
        std::string key = r.header("x-api-key");
        if (key.empty() && a.compare(0, 7, "Bearer ") == 0) key = trim(a.substr(7));
        if (key.empty()) key = cookieValue(r.header("cookie"), "wk_key");  // a browser that signed in
        allowed = !key.empty() && constEq(key, apiKey);
      }
      if (!allowed && !authUser_.empty()) {
        std::string cred = a.compare(0, 6, "Basic ") == 0 ? base64Decode(a.substr(6)) : std::string();
        allowed = constEq(cred, authUser_ + ":" + authPass_);
      }
    }
    if (!allowed) {
      res = HttpResponse::error(401, apiKey.empty() ? "sign in required" : "sign in or API key required");
      if (!authUser_.empty()) {
        res.headers = "WWW-Authenticate: Basic realm=\"WebKeyer\"\r\n";
      } else if (r.method == "GET" && r.header("accept").find("text/html") != std::string::npos) {
        res.contentType = "text/html; charset=utf-8";  // a browser asking for a page: let the person type the key
        res.body = kSignInPage;
      } else {
        res.headers = "WWW-Authenticate: Bearer realm=\"WebKeyer\"\r\n";
      }
    }
    bool bodyOk = true;
    if (clen > (allowed ? maxBody_ : std::min<size_t>(maxBody_, 65536))) {
      if (allowed) res = HttpResponse::error(413, "upload too large (limit " + std::to_string(maxBody_ >> 20) + " MB)");
      keepAlive = false;
      bodyOk = false;
    } else if (clen > (1 << 20) && !share.take(clen, maxBody_)) {
      res = HttpResponse::error(503, "another big upload is running; try again when it is done");
      keepAlive = false;
      bodyOk = false;
    } else {
      buf.reserve(clen);
      // 30 s, plus the time the body takes at 100 kB/s.
      const auto limit = Clock::now() + std::chrono::seconds(30 + clen / 100000);
      while (buf.size() < clen) {
        ssize_t n = recv(fd, tmp, sizeof tmp, 0);
        if (n <= 0 || Clock::now() > limit) return;
        buf.append(tmp, (size_t)n);
      }
      if (buf.size() == clen) r.body = std::move(buf), buf.clear();   // the usual case: no copy of a big upload
      else {
        r.body = buf.substr(0, clen);
        buf.erase(0, clen);
      }
    }

    if (bodyOk && allowed) res = safeDispatch(r);

    if (res.ws) {
      // Browsers let any site open a WebSocket to any server, so only pages from this server may.
      std::string origin = r.header("origin");
      size_t sep = origin.find("://");
      if (sep != std::string::npos) origin.erase(0, sep + 3);
      const std::string key = r.header("sec-websocket-key");
      if (lower(r.header("upgrade")) != "websocket" || key.empty()) res = HttpResponse::error(400, "open this address as a WebSocket");
      else if (!origin.empty() && lower(origin) != lower(r.header("host"))) res = HttpResponse::error(403, "wrong origin");
      else {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        if (!sendAll(fd, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                             sha1Base64(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11") + "\r\n\r\n"))
          return;
        WsConn c(fd);
        res.ws(c);
        return;
      }
    }

    std::string conn = keepAlive ? "keep-alive" : "close";
    std::string cache = dateHeader() + (res.cache ? "Cache-Control: no-cache\r\n" : "Cache-Control: no-store\r\n");
    if (!res.file.empty()) {
      int ffd = open(res.file.c_str(), O_RDONLY | O_CLOEXEC);
      struct stat st{};
      if (ffd < 0 || fstat(ffd, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (ffd >= 0) close(ffd);
        res = HttpResponse::error(404, "not found");
      } else {
        off_t size = st.st_size, from = 0, to = size - 1;
        int status = 200;
        std::string range = r.header("range");
        if (range.compare(0, 6, "bytes=") == 0 && range.find(',') == std::string::npos) {
          std::string spec = range.substr(6);
          size_t dash = spec.find('-');
          if (dash != std::string::npos) {
            std::string a = spec.substr(0, dash), b = spec.substr(dash + 1);
            if (a.empty() && !b.empty()) from = std::max<off_t>(0, size - (off_t)strtoll(b.c_str(), nullptr, 10));
            else {
              from = (off_t)strtoll(a.c_str(), nullptr, 10);
              if (!b.empty()) to = std::min<off_t>(size - 1, (off_t)strtoll(b.c_str(), nullptr, 10));
            }
            status = 206;
          }
        }
        if (status == 206 && (from > to || from >= size)) {
          close(ffd);
          std::string h = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */" + std::to_string(size) +
                          "\r\nContent-Length: 0\r\nConnection: " + conn + "\r\n\r\n";
          if (!sendAll(fd, h) || !keepAlive) return;
          continue;
        }
        off_t len = size ? to - from + 1 : 0;
        std::string h = "HTTP/1.1 " + std::to_string(status) + " " + reason(status) + "\r\nContent-Type: " +
                        (res.contentType.empty() || res.contentType == "application/json" ? mimeType(res.file) : res.contentType) +
                        "\r\nContent-Length: " + std::to_string(len) + "\r\nAccept-Ranges: bytes\r\n" + cache +
                        "Connection: " + conn + "\r\n" + res.headers;
        if (status == 206)
          h += "Content-Range: bytes " + std::to_string(from) + "-" + std::to_string(to) + "/" + std::to_string(size) + "\r\n";
        h += "\r\n";
        bool ok = sendAll(fd, h);
        if (r.method != "HEAD") {
          lseek(ffd, from, SEEK_SET);
          while (ok && len > 0) {
            ssize_t n = read(ffd, tmp, (size_t)std::min<off_t>(len, (off_t)sizeof tmp));
            if (n <= 0) break;
            ok = sendAll(fd, tmp, (size_t)n);
            len -= n;
          }
        }
        close(ffd);
        if (!ok || !keepAlive) return;
        continue;
      }
    }
    std::string h = "HTTP/1.1 " + std::to_string(res.status) + " " + reason(res.status) + "\r\nContent-Type: " +
                    res.contentType + "\r\nContent-Length: " + std::to_string(res.body.size()) + "\r\n" + cache +
                    "Connection: " + conn + "\r\n" + res.headers + "\r\n";
    if (!sendAll(fd, h) || (r.method != "HEAD" && !sendAll(fd, res.body)) || !keepAlive) return;
  }
}
