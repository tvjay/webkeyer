// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "web_stream.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "util.h"

extern char** environ;
using json = nlohmann::ordered_json;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::chrono::seconds kLinger{60};   // the encoder keeps running this long after the last viewer left (a reloaded page finds it running)
constexpr size_t kMaxQueued = 240;            // about two seconds of video and audio pieces

struct Encoder {
  const char* name;
  std::vector<std::string> args;
};
const std::vector<Encoder>& encoders() {
  static const std::vector<Encoder> e = {
#ifdef __APPLE__
      {"VideoToolbox", {"-c:v", "h264_videotoolbox", "-allow_sw", "1", "-realtime", "1", "-prio_speed", "1", "-b:v", "20M"}},
#else
      {"GPU (h264_nvenc)", {"-c:v", "h264_nvenc", "-preset", "p3", "-tune", "ull", "-rc", "vbr", "-cq", "20", "-b:v", "0", "-maxrate", "40M",
                            "-bufsize", "8M", "-delay", "0", "-zerolatency", "1"}},
#endif
      {"CPU (libx264)", {"-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-crf", "20", "-maxrate", "40M", "-bufsize", "8M"}},
  };
  return e;
}

// Premultiplied BGRA -> NV12 of twice the height, BT.709 limited range: color above, alpha below.
// In 16-bit steps and row by row, which the compiler turns into vector code; the CPU's best version is picked at
// run time.
#if defined(__x86_64__)
#define WK_VECTOR __attribute__((target_clones("avx2", "default"), optimize("O3")))
#else
#define WK_VECTOR
#endif

WK_VECTOR void lumaRow(const uint8_t* __restrict p, int w, uint8_t* __restrict yc, uint8_t* __restrict ya) {
  for (int x = 0; x < w; ++x) {
    const uint32_t v = ((const uint32_t*)p)[x];
    const uint32_t b = v & 255, g = v >> 8 & 255, r = v >> 16 & 255, a = v >> 24;
    yc[x] = (uint8_t)((11966 * r + 40254 * g + 4064 * b + (16 << 16) + 32768) >> 16);
    ya[x] = (uint8_t)((56284 * a + (16 << 16) + 32768) >> 16);
  }
}

WK_VECTOR void chromaRow(const uint8_t* __restrict p, const uint8_t* __restrict q, int w, uint8_t* __restrict d) {
  const uint64_t* pp = (const uint64_t*)p;   // two pixels each
  const uint64_t* qq = (const uint64_t*)q;
  uint16_t* out = (uint16_t*)d;
  for (int x = 0; x < w / 2; ++x) {
    const uint32_t p0 = (uint32_t)pp[x], p1 = (uint32_t)(pp[x] >> 32), q0 = (uint32_t)qq[x], q1 = (uint32_t)(qq[x] >> 32);
    const int b = (int)((p0 & 255) + (p1 & 255) + (q0 & 255) + (q1 & 255));
    const int g = (int)((p0 >> 8 & 255) + (p1 >> 8 & 255) + (q0 >> 8 & 255) + (q1 >> 8 & 255));
    const int r = (int)((p0 >> 16 & 255) + (p1 >> 16 & 255) + (q0 >> 16 & 255) + (q1 >> 16 & 255));
    const int u = (-6596 * r - 22189 * g + 28784 * b + (128 << 18) + (1 << 17)) >> 18;
    const int v = (28784 * r - 26145 * g - 2639 * b + (128 << 18) + (1 << 17)) >> 18;
    out[x] = (uint16_t)(u | v << 8);
  }
}

void toStacked(const uint8_t* bgra, int w, int h, uint8_t* out) {
  const size_t px = (size_t)w * h, row = (size_t)w * 4;
  for (int y = 0; y < h; ++y) {
    lumaRow(bgra + (size_t)y * row, w, out + (size_t)y * w, out + px + (size_t)y * w);
    if (y & 1) chromaRow(bgra + (size_t)(y - 1) * row, bgra + (size_t)y * row, w, out + px * 2 + (size_t)(y / 2) * w);
  }
  memset(out + px * 2 + px / 2, 128, px / 2);
}

