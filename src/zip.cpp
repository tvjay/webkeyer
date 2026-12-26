// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#include "zip.h"

#include <sys/stat.h>
#include <zlib.h>

#include <cerrno>
#include <cstdint>
#include <fstream>
#include <vector>

namespace {

uint16_t rd16(const std::string& d, size_t o) { return (uint16_t)((uint8_t)d[o] | ((uint8_t)d[o + 1] << 8)); }
uint32_t rd32(const std::string& d, size_t o) { return (uint32_t)rd16(d, o) | ((uint32_t)rd16(d, o + 2) << 16); }

// Normalises a zip entry name to a safe relative path, or "" if it must be refused.
std::string safePath(std::string n) {
  for (auto& c : n)
    if (c == '\\') c = '/';
  if (n.empty() || n[0] == '/' || n.find(':') != std::string::npos) return "";
  std::string out, part;
  size_t i = 0;
  while (i <= n.size()) {
    size_t j = n.find('/', i);
    if (j == std::string::npos) j = n.size();
    part = n.substr(i, j - i);
    if (part == "..") return "";
    if (!part.empty() && part != ".") {
      for (unsigned char c : part)
        if (c < 0x20) return "";
      if (!out.empty()) out += '/';
      out += part;
    }
    i = j + 1;
  }
  return out;
}

bool mkdirs(const std::string& base, const std::string& rel) {
  std::string p = base;
  size_t i = 0;
  while (true) {
    size_t j = rel.find('/', i);
    if (j == std::string::npos) break;
    p = base + "/" + rel.substr(0, j);
    if (mkdir(p.c_str(), 0755) != 0 && errno != EEXIST) return false;
    i = j + 1;
  }
  return true;
}

}  // namespace

bool extractZip(const std::string& d, const std::string& dest, std::string& err, size_t maxTotal, size_t maxEntries) {
  // End of central directory: last 22..65557 bytes.
  if (d.size() < 22) return err = "not a zip file", false;
  size_t eocd = std::string::npos;
  for (size_t i = d.size() - 22 + 1; i-- > 0 && d.size() - i <= 65557;) {
    if (rd32(d, i) == 0x06054b50) {
      eocd = i;
      break;
    }
  }
  if (eocd == std::string::npos) return err = "not a zip file (no central directory)", false;
  uint16_t count = rd16(d, eocd + 10);
  uint32_t cdSize = rd32(d, eocd + 12), cdOff = rd32(d, eocd + 16);
  if (count == 0xFFFF || cdOff == 0xFFFFFFFF) return err = "zip64 archives are not supported", false;
  if ((size_t)cdOff + cdSize > d.size()) return err = "damaged zip file", false;
  if (count > maxEntries) return err = "too many files in the zip", false;

  size_t total = 0, p = cdOff;
  std::vector<char> out(1 << 16);
  for (uint16_t e = 0; e < count; ++e) {
    if (p + 46 > d.size() || rd32(d, p) != 0x02014b50) return err = "damaged zip central directory", false;
    uint16_t flags = rd16(d, p + 8), method = rd16(d, p + 10);
    uint32_t csize = rd32(d, p + 20), usize = rd32(d, p + 24);
    uint32_t wantCrc = rd32(d, p + 16);
    uint16_t nlen = rd16(d, p + 28), xlen = rd16(d, p + 30), clen = rd16(d, p + 32);
    uint16_t madeBy = rd16(d, p + 4);
    uint32_t extAttr = rd32(d, p + 38), lho = rd32(d, p + 42);
    if (p + 46 + nlen > d.size()) return err = "damaged zip central directory", false;
    std::string name = d.substr(p + 46, nlen);
    p += 46 + nlen + xlen + clen;

    if ((madeBy >> 8) == 3 && ((extAttr >> 16) & 0170000) == 0120000) continue;  // unix symlink: skip
    bool isDir = !name.empty() && (name.back() == '/' || name.back() == '\\');
    std::string rel = safePath(name);
    if (rel.empty()) {
      if (isDir) continue;
      return err = "unsafe path in zip: " + name, false;
    }
    if (rel.compare(0, 9, "__MACOSX/") == 0 || rel == "__MACOSX") continue;
    if (isDir) {
      if (!mkdirs(dest, rel + "/")) return err = "cannot create folder " + rel, false;
      continue;
    }
    if (flags & 1) return err = "encrypted zip entries are not supported", false;
    if (csize == 0xFFFFFFFF || usize == 0xFFFFFFFF) return err = "zip64 entries are not supported", false;
    total += usize;
    if (total > maxTotal) return err = "zip expands to more than the size limit", false;
    if ((size_t)lho + 30 > d.size() || rd32(d, lho) != 0x04034b50) return err = "damaged zip entry " + rel, false;
    size_t dataOff = (size_t)lho + 30 + rd16(d, lho + 26) + rd16(d, lho + 28);
    if (dataOff + csize > d.size()) return err = "damaged zip entry " + rel, false;

    if (method != 0 && method != 8) return err = "unsupported compression in " + rel + " (only stored and deflate)", false;
    if (method == 0 && csize != usize) return err = "damaged zip entry " + rel, false;
    if (!mkdirs(dest, rel)) return err = "cannot create folder for " + rel, false;
    std::ofstream f(dest + "/" + rel, std::ios::binary | std::ios::trunc);
    if (!f) return err = "cannot write " + rel, false;
    // Written piece by piece: the size an entry claims is never allocated, and never exceeded.
    uLong crc = crc32(0, nullptr, 0);
    size_t got = 0;
    auto put = [&](const char* p, size_t n) {
      got += n;
      crc = crc32(crc, (const Bytef*)p, (uInt)n);
      return got <= usize && (bool)f.write(p, (std::streamsize)n);
    };
    if (method == 0) {
      if (!put(d.data() + dataOff, usize)) return err = "cannot write " + rel, false;
    } else {
      z_stream z{};
      if (inflateInit2(&z, -MAX_WBITS) != Z_OK) return err = "zlib error", false;
      z.next_in = (Bytef*)(d.data() + dataOff);
      z.avail_in = csize;
      int rc = Z_OK;
      bool ok = true;
      while (ok && rc == Z_OK) {
        z.next_out = (Bytef*)out.data();
        z.avail_out = (uInt)out.size();
        rc = inflate(&z, Z_NO_FLUSH);
        ok = put(out.data(), out.size() - z.avail_out);
      }
      inflateEnd(&z);
      if (!f) return err = "cannot write " + rel, false;
      if (!ok || rc != Z_STREAM_END || got != usize) return err = "cannot decompress " + rel, false;
    }
    if (crc != wantCrc) return err = "checksum mismatch in " + rel, false;
    f.close();
    if (!f) return err = "cannot write " + rel, false;
  }
  return true;
}
