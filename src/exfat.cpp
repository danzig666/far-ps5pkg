// SPDX-License-Identifier: GPL-2.0-or-later
#include "exfat.h"

#include <windows.h>
#include <algorithm>

namespace ps5 {

namespace {

// exFAT timestamp: DOS date/time + 10ms increment + UTC offset.
u64 exfat_time_to_filetime(u32 ts, u8 ms10, u8 utc) {
  if (!ts) return 0;
  SYSTEMTIME st{};
  st.wYear = (WORD)(1980 + (ts >> 25));
  st.wMonth = (WORD)((ts >> 21) & 15);
  st.wDay = (WORD)((ts >> 16) & 31);
  st.wHour = (WORD)((ts >> 11) & 31);
  st.wMinute = (WORD)((ts >> 5) & 63);
  st.wSecond = (WORD)((ts & 31) * 2);
  FILETIME ft;
  if (!SystemTimeToFileTime(&st, &ft)) return 0;
  u64 v = ((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
  v += (u64)ms10 * 100000ULL;
  if (utc & 0x80) {
    int off = (int)(int8_t)(u8)(utc << 1) / 2;  // signed 7-bit, 15-minute units
    v -= (i64)off * 15 * 60 * 10000000LL;
  }
  return v;
}

}  // namespace

bool exfat_probe(Source& s) {
  if (s.size() < 1024) return false;
  u8 b[512];
  s.read(0, b, 512);
  return memcmp(b + 3, "EXFAT   ", 8) == 0 && b[510] == 0x55 && b[511] == 0xAA;
}

std::unique_ptr<ExfatVolume> ExfatVolume::open(SourcePtr src) {
  auto v = std::unique_ptr<ExfatVolume>(new ExfatVolume());
  v->src_ = src;
  u8 b[512];
  src->read(0, b, 512);
  require(memcmp(b + 3, "EXFAT   ", 8) == 0, "not an exFAT volume");
  u8 bps_shift = b[108], spc_shift = b[109];
  require(bps_shift >= 9 && bps_shift <= 12 && bps_shift + spc_shift <= 25, "bad exFAT geometry");
  v->ss_ = 1u << bps_shift;
  v->cs_ = 1u << (bps_shift + spc_shift);
  u64 vol_len = le64(b + 72);
  u32 fat_off = le32(b + 80), fat_len = le32(b + 84), heap_off = le32(b + 88);
  v->nclusters_ = le32(b + 92);
  u32 root = le32(b + 96);
  v->heap_ = (u64)heap_off * v->ss_;
  v->phys_ = std::min<u64>(vol_len * v->ss_, src->size());
  require((u64)fat_len * v->ss_ >= (u64)(v->nclusters_ + 2) * 4, "exFAT FAT too small");
  require((u64)fat_off * v->ss_ + (u64)(v->nclusters_ + 2) * 4 <= src->size(), "exFAT image truncated (FAT)");
  v->fat_.resize(v->nclusters_ + 2);
  src->read((u64)fat_off * v->ss_, v->fat_.data(), v->fat_.size() * 4);

  Bytes rootdir = v->read_dir(root, 0, false);
  // volume label
  for (size_t p = 0; p + 32 <= rootdir.size(); p += 32) {
    u8 t = rootdir[p];
    if (t == 0) break;
    if (t == 0x83) {
      u8 n = std::min<u8>(rootdir[p + 1], 11);
      v->label_.assign((const wchar_t*)&rootdir[p + 2], n);
    }
  }
  v->walk(rootdir, L"", 0);
  return v;
}

std::vector<Extent> ExfatVolume::chain(u32 first, u64 len, bool nochain) {
  std::vector<Extent> ext;
  if (first < 2) return ext;
  auto phys = [&](u32 c) { return heap_ + (u64)(c - 2) * cs_; };
  if (nochain) {
    require(first + ceil_div(len, cs_) <= (u64)nclusters_ + 2, "exFAT extent out of range");
    ext.push_back({0, phys(first), len});
    return ext;
  }
  u64 logical = 0;
  u32 c = first;
  size_t guard = 0;
  while (c >= 2 && c < nclusters_ + 2) {
    if (!ext.empty() && ext.back().physical + ext.back().length == phys(c))
      ext.back().length += cs_;
    else
      ext.push_back({logical, phys(c), cs_});
    logical += cs_;
    if (len && logical >= len) break;
    c = fat_[c];
    require(++guard <= nclusters_, "exFAT cluster chain loop");
  }
  if (len) {
    for (auto& e : ext)
      if (e.logical + e.length > len) e.length = len - e.logical;
  }
  return ext;
}

Bytes ExfatVolume::read_dir(u32 first, u64 len, bool nochain) {
  auto ext = chain(first, len, nochain);
  u64 total = 0;
  for (auto& e : ext) total = std::max(total, e.logical + e.length);
  require(total < (512u << 20), "exFAT directory too large");
  ExtentSource s(src_, ext, total);
  return s.read_vec(0, (size_t)total);
}

void ExfatVolume::walk(const Bytes& d, const std::wstring& prefix, int depth) {
  require(depth < 64, "exFAT directory tree too deep");
  for (size_t p = 0; p + 32 <= d.size(); p += 32) {
    u8 t = d[p];
    if (t == 0) break;
    if (t != 0x85) continue;
    u8 sec = d[p + 1];
    if (sec < 2 || p + 32 * (size_t)(sec + 1) > d.size()) continue;
    u16 attr = le16(&d[p + 4]);
    u32 mts = le32(&d[p + 12]), cts = le32(&d[p + 8]), ats = le32(&d[p + 16]);
    u8 cms = d[p + 20], mms = d[p + 21], cutc = d[p + 22], mutc = d[p + 23], autc = d[p + 24];
    const u8* st = &d[p + 32];
    if (st[0] != 0xC0) continue;
    u8 flags = st[1], nlen = st[3];
    u64 valid = le64(st + 8), size = le64(st + 24);
    u32 first = le32(st + 20);
    std::wstring name;
    for (u8 i = 2; i <= sec && name.size() < nlen; i++) {
      const u8* ne = &d[p + 32 * (size_t)i];
      if (ne[0] != 0xC1) break;
      for (int k = 0; k < 15 && name.size() < nlen; k++) name += (wchar_t)le16(ne + 2 + 2 * k);
    }
    p += 32 * (size_t)sec;
    if (name.empty()) continue;
    Entry e;
    e.path = prefix.empty() ? name : prefix + L"/" + name;
    e.mtime = exfat_time_to_filetime(mts, mms, mutc);
    e.ctime = exfat_time_to_filetime(cts, cms, cutc);
    e.atime = exfat_time_to_filetime(ats, 0, autc);
    e.attrib = attr;
    bool nochain = (flags & 2) != 0;
    if (attr & 0x10) {
      e.dir = true;
      entries_.push_back(e);
      files_.push_back({});
      if (first >= 2 && size) walk(read_dir(first, size, nochain), e.path, depth + 1);
    } else {
      e.size = size;
      entries_.push_back(e);
      files_.push_back({first, size, std::min(valid, size), nochain});
    }
  }
}

SourcePtr ExfatVolume::open(size_t index) {
  const auto& f = files_.at(index);
  if (!f.size) return std::make_shared<MemSource>(Bytes{});
  auto ext = chain(f.first, f.valid, f.nochain);
  return std::make_shared<ExtentSource>(src_, std::move(ext), f.size);  // beyond valid length reads zeros
}

}  // namespace ps5