uint32_t be32(const char* p) {
  const uint8_t* u = (const uint8_t*)p;
  return (uint32_t)u[0] << 24 | (uint32_t)u[1] << 16 | (uint32_t)u[2] << 8 | u[3];
}

// Does this media data (length-prefixed H.264 units after the 8-byte box header) hold a key frame?
bool hasKeyFrame(const std::string& mdat) {
  for (size_t p = 8; p + 5 <= mdat.size();) {
    if ((mdat[p + 4] & 0x1f) == 5) return true;
    p += 4 + (size_t)be32(&mdat[p]);
  }
  return false;
}

// ---- H.264 sequence header (SPS) ----
// NVIDIA's encoder does not say that pictures come in display order, and a decoder that isn't told holds back as
// many as could be reordered: 16, a quarter of a second. withNoReorder() adds that note (bitstream_restriction).

struct Bits {
  std::string d;
  size_t pos = 0;
  int get() {
    const int b = pos / 8 < d.size() ? (uint8_t)d[pos / 8] >> (7 - pos % 8) & 1 : 0;
    ++pos;
    return b;
  }
  uint32_t get(int n) {
    uint32_t v = 0;
    while (n--) v = v << 1 | (uint32_t)get();
    return v;
  }
  uint32_t ue() {
    int z = 0;
    while (z < 32 && pos < d.size() * 8 && !get()) ++z;
    return z >= 32 ? 0 : (1u << z) - 1 + get(z);
  }
  void put(int b) {
    if (pos % 8 == 0) d += '\0';
    if (b) d.back() = (char)(d.back() | 0x80 >> pos % 8);
    ++pos;
  }
  void putUe(uint32_t v) {
    int n = 0;
    while ((v + 1) >> (n + 1)) ++n;
    for (int i = 0; i < n; ++i) put(0);
    for (int i = n; i >= 0; --i) put((int)((v + 1) >> i & 1));
  }
};

// The SPS (with its unit header byte) with the note added, or as it was when it has one or is of an unknown kind.
std::string withNoReorder(const std::string& sps) {
  Bits b;
  for (size_t i = 0; i < sps.size(); ++i)   // without the emulation prevention bytes
    if (!(i >= 2 && sps[i] == 3 && !sps[i - 1] && !sps[i - 2])) b.d += sps[i];
  b.get(8);
  const uint32_t profile = b.get(8);
  b.get(16);
  b.ue();
  if (profile == 100) {
    if (b.ue() == 3) return sps;
    b.ue(), b.ue(), b.get();
    if (b.get()) return sps;   // scaling lists
  } else if (profile != 66 && profile != 77) return sps;
  b.ue();
  const uint32_t poc = b.ue();
  if (poc == 0) b.ue();
  else if (poc != 2) return sps;
  const uint32_t refs = b.ue();
  b.get();
  b.ue(), b.ue();
  if (!b.get()) b.get();
  b.get();
  if (b.get()) b.ue(), b.ue(), b.ue(), b.ue();
  if (!b.get()) return sps;   // no VUI
  if (b.get() && b.get(8) == 255) b.get(32);
  if (b.get()) b.get();
  if (b.get()) {
    b.get(4);
    if (b.get()) b.get(24);
  }
  if (b.get()) b.ue(), b.ue();
  if (b.get()) b.get(32), b.get(32), b.get();
  bool hrd = false;
  for (int i = 0; i < 2; ++i) {
    if (!b.get()) continue;
    hrd = true;
    const uint32_t n = b.ue();
    b.get(8);
    for (uint32_t k = 0; k <= n && k < 32; ++k) b.ue(), b.ue(), b.get();
    b.get(20);
  }
  if (hrd) b.get();
  b.get();
  const size_t end = b.pos;
  if (b.get() || b.pos > b.d.size() * 8) return sps;
  Bits o, in{b.d};
  while (in.pos < end) o.put(in.get());
  o.put(1), o.put(1);
  for (uint32_t v : {0u, 0u, 16u, 16u, 0u, std::max(1u, refs)}) o.putUe(v);   // no reordering, only the reference pictures kept
  o.put(1);
  std::string out;
  for (char c : o.d) {
    if ((uint8_t)c <= 3 && out.size() >= 2 && !out.back() && !out[out.size() - 2]) out += (char)3;
    out += c;
  }
  return out;
}

