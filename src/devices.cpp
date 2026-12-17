// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "devices.h"


#include <cstdio>
#include <cstring>

#include "DeckLinkAPI.h"

using json = nlohmann::ordered_json;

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

}  // namespace

json listDeckLinkDevices() {
  json out = json::array();
  IDeckLinkIterator* it = CreateDeckLinkIteratorInstance();
  if (!it) return out;
  IDeckLink* dl = nullptr;
  for (int i = 0; it->Next(&dl) == S_OK; ++i) {
    json d;
    const char* name = nullptr;
    const char* model = nullptr;
    dl->GetDisplayName(&name);
    dl->GetModelName(&model);
    d["index"] = i + 1;
    d["name"] = name ? name : "DeckLink";
    d["model"] = model ? model : "";
    if (name) free((void*)name);
    if (model) free((void*)model);
    IDeckLinkProfileAttributes* a = nullptr;
    int64_t pid = 0, grp = 0, sub = 0, nsub = 1, duplex = 0, io = 0;
    bool ext = false, intk = false;
    if (dl->QueryInterface(IID_IDeckLinkProfileAttributes, (void**)&a) == S_OK) {
      if (a->GetInt(BMDDeckLinkPersistentID, &pid) != S_OK) pid = i;
      a->GetInt(BMDDeckLinkDeviceGroupID, &grp);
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
    out.push_back(d);
    dl->Release();
  }
  it->Release();
  return out;
}

IDeckLink* openDeckLink(const std::string& id) {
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
