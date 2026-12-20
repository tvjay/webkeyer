// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "devices.h"


#include <cstdio>
#include <chrono>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <thread>

#include "DeckLinkAPI.h"

using json = nlohmann::ordered_json;

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
// The macOS DeckLink SDK hands out names as CFString; the rest of the code wants UTF-8.
typedef CFStringRef WkSdkString;
static std::string wkString(WkSdkString s) {
  if (!s) return "";
  CFIndex n = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
  std::string out(n, '\0');
  if (!CFStringGetCString(s, out.data(), n, kCFStringEncodingUTF8)) return "";
  out.resize(strlen(out.c_str()));
  return out;
}
static void wkRelease(WkSdkString s) { if (s) CFRelease(s); }
#else
typedef const char* WkSdkString;
static std::string wkString(WkSdkString s) { return s ? s : ""; }
static void wkRelease(WkSdkString s) { if (s) free((void*)s); }
#endif

namespace {

std::string fourcc(int64_t v) {
  char s[5] = {(char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v, 0};
  return s;
}
std::string hex8(int64_t v) {
  char b[16];
  snprintf(b, sizeof b, "%08llx", (unsigned long long)(uint32_t)v);
  return b;
}

// "cardId" of a device (the same for all sub-devices of a card), and its persistent id.
std::string cardOf(IDeckLink* dl, int64_t& pid) {
  IDeckLinkProfileAttributes* a = nullptr;
  int64_t grp = 0;
  pid = 0;
  if (dl->QueryInterface(IID_IDeckLinkProfileAttributes, (void**)&a) == S_OK) {
    a->GetInt(BMDDeckLinkPersistentID, &pid);
    if (a->GetInt(BMDDeckLinkDeviceGroupID, &grp) != S_OK) grp = pid;
    a->Release();
  }
  return hex8(grp);
}

struct ProfileInfo {
  int64_t id = 0, duplex = 0, subDevices = 1;
  bool ext = false, active = false;
};
// Calls f(profile, info) for every profile of the device until f returns false. Nothing for cards with one profile.
template <class F>
void eachProfile(IDeckLink* dl, F f) {
  IDeckLinkProfileManager* pm = nullptr;
  if (dl->QueryInterface(IID_IDeckLinkProfileManager, (void**)&pm) != S_OK) return;
  IDeckLinkProfileIterator* it = nullptr;
  if (pm->GetProfiles(&it) == S_OK) {
    IDeckLinkProfile* p = nullptr;
    bool go = true;
    while (go && it->Next(&p) == S_OK) {
      ProfileInfo i;
      IDeckLinkProfileAttributes* a = nullptr;
      if (p->QueryInterface(IID_IDeckLinkProfileAttributes, (void**)&a) == S_OK) {
        a->GetInt(BMDDeckLinkProfileID, &i.id);
        a->GetInt(BMDDeckLinkDuplex, &i.duplex);
        a->GetInt(BMDDeckLinkNumberOfSubDevices, &i.subDevices);
        a->GetFlag(BMDDeckLinkSupportsExternalKeying, &i.ext);
        a->Release();
      }
      p->IsActive(&i.active);
      go = f(p, i);
      p->Release();
    }
    it->Release();
  }
  pm->Release();
}

// The device's profile for the card keyer (full) or for two outputs, 0 if it has none. An active one that fits
// stays; else the one with the most sub-devices. One half-duplex sub-device is no use for two outputs.
int64_t targetProfile(IDeckLink* dl, bool full) {
  int64_t best = 0, most = 0;
  bool bestActive = false;
  eachProfile(dl, [&](IDeckLinkProfile*, const ProfileInfo& i) {
    bool fits = full ? i.ext && i.duplex == bmdDuplexFull : i.duplex == bmdDuplexHalf && i.id != bmdProfileOneSubDeviceHalfDuplex;
    if (fits && !bestActive && (i.active || i.subDevices > most)) best = i.id, most = i.subDevices, bestActive = i.active;
    return true;
  });
  return best;
}

}  // namespace


namespace {
// Registering for device notifications keeps the driver library's device list current: without it a
// long-running process misses sub-devices that come back after a card profile change.
class DeviceWatch : public IDeckLinkDeviceNotificationCallback {
 public:
  HRESULT QueryInterface(REFIID, LPVOID* p) override { *p = nullptr; return E_NOINTERFACE; }
  ULONG AddRef() override { return 2; }
  ULONG Release() override { return 1; }  // lives for the whole process
  HRESULT DeckLinkDeviceArrived(IDeckLink*) override { return S_OK; }
  HRESULT DeckLinkDeviceRemoved(IDeckLink*) override { return S_OK; }
};
void watchDevices() {
  static DeviceWatch cb;
  static IDeckLinkDiscovery* disc = [] {
    IDeckLinkDiscovery* d = CreateDeckLinkDiscoveryInstance();
    if (d && d->InstallDeviceNotifications(&cb) != S_OK) { d->Release(); d = nullptr; }
    return d;
  }();
  (void)disc;
}
}  // namespace
json listDeckLinkDevices() {
  watchDevices();
  json out = json::array();
  IDeckLinkIterator* it = CreateDeckLinkIteratorInstance();
  if (!it) return out;
  struct Card {
    std::string profile;
    bool canFull = false, canHalf = false;
  };
  std::map<std::string, Card> cards;
  IDeckLink* dl = nullptr;
  for (int i = 0; it->Next(&dl) == S_OK; ++i) {
    json d;
    WkSdkString name = nullptr;
    WkSdkString model = nullptr;
    dl->GetDisplayName(&name);
    dl->GetModelName(&model);
    d["index"] = i + 1;
    { std::string n = wkString(name); d["name"] = n.empty() ? "DeckLink" : n; }
    d["model"] = wkString(model);
    wkRelease(name);
    wkRelease(model);
    IDeckLinkProfileAttributes* a = nullptr;
    int64_t pid = 0, grp = 0, sub = 0, nsub = 1, duplex = 0, io = 0;
    bool ext = false, intk = false;
    if (dl->QueryInterface(IID_IDeckLinkProfileAttributes, (void**)&a) == S_OK) {
      if (a->GetInt(BMDDeckLinkPersistentID, &pid) != S_OK) pid = i;
      if (a->GetInt(BMDDeckLinkDeviceGroupID, &grp) != S_OK) grp = pid;
      a->GetInt(BMDDeckLinkSubDeviceIndex, &sub);
      a->GetInt(BMDDeckLinkNumberOfSubDevices, &nsub);
      a->GetInt(BMDDeckLinkDuplex, &duplex);
      a->GetInt(BMDDeckLinkVideoIOSupport, &io);
      a->GetFlag(BMDDeckLinkSupportsExternalKeying, &ext);
      a->GetFlag(BMDDeckLinkSupportsInternalKeying, &intk);
      a->Release();
    }
    if (nsub < 1) nsub = 1;
    d["id"] = "pid-" + hex8(pid);
    d["cardId"] = hex8(grp);
    d["subDevice"] = sub;
    d["subDevices"] = nsub;
    std::string dx = duplex == bmdDuplexFull ? "full" : duplex == bmdDuplexHalf ? "half"
                   : duplex == bmdDuplexSimplex ? "simplex" : duplex == bmdDuplexInactive ? "inactive" : fourcc(duplex);
    d["duplex"] = dx;
    d["canOutput"] = (io & bmdDeviceSupportsPlayback) != 0 && dx != "inactive";
    d["externalKeying"] = ext;
    d["internalKeying"] = intk;
    // Physical connectors (Quad 2 / Duo 2 layout): in half duplex each sub-device has its own SDI
    // connector; in full duplex sub-device n outputs on its partner (n + count/2) and its own
    // connector is the input, or the key when the card keyer is on.
    int own = (int)sub + 1;
    if (dx == "full" && nsub >= 2) {
      d["sdi"] = own + (int)nsub / 2;
      d["keySdi"] = own;
    } else {
      d["sdi"] = own;
      d["keySdi"] = nullptr;
    }
    IDeckLinkStatus* st = nullptr;
    int64_t busy = 0;
    if (dl->QueryInterface(IID_IDeckLinkStatus, (void**)&st) == S_OK) {
      st->GetInt(bmdDeckLinkStatusBusy, &busy);
      st->Release();
    }
    d["busyCapture"] = (busy & bmdDeviceCaptureBusy) != 0;
    d["busyPlayback"] = (busy & bmdDevicePlaybackBusy) != 0;
    Card& card = cards[d["cardId"].get<std::string>()];
    if (dx != "inactive") card.profile = card.profile.empty() || card.profile == dx ? dx : "mixed";
    card.canFull = card.canFull || targetProfile(dl, true) != 0;
    card.canHalf = card.canHalf || targetProfile(dl, false) != 0;
    out.push_back(d);
    dl->Release();
  }
  it->Release();
  // The profile of the whole card: "full", "half", "mixed" (pairs differ), and whether it can be switched.
  for (auto& d : out) {
    const Card& card = cards[d["cardId"].get<std::string>()];
    d["cardProfile"] = card.profile;
    d["cardSwitchable"] = card.canFull && card.canHalf;
  }
  return out;
}

IDeckLink* openDeckLink(const std::string& id) {
  watchDevices();
  IDeckLinkIterator* it = CreateDeckLinkIteratorInstance();
  if (!it) return nullptr;
  int wantIndex = -1;
  if (!id.empty() && id.find_first_not_of("0123456789") == std::string::npos) wantIndex = atoi(id.c_str()) - 1;
  IDeckLink* dl = nullptr;
  IDeckLink* found = nullptr;
  for (int i = 0; it->Next(&dl) == S_OK; ++i) {
    bool match = i == wantIndex;
    if (!match) {
      IDeckLinkProfileAttributes* a = nullptr;
      int64_t pid = i;
      if (dl->QueryInterface(IID_IDeckLinkProfileAttributes, (void**)&a) == S_OK) {
        a->GetInt(BMDDeckLinkPersistentID, &pid);
        a->Release();
      }
      match = id == "pid-" + hex8(pid);
    }
    if (match) {
      found = dl;
      break;
    }
    dl->Release();
  }
  it->Release();
  return found;
}

// ---- card profiles ----
// On a Quad 2 each pair of sub-devices has a profile of its own, so a card is switched pair by pair. Activating a
// profile also changes its peers.
namespace {

const char* profileName(bool full) { return full ? "full" : "half"; }

// Calls f(device, persistent id) for every sub-device of the card until f returns false.
template <class F>
bool eachSubDevice(const std::string& cardId, F f) {
  IDeckLinkIterator* it = CreateDeckLinkIteratorInstance();
  if (!it) return false;
  IDeckLink* dl = nullptr;
  bool go = true;
  while (go && it->Next(&dl) == S_OK) {
    int64_t pid = 0;
    if (cardOf(dl, pid) == cardId) go = f(dl, pid);
    dl->Release();
  }
  it->Release();
  return true;
}

// Activates, one after the other, the profile that choose(device, persistent id) names (0 = leave alone).
// Each sub-device is handled once; peers of a chosen profile count as handled.
template <class Choose>
bool activateProfiles(const std::string& cardId, Choose choose, std::string& err) {
  std::set<int64_t> done;
  for (bool changed = true; changed && err.empty();) {
    changed = false;
    bool ok = eachSubDevice(cardId, [&](IDeckLink* dl, int64_t pid) {
      if (done.count(pid)) return true;
      int64_t want = choose(dl, pid);
      if (!want) return true;
      eachProfile(dl, [&](IDeckLinkProfile* p, const ProfileInfo& i) {
        if (i.id != want) return true;
        done.insert(pid);
        IDeckLinkProfileIterator* peers = nullptr;
        if (p->GetPeers(&peers) == S_OK && peers) {
          IDeckLinkProfile* q = nullptr;
          while (peers->Next(&q) == S_OK) {
            IDeckLink* d = nullptr;
            int64_t other = 0;
            if (q->GetDevice(&d) == S_OK && d) {
              cardOf(d, other);
              done.insert(other);
              d->Release();
            }
            q->Release();
          }
          peers->Release();
        }
        if (!i.active) {
          if (p->SetActive() == S_OK) changed = true;
          else err = "the driver refused to change the card profile (is another program using the card?)";
        }
        return false;
      });
      return !changed && err.empty();
    });
    if (!ok) err = "the DeckLink driver is not available";
    if (changed) std::this_thread::sleep_for(std::chrono::seconds(3));  // the driver re-enumerates the card
  }
  return err.empty();
}

// The profile of the sub-devices that are visible now, and how many are not.
std::string cardProfileNow(const std::string& cardId, int& missing, int known) {
  std::string profile;
  int seen = 0, total = known;
  for (auto& d : listDeckLinkDevices()) {
    if (d.value("cardId", "") != cardId) continue;
    ++seen;
    total = std::max(total, (int)d.value("subDevices", 1));
    profile = d.value("cardProfile", "");
  }
  missing = std::max(0, total - seen);
  return profile;
}

}  // namespace

std::string cardProfileProblem(const std::string& keyMode, const std::string& fillDevice, const std::string& keyDevice) {
  if (keyMode != "keyer" && keyMode != "dual") return "";
  const bool full = keyMode == "keyer";
  for (auto& d : listDeckLinkDevices()) {
    std::string id = d.value("id", ""), index = std::to_string(d.value("index", 0));
    bool used = id == fillDevice || index == fillDevice || (!full && (id == keyDevice || index == keyDevice));
    if (!used || !d.value("cardSwitchable", false) || d.value("cardProfile", "") == profileName(full)) continue;
    return full ? "the card keyer needs the card in full duplex; switch the card profile on the settings page first"
                : "two outputs need the card in half duplex; switch the card profile on the settings page first";
  }
  return "";
}

bool switchCardProfile(const std::string& cardId, bool full, std::string& err, bool& restart) {
  restart = false;
  int known = 0, missing = 0;
  bool possible = false;
  std::map<int64_t, int64_t> before;  // persistent id -> active profile
  eachSubDevice(cardId, [&](IDeckLink* dl, int64_t pid) {
    ++known;
    possible = possible || targetProfile(dl, full) != 0;
    eachProfile(dl, [&](IDeckLinkProfile*, const ProfileInfo& i) {
      if (i.active && i.duplex != bmdDuplexInactive) before[pid] = i.id;
      return true;
    });
    return true;
  });
  if (!known) return err = "no such DeckLink card", false;
  if (!possible) return err = full ? "this card has no profile with the card keyer" : "this card has no half-duplex profile", false;

  // Waits for the driver to show the wanted profile; a card that is hidden completely needs a fresh process.
  auto settled = [&](auto good) {
    for (int i = 0; i < 20; ++i) {
      std::string now = cardProfileNow(cardId, missing, known);
      if (good(now)) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return cardProfileNow(cardId, missing, known).empty();
  };
  bool ok = activateProfiles(cardId, [&](IDeckLink* dl, int64_t) { return targetProfile(dl, full); }, err);
  if (ok && !settled([&](const std::string& now) { return now == profileName(full); })) {
    err = "the card did not change its profile completely";
    ok = false;
  }
  if (!ok) {
    std::string undoErr;
    bool undone = activateProfiles(cardId, [&](IDeckLink*, int64_t pid) {
      auto b = before.find(pid);
      return b == before.end() ? (int64_t)0 : b->second;
    }, undoErr);
    // Compare sub-device by sub-device: the card may have been in a mix of profiles.
    if (undone) eachSubDevice(cardId, [&](IDeckLink* dl, int64_t pid) {
      eachProfile(dl, [&](IDeckLinkProfile*, const ProfileInfo& i) {
        auto b = before.find(pid);
        if (b != before.end() && i.id == b->second && !i.active) undone = false;
        return true;
      });
      return true;
    });
    err += undone ? "; the old profile was kept" : "; the old profile could not be put back completely, check Desktop Video Setup";
  }
  cardProfileNow(cardId, missing, known);
  restart = missing > 0;
  return ok;
}