// Applies it to the avcC box in a moov box, and grows the boxes around it.
void fixDecoderDelay(std::string& moov) {
  const size_t c = moov.find("avcC");
  if (c == std::string::npos || c + 12 > moov.size() || (moov[c + 9] & 31) != 1) return;
  const size_t at = c + 12, len = (size_t)(uint8_t)moov[c + 10] << 8 | (uint8_t)moov[c + 11];
  if (at + len > moov.size()) return;
  const std::string sps = withNoReorder(moov.substr(at, len));
  const uint32_t more = (uint32_t)(sps.size() - len);
  if (!more) return;
  for (const char* t : {"moov", "trak", "mdia", "minf", "stbl", "stsd", "avc1", "avcC"}) {
    const size_t p = moov.rfind(t, c);
    if (p == std::string::npos || p < 4) return;
    const uint32_t v = be32(&moov[p - 4]) + more;
    for (int i = 0; i < 4; ++i) moov[p - 4 + (size_t)i] = (char)(v >> (24 - 8 * i));
  }
  moov[c + 10] = (char)(sps.size() >> 8), moov[c + 11] = (char)sps.size();
  moov.replace(at, len, sps);
}

// A pipe that nothing else this program starts holds open.
bool makePipe(int p[2]) {
#ifdef __APPLE__
  if (pipe(p) != 0) return false;
  for (int i = 0; i < 2; ++i) fcntl(p[i], F_SETFD, FD_CLOEXEC);
  return true;
#else
  return pipe2(p, O_CLOEXEC) == 0;
#endif
}

// On a Mac the app brings its own ffmpeg; one from Homebrew will do as well (apps don't get the shell's PATH).
const std::string& ffmpegPath() {
  static const std::string path = [] {
#ifdef __APPLE__
    char exe[4096];
    uint32_t n = sizeof exe;
    std::vector<std::string> tries;
    if (_NSGetExecutablePath(exe, &n) == 0) tries.push_back(std::filesystem::path(exe).parent_path().string() + "/ffmpeg");
    tries.push_back("/opt/homebrew/bin/ffmpeg");
    tries.push_back("/usr/local/bin/ffmpeg");
    for (auto& t : tries)
      if (access(t.c_str(), X_OK) == 0) return t;
#endif
    return std::string("ffmpeg");
  }();
  return path;
}

void closeFd(int& fd) {
  if (fd >= 0) close(fd);
  fd = -1;
}

}  // namespace

void WebStream::configure(AudioBus* audio, FrameSource src, std::function<Format()> format, std::function<void()> tick) {
  audio_ = audio;
  src_ = std::move(src), format_ = std::move(format), tick_ = std::move(tick);
}

std::shared_ptr<WebStream::Viewer> WebStream::join() {
  auto v = std::make_shared<Viewer>();
  std::lock_guard<std::mutex> life(lifeMu_);
  {
    std::lock_guard<std::mutex> l(mu_);
    if (running_) {
      if (init_) {   // otherwise the start of the stream is still to come, for everyone
        v->q = {hello_, video_.init, sound_.init};
        v->q.insert(v->q.end(), gop_.begin(), gop_.end());
      }
      viewers_.push_back(v);
      return v;
    }
  }
  if (th_.joinable()) th_.join();
  std::lock_guard<std::mutex> l(mu_);
  viewers_.push_back(v);
  running_ = true;
  stopReq_ = false;
  error_.clear();
  th_ = std::thread([this] { run(); });
  return v;
}

