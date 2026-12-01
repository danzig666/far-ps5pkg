// SPDX-License-Identifier: GPL-3.0-or-later
#include "naps.h"

#include "kraken.h"

#include <algorithm>
#include <atomic>
#include <thread>

namespace ps5 {

namespace {

constexpr u32 kUBlock = 0x40000;
constexpr u64 kOuterBlock = 0x10000;

struct Cbi {
  bool run = false, terminal = false;
  u32 coff = 0;      // coffsetStartMod256K (normal) / coffsetEndMod256K (run base)
  u32 uoff = 0;      // uoffsetStart
  u32 clen_even = 0; // clenEvenMinus1
  u8 even = 0, odd = 0, kde = 0, shuffle = 0;
  u32 tweak = 0;     // run base
  u8 key = 0;
  u32 coff256k = 0;  // run base: coffsetStart256K
};

Cbi decode_cbi(const u8* r) {
  u64 lo = le64(r);
  u8 hi = r[8];
  Cbi c;
  c.run = ((lo >> 18) & 1) != 0;
  c.coff = (u32)(lo & 0x3FFFF);
  if (!c.run) {
    c.terminal = ((lo >> 19) & 1) != 0;
    c.uoff = (u32)((lo >> 20) & 0x3FFFF);
    c.clen_even = (u32)((lo >> 38) & 0x1FFFF);
    c.even = (u8)((lo >> 55) & 7);
    c.odd = (u8)((lo >> 58) & 7);
    c.kde = (u8)(((lo >> 61) | ((u64)hi << 3)) & 0x3F);
    c.shuffle = (u8)((hi >> 4) & 0xF);
  } else {
    c.tweak = (u32)((lo >> 20) & 0xFFFFFFF);
    c.key = (u8)((lo >> 48) & 3);
    c.coff256k = (u32)(((lo >> 50) | ((u64)hi << 14)) & 0x3FFFFF);
  }
  return c;
}

int delta18(u32 next, u32 prev) {
  int d = (int)next - (int)prev;
  if (d <= 0) d += (int)kUBlock;
  return d;
}

}  // namespace

NapsImage::NapsImage(SourcePtr stored, const Bytes& L) : stored_(std::move(stored)) {
  require(L.size() >= 16, "naps layout truncated");
  u64 w0 = le64(&L[0]), w1 = le64(&L[8]);
  if ((w0 >> 55) != 0 || (w1 >> 48) != 0) throw FormatError("naps layout: reserved header bits set");
  const u64 num_files = (w0 & 0xFFFFFF) + 1;
  const u64 num_shuffle = (w0 >> 28) & 0xF;
  const u64 num_ublocks = (w0 >> 32) & 0x7FFFFF;
  const u64 num_outer = w1 & 0xFFFFFF;
  const u64 num_cbi = ((w1 >> 24) & 0xFFFFFF) + 2;
  const u64 ublock_count = num_ublocks + 1;
  const u64 u2c_count = (num_ublocks + 8) >> 3;
  u64 pos = 16;
  pos += num_outer * 8;
  pos += num_shuffle * 8;
  const u64 fidx_off = pos;
  pos += num_files * 6;
  const u64 u2c_off = pos;
  pos += u2c_count * 10;
  pos = align_up(pos, 8);
  const u64 cbi_off = pos;
  pos += num_cbi * 9;
  require(pos <= L.size(), "naps layout shorter than its tables");

  auto fidx = [&](u64 i, u8& type) {
    const u8* p = &L[(size_t)(fidx_off + i * 6)];
    u64 off = 0;
    for (int k = 0; k < 5; k++) off |= (u64)p[k] << (8 * k);
    type = p[5];
    return off;
  };
  auto cbi = [&](u64 i) {
    require(i < num_cbi, "naps CblockInfo index out of range");
    return decode_cbi(&L[(size_t)(cbi_off + i * 9)]);
  };
  auto u2c = [&](u64 ublock) -> u64 {
    require(ublock < ublock_count && (ublock >> 3) < u2c_count, "naps ublock out of range");
    const u8* g = &L[(size_t)(u2c_off + (ublock >> 3) * 10)];
    u64 base = (u64)g[0] | ((u64)g[1] << 8) | ((u64)g[2] << 16);
    return (ublock & 7) == 0 ? base : base + g[3 + (ublock & 7) - 1];
  };
  auto resolve_cbi = [&](u64 uoffset) -> u64 {
    u64 ublock = uoffset >> 18;
    u64 start = u2c(ublock);
    u64 end = ublock + 1 < ublock_count ? u2c(ublock + 1) : num_cbi;
    u64 base = ublock << 18;
    for (u64 i = start; i < end && i < num_cbi; i++) {
      Cbi e = cbi(i);
      if (!e.run && !e.terminal && uoffset == base + e.uoff) return i;
    }
    throw FormatError("naps: no CblockInfo starts at a file offset");
  };

  // files
  struct File { u8 type; u64 off, len; };
  std::vector<File> files;
  for (u64 i = 0; i + 1 < num_files; i++) {
    u8 t0, t1;
    u64 a = fidx(i, t0), b = fidx(i + 1, t1);
    require(b >= a, "naps file boundary moves backwards");
    files.push_back({t0, a, b - a});
    file_offs_.push_back(a);
  }
  u8 tl;
  size_ = fidx(num_files - 1, tl);

  // spans
  bool have_prev = false;
  u64 prev_coff = 0;
  u32 prev_clen = 0, prev_tweak = 0;
  spans_.reserve((size_t)std::min<u64>(num_cbi, 1u << 26));
  for (const auto& f : files) {
    if (f.type & 0x40) {
      require(have_prev, "naps continuation file without a preceding span");
      continue;
    }
    u64 position = f.off, remaining = f.len;
    if (!remaining) continue;
    u64 ci = resolve_cbi(position);
    while (remaining) {
      Cbi cur = cbi(ci);
      if (cur.run) { ci++; continue; }
      require(!cur.terminal, "naps file reaches the terminal entry early");
      Cbi nx = cbi(ci + 1);
      u64 logical_next_idx = nx.run ? ci + 2 : ci + 1;
      Cbi lnx = cbi(logical_next_idx);
      int clen = delta18(nx.run ? nx.coff : nx.coff, cur.coff);
      int ulen = delta18(lnx.uoff, cur.uoff);
      require(clen > 0 && ulen > 0 && ulen <= (int)kUBlock, "naps span with invalid lengths");
      require((u64)ulen <= remaining, "naps span crosses a file boundary");
      u64 coff;
      u32 tweak;
      if (ci > 0 && cbi(ci - 1).run) {
        Cbi run = cbi(ci - 1);
        coff = ((u64)run.coff256k << 18) | cur.coff;
        tweak = run.tweak;
      } else {
        require(have_prev, "first naps span has no run base");
        coff = prev_coff + prev_clen;
        u64 block_delta = (coff >> 16) - (prev_coff >> 16);
        tweak = (u32)(prev_tweak + block_delta);
      }
      if (cur.kde != 0) throw FormatError("naps span uses a KDE predictor (not supported)");
      if (cur.shuffle != num_shuffle) throw FormatError("naps span uses byte shuffling (not supported)");
      Span s;
      s.uoff = position;
      // The span's bytes sit at its compressed offset inside pfs_image.dat. The tweak index only numbers
      // the XTS units for encryption; it equals coff >> 16 in a freshly built package but not after a
      // delta remaster, so it must not be used to locate data.
      (void)tweak;
      s.stored = coff;
      s.clen = (u32)clen;
      s.first = cur.clen_even + 1;
      s.ulen = (u32)ulen;
      s.even = cur.even;
      s.odd = cur.odd;
      spans_.push_back(s);
      have_prev = true;
      prev_coff = coff;
      prev_clen = (u32)clen;
      prev_tweak = tweak;
      position += (u64)ulen;
      remaining -= (u64)ulen;
      ci++;
    }
  }
  std::sort(spans_.begin(), spans_.end(), [](const Span& a, const Span& b) { return a.uoff < b.uoff; });
}

bool NapsImage::kraken_params(const Span& s, int& flags, int& first) {
  // deduplicated zero/hole span: the stored bytes are a token, not data
  bool complete = s.odd == 1 && s.clen == 0x10 && s.ulen > 0x10;
  bool even_only = s.odd == 0 && s.clen == 0x8 && s.ulen > 0x8 && s.ulen <= 0x20000;
  if ((complete || even_only) && s.first == 8 && s.even == 1) return false;
  if (s.clen == s.ulen) return false;
  flags = ((s.even & 4) ? 0x02 : 0) | ((s.even & 2) ? 0x01 : 0) | ((s.odd & 4) ? 0x20 : 0) |
          ((s.odd & 2) ? 0x10 : 0);
  first = s.ulen > 0x20000 ? (int)s.first : 0;
  return true;
}

void NapsImage::decode(const Span& s, u8* out) {
  require(s.stored + s.clen <= stored_->size(), "naps span lies outside pfs_image.dat");
  int flags = 0, first = 0;
  if (!kraken_params(s, flags, first)) {
    if (s.clen == s.ulen)
      stored_->read(s.stored, out, s.ulen);
    else
      memset(out, 0, s.ulen);
    return;
  }
  Bytes payload = read_stored(s);
  KrakenStatus st = kraken_decode_block(payload.data(), payload.size(), flags, first, out, s.ulen);
  if (st != KrakenStatus::Success)
    throw FormatError(st == KrakenStatus::UnsupportedEntropy ? "Kraken block uses an unsupported entropy coder"
                                                             : "Kraken block failed to decode");
}

const Bytes* NapsImage::get(size_t i) {
  auto it = map_.find(i);
  if (it != map_.end()) {
    lru_.splice(lru_.begin(), lru_, it->second);
    return &it->second->second;
  }
  Bytes b(spans_[i].ulen);
  decode(spans_[i], b.data());
  lru_.emplace_front(i, std::move(b));
  map_[i] = lru_.begin();
  while (lru_.size() > cache_max_) {
    map_.erase(lru_.back().first);
    lru_.pop_back();
  }
  return &lru_.front().second;
}

void NapsImage::prefetch(u64 off, size_t n) {
  // decode the uncached spans of a large range in parallel
  auto first = std::upper_bound(spans_.begin(), spans_.end(), off, [](u64 v, const Span& s) { return v < s.uoff; });
  if (first != spans_.begin()) --first;
  std::vector<size_t> todo;
  for (auto it = first; it != spans_.end() && it->uoff < off + n; ++it) {
    size_t i = (size_t)(it - spans_.begin());
    if (it->uoff + it->ulen > off && !map_.count(i)) todo.push_back(i);
  }
  if (todo.size() < 2) return;
  if (cache_max_ < todo.size() + 8) cache_max_ = todo.size() + 8;
  std::vector<Bytes> res(todo.size());
  std::vector<std::string> err(todo.size());
  unsigned nt = std::min<unsigned>((unsigned)todo.size(), std::max(1u, std::thread::hardware_concurrency()));
  std::vector<std::thread> th;
  std::atomic<size_t> next{0};
  for (unsigned t = 0; t < nt; t++)
    th.emplace_back([&] {
      for (size_t k; (k = next++) < todo.size();) {
        try {
          res[k].resize(spans_[todo[k]].ulen);
          decode(spans_[todo[k]], res[k].data());
        } catch (const std::exception& e) {
          err[k] = e.what();
        }
      }
    });
  for (auto& x : th) x.join();
  for (size_t k = 0; k < todo.size(); k++) {
    if (!err[k].empty()) throw FormatError(err[k]);
    lru_.emplace_front(todo[k], std::move(res[k]));
    map_[todo[k]] = lru_.begin();
  }
}

void NapsImage::read(u64 off, void* buf, size_t n) {
  if (off > size_ || n > size_ - off) throw FormatError("read past end of naps image");
  u8* out = (u8*)buf;
  std::lock_guard<std::mutex> lk(mu_);
  if (n >= 2 * kUBlock) prefetch(off, n);
  while (n) {
    // last span starting at or before off
    auto it = std::upper_bound(spans_.begin(), spans_.end(), off, [](u64 v, const Span& s) { return v < s.uoff; });
    size_t k;
    if (it == spans_.begin() || off >= (it - 1)->uoff + (it - 1)->ulen) {
      // hole: zeros up to the next span
      u64 next = it == spans_.end() ? size_ : it->uoff;
      k = (size_t)std::min<u64>(n, next - off);
      memset(out, 0, k);
    } else {
      size_t idx = (size_t)(it - 1 - spans_.begin());
      const Span& s = spans_[idx];
      size_t in = (size_t)(off - s.uoff);
      k = std::min<size_t>(n, s.ulen - in);
      const Bytes* d = get(idx);
      memcpy(out, d->data() + in, k);
    }
    out += k; off += k; n -= k;
  }
}

}  // namespace ps5
