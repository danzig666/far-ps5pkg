// PS5 "nwonly" inner image (NAPS spans). See naps.h and docs/naps-kraken.md.
//
// SPDX-License-Identifier: GPL-2.0-or-later
#include "naps.h"

#include "kraken.h"

#include <algorithm>
#include <atomic>
#include <thread>

namespace ps5 {

namespace {

constexpr u32 kUBlock = 0x40000;  // logical "ublock" and maximum span size: 256 KiB

// Little-endian bit field of a byte record.
u64 field(const u8* rec, unsigned bit, unsigned width) {
  u64 v = 0;
  for (unsigned i = 0; i < width; i++) {
    unsigned b = bit + i;
    v |= (u64)((rec[b >> 3] >> (b & 7)) & 1) << i;
  }
  return v;
}

// One CblockInfo record (72 bits).
struct Cblock {
  bool run_base;
  u32 coff18;   // normal: coffsetStartMod256K; run base: coffsetEndMod256K
  u32 uoff18;   // uoffsetStart (normal)
  u32 clen_even_m1;
  u8 even, odd, kde, shuffle;
  u64 coff_256k;  // run base: coffsetStart256K
};

Cblock parse_cblock(const u8* r) {
  Cblock c{};
  c.run_base = field(r, 18, 1) != 0;
  c.coff18 = (u32)field(r, 0, 18);
  if (c.run_base) {
    c.coff_256k = field(r, 50, 22);
  } else {
    c.uoff18 = (u32)field(r, 20, 18);
    c.clen_even_m1 = (u32)field(r, 38, 17);
    c.even = (u8)field(r, 55, 3);
    c.odd = (u8)field(r, 58, 3);
    c.kde = (u8)field(r, 61, 6);
    c.shuffle = (u8)field(r, 68, 4);
  }
  return c;
}

// b - a within a 256 KiB window: a non-positive difference wraps around once.
u32 delta18(u32 b, u32 a) {
  int64_t d = (int64_t)b - (int64_t)a;
  if (d <= 0) d += kUBlock;
  return (u32)d;
}

}  // namespace

NapsImage::NapsImage(SourcePtr stored, const Bytes& layout) : stored_(std::move(stored)) { plan(layout); }

void NapsImage::plan(const Bytes& lay) {
  require(lay.size() >= 16, "naps layout too small");
  const u64 w0 = le64(lay.data()), w1 = le64(lay.data() + 8);
  const u64 num_files = (w0 & 0xFFFFFF) + 1;
  const u64 num_shuffle = (w0 >> 28) & 0xF;
  const u64 num_ublocks = (w0 >> 32) & 0x7FFFFF;
  const u64 num_outer = w1 & 0xFFFFFF;
  const u64 num_cblocks = ((w1 >> 24) & 0xFFFFFF) + 2;
  require((w0 >> 55) == 0 && (w1 >> 48) == 0, "naps layout header has unknown bits set");

  // table offsets
  u64 at = 16 + num_outer * 8 + num_shuffle * 8;
  const u64 fidx_at = at;
  at += num_files * 6;
  const u64 u2c_at = at;
  const u64 num_u2c = (num_ublocks + 8) >> 3;
  at += num_u2c * 10;
  at = align_up(at, 8);
  const u64 cb_at = at;
  require(cb_at + num_cblocks * 9 <= lay.size(), "naps layout is truncated");

  std::vector<u64> foff(num_files);
  std::vector<bool> cont(num_files);
  for (u64 i = 0; i < num_files; i++) {
    const u8* r = lay.data() + fidx_at + i * 6;
    foff[i] = field(r, 0, 40);
    cont[i] = (r[5] & 0x40) != 0;
  }
  for (u64 i = 1; i < num_files; i++) require(foff[i] >= foff[i - 1], "naps file offsets are not sorted");
  size_ = foff.back();
  for (u64 i = 0; i + 1 < num_files; i++) file_offs_.push_back(foff[i]);

  auto cblock = [&](u64 i) {
    require(i < num_cblocks, "naps cblock index out of range");
    return parse_cblock(lay.data() + cb_at + i * 9);
  };
  // first CblockInfo of a 256 KiB logical block
  auto ublock_first = [&](u64 ub) -> u64 {
    require(ub < num_ublocks + 8, "naps ublock out of range");
    const u8* r = lay.data() + u2c_at + (ub >> 3) * 10;
    u64 base = field(r, 0, 24);
    return (ub & 7) ? base + r[3 + (ub & 7) - 1] : base;
  };

  // Compressed offsets run on through the whole table: an entry after a run base starts at that
  // base; any other entry follows the previous normal entry.
  std::vector<u64> coffs(num_cblocks, ~0ull);
  {
    bool have = false;
    u64 at_off = 0;
    for (u64 i = 0; i + 1 < num_cblocks; i++) {
      Cblock c = cblock(i);
      if (c.run_base) continue;
      if (i > 0 && cblock(i - 1).run_base) {
        at_off = (cblock(i - 1).coff_256k << 18) | c.coff18;
        have = true;
      }
      if (!have) continue;
      coffs[i] = at_off;
      at_off += delta18(cblock(i + 1).coff18, c.coff18);
    }
  }

  for (u64 f = 0; f + 1 < num_files; f++) {
    if (cont[f]) continue;
    // a file ends at the next entry; continuation entries get no spans of their own
    const u64 start = foff[f], end = foff[f + 1];
    if (end <= start) continue;

    // locate the file's first entry inside its ublock
    const u64 ub = start / kUBlock;
    u64 ci = ublock_first(ub);
    const u64 ci_end = ub + 1 < num_ublocks + 8 ? ublock_first(ub + 1) + 1 : num_cblocks;
    for (;; ci++) {
      require(ci < ci_end && ci < num_cblocks, "naps file start not found in its ublock");
      Cblock c = cblock(ci);
      if (!c.run_base && ub * kUBlock + c.uoff18 == start) break;
    }

    u64 pos = start;
    for (; pos < end; ci++) {
      Cblock c = cblock(ci);
      if (c.run_base) continue;
      require(ci + 1 < num_cblocks, "naps span has no successor");
      Cblock next = cblock(ci + 1);
      Cblock lnext = next.run_base ? cblock(ci + 2) : next;
      u32 clen = delta18(next.coff18, c.coff18);
      u32 ulen = delta18(lnext.uoff18, c.uoff18);
      require(ulen <= kUBlock, "naps span longer than 256 KiB");
      u64 coff = coffs[ci];
      require(coff != ~0ull, "naps span has no run base");
      require(c.kde == 0, "naps span uses a KDE predictor (not supported)");
      require(c.shuffle == num_shuffle, "naps span uses byte shuffling (not supported)");
      ulen = (u32)std::min<u64>(ulen, end - pos);
      spans_.push_back({pos, coff, clen, c.clen_even_m1 + 1, ulen, c.even, c.odd});
      pos += ulen;
    }
  }
  std::sort(spans_.begin(), spans_.end(), [](const Span& a, const Span& b) { return a.uoff < b.uoff; });
}

bool NapsImage::kraken_params(const Span& s, int& flags, int& first) {
  // a deduplicated zero/hole span: its stored bytes are a token, not data
  bool both_halves = s.odd == 1 && s.clen == 0x10 && s.ulen > 0x10;
  bool even_only = s.odd == 0 && s.clen == 0x8 && s.ulen > 0x8 && s.ulen <= 0x20000;
  if ((both_halves || even_only) && s.first == 8 && s.even == 1) return false;
  if (s.clen == s.ulen) return false;
  flags = ((s.even & 4) ? 0x02 : 0) | ((s.even & 2) ? 0x01 : 0) | ((s.odd & 4) ? 0x20 : 0) |
          ((s.odd & 2) ? 0x10 : 0);
  first = s.ulen > 0x20000 ? (int)s.first : 0;
  return true;
}

Bytes NapsImage::decode(const Span& s) const {
  require(s.stored + s.clen <= stored_->size(), "naps span lies outside pfs_image.dat");
  Bytes out(s.ulen);
  int flags = 0, first = 0;
  if (!kraken_params(s, flags, first)) {
    if (s.clen == s.ulen) stored_->read(s.stored, out.data(), s.ulen);  // else: zeros
    return out;
  }
  Bytes payload = read_stored(s);
  KrakenStatus st = kraken_decode_block(payload.data(), payload.size(), flags, first, out.data(), out.size());
  if (st != KrakenStatus::Success)
    throw FormatError(st == KrakenStatus::UnsupportedEntropy ? "Kraken block uses an unsupported entropy coder"
                                                             : "Kraken block failed to decode");
  return out;
}

NapsImage::Block NapsImage::cached(size_t i) {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = map_.find(i);
  if (it == map_.end()) return nullptr;
  lru_.splice(lru_.begin(), lru_, it->second);
  return it->second->second;
}

void NapsImage::remember(size_t i, Block b) {
  std::lock_guard<std::mutex> lk(mu_);
  if (map_.count(i)) return;
  lru_.emplace_front(i, std::move(b));
  map_[i] = lru_.begin();
  while (lru_.size() > cache_max_) {
    map_.erase(lru_.back().first);
    lru_.pop_back();
  }
}

void NapsImage::decode_many(const std::vector<size_t>& todo) {
  std::vector<Block> res(todo.size());
  std::vector<std::string> err(todo.size());
  unsigned nt = std::min<unsigned>((unsigned)todo.size(), std::max(1u, std::thread::hardware_concurrency()));
  std::atomic<size_t> next{0};
  auto work = [&] {
    for (size_t k; (k = next++) < todo.size();) {
      try {
        res[k] = std::make_shared<const Bytes>(decode(spans_[todo[k]]));
      } catch (const std::exception& e) {
        err[k] = e.what();
      }
    }
  };
  std::vector<std::thread> th;
  for (unsigned t = 1; t < nt; t++) th.emplace_back(work);
  work();
  for (auto& t : th) t.join();
  for (size_t k = 0; k < todo.size(); k++)
    if (!err[k].empty()) throw FormatError(err[k]);
  {
    std::lock_guard<std::mutex> lk(mu_);
    cache_max_ = std::max(cache_max_, todo.size() + 8);
  }
  for (size_t k = 0; k < todo.size(); k++) remember(todo[k], res[k]);
}

void NapsImage::read(u64 off, void* buf, size_t n) {
  if (off > size_ || n > size_ - off) throw FormatError("read past end of naps image");
  u8* out = (u8*)buf;
  // index of the last span starting at or before a logical offset
  auto span_at = [&](u64 o) -> size_t {
    auto it = std::upper_bound(spans_.begin(), spans_.end(), o, [](u64 v, const Span& s) { return v < s.uoff; });
    return (size_t)(it - spans_.begin());  // one past the candidate
  };
  // large reads: decode the uncached spans they touch in parallel first
  if (n >= 2 * (size_t)kUBlock) {
    std::vector<size_t> todo;
    size_t i = span_at(off);
    if (i > 0) i--;
    for (; i < spans_.size() && spans_[i].uoff < off + n; i++)
      if (spans_[i].uoff + spans_[i].ulen > off && !cached(i)) todo.push_back(i);
    if (todo.size() >= 2) decode_many(todo);
  }
  while (n) {
    size_t after = span_at(off);
    size_t k;
    if (after == 0 || off >= spans_[after - 1].uoff + spans_[after - 1].ulen) {
      // a hole: zeros up to the next span
      u64 next = after == spans_.size() ? size_ : spans_[after].uoff;
      k = (size_t)std::min<u64>(n, next - off);
      memset(out, 0, k);
    } else {
      size_t idx = after - 1;
      const Span& s = spans_[idx];
      Block b = cached(idx);
      if (!b) {
        b = std::make_shared<const Bytes>(decode(s));
        remember(idx, b);
      }
      size_t in = (size_t)(off - s.uoff);
      k = std::min<size_t>(n, s.ulen - in);
      memcpy(out, b->data() + in, k);
    }
    out += k;
    off += k;
    n -= k;
  }
}

}  // namespace ps5