void WebStream::leave(const std::shared_ptr<Viewer>& v) {
  std::lock_guard<std::mutex> l(mu_);
  viewers_.erase(std::remove(viewers_.begin(), viewers_.end(), v), viewers_.end());
}

int WebStream::next(Viewer& v, std::shared_ptr<const Msg>& out, int ms) {
  std::unique_lock<std::mutex> l(mu_);
  cv_.wait_for(l, std::chrono::milliseconds(ms), [&] { return !v.q.empty() || v.closed; });
  if (!v.q.empty()) {
    out = std::move(v.q.front());
    v.q.pop_front();
    return 1;
  }
  return v.closed ? -1 : 0;
}

void WebStream::stop() {
  std::lock_guard<std::mutex> life(lifeMu_);
  stopReq_ = true;
  if (th_.joinable()) th_.join();
}

void WebStream::broadcast(std::shared_ptr<const Msg> m) {
  for (auto& v : viewers_) {
    if (m->media && v->q.size() > kMaxQueued) {   // a slow connection: drop what it missed, go on at a key frame
      v->q.erase(std::remove_if(v->q.begin(), v->q.end(), [](auto& x) { return x->media; }), v->q.end());
      v->needKey = true;
    }
    if (v->needKey && m->media) {
      if (!m->key && m->data[0] == 'v') continue;
      if (m->key) v->needKey = false;
    }
    v->q.push_back(m);
  }
  cv_.notify_all();
}

void WebStream::closeViewers(const std::string& error) {
  std::lock_guard<std::mutex> l(mu_);
  for (auto& v : viewers_) {
    if (!error.empty()) {
      auto m = std::make_shared<Msg>();
      m->text = true;
      m->data = json{{"error", error}}.dump();
      v->q.push_back(m);
    }
    v->closed = true;
  }
  viewers_.clear();
  hello_.reset(), init_.reset();
  gop_.clear();
  cv_.notify_all();
}

// Starts ffmpeg reading its standard input and writing fragmented MP4 to its standard output.
bool WebStream::spawn(Proc& p, std::vector<std::string> a) {
  a.insert(a.begin(), {"ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-filter_threads", "1", "-fflags", "nobuffer",
                       "-probesize", "32", "-analyzeduration", "0"});
  a.insert(a.end(), {"-flush_packets", "1", "-f", "mp4", "-movflags", "+empty_moov+default_base_moof+frag_every_frame", "pipe:1"});
  std::vector<char*> argv;
  for (auto& s : a) argv.push_back(s.data());
  argv.push_back(nullptr);

  int ip[2] = {-1, -1}, op[2] = {-1, -1};
  int rc = makePipe(ip) && makePipe(op) ? 0 : errno;
  if (rc == 0) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, ip[0], 0);
    posix_spawn_file_actions_adddup2(&fa, op[1], 1);
    short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
    // Nothing else is passed on, e.g. the DeckLink card's files.
#ifdef __APPLE__
    posix_spawn_file_actions_addinherit_np(&fa, 2);
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#else
    posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#endif
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    sigset_t none, all;
    sigemptyset(&none), sigfillset(&all);
    posix_spawnattr_setsigmask(&at, &none);
    posix_spawnattr_setsigdefault(&at, &all);
    posix_spawnattr_setflags(&at, flags);
    pid_t pid = -1;
    rc = posix_spawnp(&pid, ffmpegPath().c_str(), &fa, &at, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    if (rc == 0) p.pid = pid;
  }
  closeFd(ip[0]), closeFd(op[1]);
  if (rc != 0) {
    closeFd(ip[1]), closeFd(op[0]);
    std::lock_guard<std::mutex> l(mu_);
    error_ = rc == ENOENT ? "ffmpeg is not installed" : std::string("ffmpeg could not be started: ") + strerror(rc);
    return false;
  }
  p.in = ip[1], p.out = op[0];
  p.moof.clear(), p.ftyp.clear();
  fcntl(p.in, F_SETFL, O_NONBLOCK);   // a stuck encoder must not hold the thread that writes to it
#ifdef F_SETPIPE_SZ
  fcntl(p.in, F_SETPIPE_SZ, 1 << 20);
#endif
  p.reader = std::thread([this, &p] { readLoop(p); });
  return true;
}

bool WebStream::startEncoders(const Format& f, int n) {
  const std::string gop = std::to_string(std::max(1, (f.rateN + f.rateD / 2) / f.rateD));
  std::vector<std::string> v = {"-f", "rawvideo", "-pix_fmt", "nv12", "-color_range", "tv", "-colorspace", "bt709", "-color_primaries", "bt709",
                                "-color_trc", "bt709", "-s", std::to_string(f.width) + "x" + std::to_string(f.height * 2), "-framerate",
                                std::to_string(f.rateN) + "/" + std::to_string(f.rateD), "-i", "pipe:0"};
  const auto& enc = encoders()[(size_t)n].args;
  v.insert(v.end(), enc.begin(), enc.end());
  v.insert(v.end(), {"-g", gop, "-bf", "0", "-profile:v", "high", "-color_range", "tv", "-colorspace", "bt709", "-color_primaries", "bt709",
                     "-color_trc", "bt709"});
  // Sound in a process of its own: together, ffmpeg holds pictures back until it has the sound that goes with
  // them. The browser puts them together by their times, which both count from the same moment.
  return spawn(video_, v) && spawn(sound_, {"-f", "s16le", "-ar", std::to_string(kAudioRate), "-ch_layout", "stereo", "-i", "pipe:0", "-c:a",
                                            "aac", "-b:a", "160k"});
}

void WebStream::finish(Proc& p) {
  closeFd(p.in);   // the end of its input: ffmpeg finishes
  if (p.pid > 0) {
    int st = 0;
    for (int i = 0; waitpid(p.pid, &st, WNOHANG) == 0; ++i) {
      if (i == 100) kill(p.pid, SIGKILL);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    p.pid = -1;
  }
  if (p.reader.joinable()) p.reader.join();
  closeFd(p.out);
}

bool WebStream::writeAll(int fd, const uint8_t* p, size_t n) {
  while (n) {
    if (stopReq_ || readerDone_ || (fd == sound_.in && audioStop_)) return false;
    ssize_t k = write(fd, p, n);
    if (k > 0) {
      p += k, n -= (size_t)k;
      continue;
    }
    if (k < 0 && errno == EINTR) continue;
    if (k < 0 && errno != EAGAIN) return false;
    pollfd pf{fd, POLLOUT, 0};
    poll(&pf, 1, 200);
  }
  return true;
}

void WebStream::feedAudio(Clock::time_point start) {
  std::vector<float> l, r;
  std::vector<int16_t> pcm;
  int64_t sent = 0;
  if (audio_) audio_->start(reader_);
  for (int64_t i = 1; !audioStop_; ++i) {
    std::this_thread::sleep_until(start + std::chrono::milliseconds(10 * i));
    const int64_t due = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count() * kAudioRate / 1000000;
    while (sent < due) {
      const int n = (int)std::min<int64_t>(due - sent, kAudioRate / 50);
      sent += n;
      l.assign((size_t)n, 0.f), r.assign((size_t)n, 0.f), pcm.resize((size_t)n * 2);
      if (audio_) audio_->pull(reader_, l.data(), r.data(), n);
      audioToS16(l.data(), r.data(), n, pcm.data());
      if (!writeAll(sound_.in, (const uint8_t*)pcm.data(), pcm.size() * 2)) return;
    }
  }
}

void WebStream::feed(const Format& f, Clock::time_point start, bool& quit, bool& changed) {
  std::vector<uint8_t> bgra((size_t)f.width * f.height * 4), pic[2];
  for (auto& p : pic) p.resize((size_t)f.width * f.height * 3);
  uint64_t seq = 0;
  int cur = 0;   // the picture to send; the other one is where the next is made
  toStacked(bgra.data(), f.width, f.height, pic[0].data());
  // Sending one picture through the pipe takes a few milliseconds: done while the next one is being made.
  std::mutex m;
  std::condition_variable cv;
  const std::vector<uint8_t>* job = nullptr;
  bool end = false, failed = false;
  std::thread writer([&] {
    std::unique_lock<std::mutex> l(m);
    for (;;) {
      cv.wait(l, [&] { return job || end; });
      if (!job) return;
      const auto* p = job;
      l.unlock();
      const bool ok = writeAll(video_.in, p->data(), p->size());
      l.lock();
      job = nullptr;
      failed |= !ok;
      cv.notify_all();
    }
  });
  struct Join {
    std::function<void()> f;
    ~Join() { f(); }
  } join{[&] {
    {
      std::lock_guard<std::mutex> l(m);
      end = true;
    }
    cv.notify_all();
    writer.join();
  }};
  auto watched = Clock::now();
  for (int64_t frameNo = 0; !stopReq_ && !readerDone_; ++frameNo) {
    if (frameNo % 15 == 0) {
      if (!(format_() == f)) {
        changed = true;
        return;
      }
      std::lock_guard<std::mutex> lk(mu_);
      if (!viewers_.empty()) watched = Clock::now();
      else if (Clock::now() - watched > kLinger) {
        running_ = false;   // under the lock: a viewer that comes now starts a new encoder
        quit = true;
        return;
      }
    }
    // Pictures are counted on the same clock as the sound. After a delay the missing ones are made up for at once.
    const auto due = start + std::chrono::nanoseconds(frameNo * 1000000000 * f.rateD / f.rateN);
    if (Clock::now() - due > std::chrono::seconds(5)) return;   // this machine can't keep up
    std::this_thread::sleep_until(due);
    if (tick_) tick_();
    auto t0 = Clock::now();
    const bool fresh = src_(bgra, seq);
    if (fresh) toStacked(bgra.data(), f.width, f.height, pic[1 - cur].data());
    workUs_ = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count();
    {
      std::unique_lock<std::mutex> l(m);
      cv.wait(l, [&] { return !job; });
      if (failed) return;
      if (fresh) cur = 1 - cur;
      job = &pic[cur];
    }
    cv.notify_all();
    ++frames_;
  }
}

void WebStream::run() {
  int enc = 0;
  bool quit = false;
  std::string failure;
  while (!stopReq_ && !quit) {
    const Format f = format_();
    {
      std::lock_guard<std::mutex> l(mu_);
      fmt_ = f;
      encoder_ = encoders()[(size_t)enc].name;
      bytes_ = 0;
      hello_.reset(), init_.reset(), video_.init.reset(), sound_.init.reset();
      gop_.clear();
    }
    frames_ = 0;
    readerDone_ = false, gotInit_ = false;
    if (!startEncoders(f, enc)) {
      finish(video_), finish(sound_);
      std::lock_guard<std::mutex> l(mu_);
      failure = error_;
      break;
    }
    bool changed = false;
    const auto start = Clock::now();
    audioStop_ = false;
    std::thread snd([this, start] { feedAudio(start); });
    feed(f, start, quit, changed);
    audioStop_ = true;
    snd.join();
    finish(video_), finish(sound_);
    if (stopReq_ || quit) break;
    if (!changed && !gotInit_) {
      fprintf(stderr, "browser stream: the %s encoder does not work here\n", encoders()[(size_t)enc].name);
      if (++enc >= (int)encoders().size()) {
        failure = "no video encoder works on this machine";
        break;
      }
      continue;   // the waiting viewers get the next encoder's stream
    }
    if (!changed) fprintf(stderr, "browser stream: the encoder stopped; starting it again\n");
    closeViewers("");   // they connect again
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  if (!failure.empty()) fprintf(stderr, "browser stream: %s; the page draws the graphics itself\n", failure.c_str());
  std::lock_guard<std::mutex> l(mu_);
  error_ = failure;
  running_ = false;
  encoder_.clear();
  for (auto& v : viewers_) {
    if (!failure.empty()) {
      auto m = std::make_shared<Msg>();
      m->text = true;
      m->data = json{{"error", failure}}.dump();
      v->q.push_back(m);
    }
    v->closed = true;
  }
  viewers_.clear();
  hello_.reset(), init_.reset();
  gop_.clear();
  cv_.notify_all();
}

void WebStream::readLoop(Proc& p) {
  std::string buf;
  std::vector<char> tmp(1 << 18);
  for (;;) {
    ssize_t n = read(p.out, tmp.data(), tmp.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    buf.append(tmp.data(), (size_t)n);
    size_t at = 0;
    while (buf.size() - at >= 8) {
      const size_t size = be32(&buf[at]);
      if (size < 8 || size > (64u << 20)) {   // not what ffmpeg writes here
        readerDone_ = true;
        return;
      }
      if (buf.size() - at < size) break;
      onBox(p, buf.substr(at + 4, 4), buf.substr(at, size));
      at += size;
    }
    buf.erase(0, at);
  }
  readerDone_ = true;
}

// Every binary message is one track's: 'v' or 'a', then the MP4 data.
void WebStream::onBox(Proc& p, const std::string& type, std::string&& box) {
  const bool video = &p == &video_;
  const std::string tag(1, video ? 'v' : 'a');
  std::lock_guard<std::mutex> l(mu_);
  bytes_ += box.size();
  if (type == "ftyp") p.ftyp = std::move(box);
  else if (type == "moov") {
    if (video) fixDecoderDelay(box);
    auto i = std::make_shared<Msg>();
    i->data = tag + p.ftyp + box;
    if (video) {
      const size_t c = box.find("avcC");
      if (c == std::string::npos || c + 8 > box.size()) return;
      char codec[32];
      snprintf(codec, sizeof codec, "avc1.%02x%02x%02x", (uint8_t)box[c + 5], (uint8_t)box[c + 6], (uint8_t)box[c + 7]);
      auto h = std::make_shared<Msg>();
      h->text = true;
      h->data = json{{"video", std::string("video/mp4; codecs=\"") + codec + "\""}, {"audio", "audio/mp4; codecs=\"mp4a.40.2\""},
                     {"width", fmt_.width}, {"height", fmt_.height}, {"fps", (double)fmt_.rateN / fmt_.rateD}, {"encoder", encoder_}}.dump();
      hello_ = h;
      p.init = i;
    } else p.init = i;
    if (!hello_ || !video_.init || !sound_.init) return;
    gotInit_ = true;
    for (auto& m : {hello_, video_.init, sound_.init}) broadcast(m);
    for (auto& m : gop_) broadcast(m);   // what one track had before the other was ready
    init_ = video_.init;
  } else if (type == "moof") p.moof = std::move(box);
  else if (type == "mdat" && !p.moof.empty()) {
    auto m = std::make_shared<Msg>();
    m->media = true;
    m->key = video && hasKeyFrame(box);
    m->data = tag + p.moof + box;
    p.moof.clear();
    if (m->key) gop_.clear();
    if (gop_.size() < 1000) gop_.push_back(m);
    if (init_) broadcast(m);
  }
}

json WebStream::status() const {
  std::lock_guard<std::mutex> l(mu_);
  json j = {{"running", running_}, {"viewers", viewers_.size()}};
  if (running_) {
    j["encoder"] = encoder_;
    j["frames"] = frames_.load();
    j["megabytes"] = bytes_ >> 20;
    j["frameWorkUs"] = workUs_.load();
  }
  if (!error_.empty()) j["error"] = error_;
  return j;
}
