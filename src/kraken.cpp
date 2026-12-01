// Kraken (Oodle "newLZ") decoder for PS5 NAPS spans.
//
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Written for far-ps5pkg as a new implementation, structured around simple forward/backward bit
// readers rather than the pointer-juggling loops of other decoders. The format is described in
// docs/kraken.md. Every array is decoded with bounds checks: malformed input fails instead of
// crashing or reading outside its buffers.
#include "kraken.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif
#include <emmintrin.h>

namespace ps5 {
namespace {

using byte = uint8_t;


struct Malformed {};
struct Unsupported {};

// tANS, RLE and multi-part arrays and scaled offsets have not been seen in PS5 packages, so they
// could not be checked against real data. They are refused unless KRAKEN_UNTESTED_PATHS is defined.
#ifdef KRAKEN_UNTESTED_PATHS
inline void untested() {}
#else
[[noreturn]] inline void untested() { throw Unsupported{}; }
#endif
[[noreturn]] void bad() { throw Malformed{}; }
inline void need(bool ok) {
  if (!ok) bad();
}

inline int clz64(uint64_t v) {  // v != 0
#if defined(_MSC_VER)
  unsigned long i;
  _BitScanReverse64(&i, v);
  return 63 - (int)i;
#else
  return __builtin_clzll(v);
#endif
}
inline int bit_length(uint32_t v) {  // number of bits needed to write v (0 for 0)
  return v ? 64 - clz64(v) : 0;
}

inline uint32_t rd16le(const byte* p) { return p[0] | (uint32_t)p[1] << 8; }
inline uint32_t rd24le(const byte* p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16; }
inline uint32_t rd16be(const byte* p) { return (uint32_t)p[0] << 8 | p[1]; }
inline uint32_t rd24be(const byte* p) { return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; }
inline uint32_t rd32be(const byte* p) { return (uint32_t)p[0] << 24 | rd24be(p + 1); }

inline int unzigzag(uint32_t v) { return (int)(v >> 1) ^ -(int)(v & 1); }

inline uint64_t load64le(const byte* p) {
  uint64_t v;
  memcpy(&v, p, 8);
  return v;
}
inline uint64_t bswap64(uint64_t v) {
#if defined(_MSC_VER)
  return _byteswap_uint64(v);
#else
  return __builtin_bswap64(v);
#endif
}

// ---------------------------------------------------------------------------------------------
// Bit readers. Both take bytes either from the start of a range upwards ("forward") or from its
// end downwards ("backward"). Reading beyond the range yields zero bits; callers check how many
// bytes a stream actually used once they are done with it.
//
// The window holds `have_` counted bits; refill() tops it up to at least 57 with one 8-byte load
// while 8 bytes of the range are left, and byte by byte near its end. Bits loaded beyond the
// counted ones are real data of the next byte, so loading them again later changes nothing.

// Most significant bit of each byte first; counted bits are at the top of the window.
class MsbBits {
 public:
  MsbBits(const byte* p, size_t n, bool backward = false) : p_(p), n_(n), back_(backward) {}
  void refill() {
    if (have_ > 56) return;
    if (taken_ + 8 <= n_) {
      uint64_t v = back_ ? load64le(p_ + n_ - taken_ - 8) : bswap64(load64le(p_ + taken_));
      win_ |= v >> have_;
      int k = (63 - have_) >> 3;
      taken_ += (size_t)k;
      have_ += 8 * k;
      return;
    }
    while (have_ <= 56) {
      uint64_t b = taken_ < n_ ? (back_ ? p_[n_ - 1 - taken_] : p_[taken_]) : 0;
      taken_++;
      win_ |= b << (56 - have_);
      have_ += 8;
    }
  }
  uint32_t peek(int k) {  // k <= 32
    refill();
    return k ? (uint32_t)(win_ >> (64 - k)) : 0;
  }
  void skip(int k) {  // k <= 32
    refill();
    win_ <<= k;
    have_ -= k;
  }
  uint32_t get(int k) {  // k <= 32
    refill();
    uint32_t v = k ? (uint32_t)(win_ >> (64 - k)) : 0;
    win_ <<= k;
    have_ -= k;
    return v;
  }
  bool bit() { return get(1) != 0; }
  // Zero bits before the next set bit (looks at least 57 bits ahead).
  int zeros() {
    refill();
    return win_ ? clz64(win_) : 64;
  }
  // A run of zero bits ended by a one bit; returns the run length.
  uint32_t unary() {
    uint32_t total = 0;
    for (;;) {
      int z = zeros();
      if (z < 32) {
        skip(z + 1);
        return total + (uint32_t)z;
      }
      skip(32);
      total += 32;
      need(total < (1u << 20));
    }
  }
  size_t bytes_used() const { return (size_t)((taken_ * 8 - (uint64_t)have_ + 7) >> 3); }

 private:
  const byte* p_;
  size_t n_;
  bool back_;
  size_t taken_ = 0;
  uint64_t win_ = 0;
  int have_ = 0;
};

// Least significant bit of each byte first; counted bits are at the bottom of the window.
class LsbBits {
 public:
  LsbBits(const byte* p, size_t n, bool backward = false) : p_(p), n_(n), back_(backward) {}
  void refill() {
    if (have_ > 56) return;
    if (taken_ + 8 <= n_) {
      uint64_t v = back_ ? bswap64(load64le(p_ + n_ - taken_ - 8)) : load64le(p_ + taken_);
      win_ |= v << have_;
      int k = (63 - have_) >> 3;
      taken_ += (size_t)k;
      have_ += 8 * k;
      return;
    }
    while (have_ <= 56) {
      uint64_t b = taken_ < n_ ? (back_ ? p_[n_ - 1 - taken_] : p_[taken_]) : 0;
      taken_++;
      win_ |= b << have_;
      have_ += 8;
    }
  }
  // Without refilling: the caller refilled and stays within the 57 bits that guarantees.
  uint64_t bits() const { return win_; }
  void drop(int k) {
    win_ >>= k;
    have_ -= k;
  }
  uint32_t peek(int k) {  // k <= 32
    refill();
    return (uint32_t)(win_ & ((1ull << k) - 1));
  }
  void skip(int k) {
    refill();
    drop(k);
  }
  uint32_t get(int k) {
    uint32_t v = peek(k);
    skip(k);
    return v;
  }
  size_t bytes_used() const { return (size_t)((taken_ * 8 - (uint64_t)have_ + 7) >> 3); }

 private:
  const byte* p_;
  size_t n_;
  bool back_;
  size_t taken_ = 0;
  uint64_t win_ = 0;
  int have_ = 0;
};

// ---------------------------------------------------------------------------------------------
// Entropy-coded arrays ("byte blocks").

struct ArrayHeader {
  int type;      // 0 stored, 1 tANS, 2 Huffman x1, 3 RLE, 4 Huffman x2, 5 multi-part
  size_t hdr;    // header length
  size_t csize;  // payload length after the header
  size_t usize;  // decoded length
};

ArrayHeader read_array_header(const byte* p, const byte* end) {
  need(end - p >= 2);
  ArrayHeader h{};
  h.type = (p[0] >> 4) & 7;
  if (h.type == 0) {
    if (p[0] & 0x80) {
      h.hdr = 2;
      h.csize = rd16be(p) & 0xFFF;
    } else {
      need(end - p >= 3);
      h.hdr = 3;
      h.csize = rd24be(p);
      need(h.csize < 0x40000);
    }
    h.usize = h.csize;
  } else if (p[0] & 0x80) {  // short form: 10-bit sizes
    need(end - p >= 3);
    uint32_t v = rd24be(p);
    h.hdr = 3;
    h.csize = v & 0x3FF;
    h.usize = h.csize + ((v >> 10) & 0x3FF) + 1;
  } else {  // long form: 18-bit sizes
    need(end - p >= 5);
    uint32_t v = rd32be(p + 1);
    h.hdr = 5;
    h.csize = v & 0x3FFFF;
    h.usize = (((v >> 18) | ((uint32_t)p[0] << 14)) & 0x3FFFF) + 1;
    need(h.csize < h.usize);
  }
  if (h.type != 0 && (p[0] & 0x80)) need(h.csize < h.usize);
  need((size_t)(end - p) - h.hdr >= h.csize);
  return h;
}

size_t decode_array(const byte* p, const byte* end, byte* out, size_t cap, size_t* got, int depth);

// ---- shared pieces of the Huffman and tANS table headers ----

// Truncated binary number of extra "range" values that follow the per-symbol values.
int read_range_count(MsbBits& br, int nsym) {
  if (nsym == 256) return 0;
  uint32_t x = 2 * (uint32_t)std::min(257 - nsym, nsym);
  int y = bit_length(x - 1);
  uint32_t v = br.peek(y);
  uint32_t short_codes = (1u << y) - x;
  if ((v >> 1) >= short_codes) {
    br.skip(y);
    return (int)(v - short_codes);
  }
  br.skip(y - 1);
  return (int)(v >> 1);
}

struct SymRange {
  int first, count;
};

// Splits nsym symbols into runs of consecutive byte values separated by gaps. `sizes` holds the
// range-count unary values: optional leading gap size, then (run size, gap size) pairs.
std::vector<SymRange> read_symbol_ranges(MsbBits& br, int nsym, int nvals, const uint32_t* sizes) {
  std::vector<SymRange> out;
  int sym = 0, placed = 0;
  if (nvals & 1) {
    uint32_t g = *sizes++;
    need(g < 8);
    sym = (int)br.get((int)g + 1) + (1 << (g + 1)) - 1;
  }
  for (int i = 0; i < nvals / 2; i++, sizes += 2) {
    uint32_t r = sizes[0], g = sizes[1];
    need(r < 9 && g < 8);
    int run = (int)br.get((int)r) + (1 << r);
    int gap = (int)br.get((int)g + 1) + (1 << (g + 1)) - 1;
    out.push_back({sym, run});
    placed += run;
    sym += run + gap;
  }
  need(sym < 256 && placed < nsym && sym + nsym - placed <= 256);
  out.push_back({sym, nsym - placed});
  return out;
}

// ---- Huffman arrays (types 2 and 4) ----

// Lookup by the next 11 stream bits (least significant first): symbol in the low byte, code length
// in the high byte.
struct HuffTable {
  uint16_t e[2048];
};

// Bit reversal of 11-bit values.
const uint16_t* reverse11_table() {
  static const struct Rev {
    uint16_t v[2048];
    Rev() {
      for (uint32_t i = 0; i < 2048; i++) {
        uint32_t r = 0;
        for (int b = 0; b < 11; b++) r |= ((i >> b) & 1u) << (10 - b);
        v[i] = (uint16_t)r;
      }
    }
  } rev;
  return rev.v;
}

// Canonical code: shorter codes first, equal lengths in transmission order. A code of length L
// owns 2^(11-L) consecutive slots of the MSB-first code space; in the LSB-first table those are
// its reversed code plus every value of the remaining high bits.
void build_huffman(const std::vector<std::pair<int, int>>& codes, HuffTable& t) {
  uint32_t count[12] = {}, pos[12];
  for (const auto& c : codes) count[c.second]++;
  uint32_t next = 0;
  for (int len = 1; len <= 11; len++) {
    pos[len] = next;
    next += count[len] << (11 - len);
    need(next <= 2048);
  }
  need(next == 2048);
  const uint16_t* rev = reverse11_table();
  for (const auto& c : codes) {
    const int len = c.second;
    const uint32_t r = rev[pos[len]];
    pos[len] += 1u << (11 - len);
    const uint16_t entry = (uint16_t)(c.first | len << 8);
    for (uint32_t k = 0; k < (1u << (11 - len)); k++) t.e[r | (k << len)] = entry;
  }
}

// Exp-Golomb style count: z zeros, then z + 2 bits starting with the terminating one.
int read_count(MsbBits& br) {
  int z = br.zeros();
  need(z <= 7);
  return (int)br.get(2 * z + 2) - 1;
}

void read_code_lengths_v1(MsbBits& br, std::vector<std::pair<int, int>>& codes) {
  if (!br.bit()) {  // explicit list of (symbol, length)
    int n = (int)br.get(8);
    need(n > 0);
    if (n == 1) {
      codes.push_back({(int)br.get(8), 1});
      return;
    }
    int lbits = (int)br.get(3);
    need(lbits <= 4);
    for (int i = 0; i < n; i++) {
      int s = (int)br.get(8);
      int len = (int)br.get(lbits) + 1;
      need(len <= 11);
      codes.push_back({s, len});
    }
    return;
  }
  // every byte value in order: alternating runs of unused symbols and runs of coded ones, each
  // coded length predicted from a running average
  int extra = (int)br.get(2);
  int max_zeros = 20 >> extra;
  int avg4 = 32, sym = 0;
  bool gap_next = !br.bit();
  for (;;) {
    if (gap_next) {
      sym += read_count(br);
      if (sym >= 256) break;
    }
    gap_next = true;
    int n = read_count(br);
    need(sym + n <= 256);
    for (; n > 0; n--) {
      int z = br.zeros();
      need(z <= max_zeros);
      int v = (int)br.get(z + extra + 1) + (z - 1) * (1 << extra);
      int len = unzigzag((uint32_t)v) + ((avg4 + 2) >> 2);
      need(len >= 1 && len <= 11);
      avg4 = len + ((3 * avg4 + 2) >> 2);
      codes.push_back({sym++, len});
    }
    if (sym == 256) break;
  }
}

void read_code_lengths_v2(MsbBits& br, std::vector<std::pair<int, int>>& codes) {
  int extra = (int)br.get(2);
  int nsym = (int)br.get(8) + 1;
  int nranges = read_range_count(br, nsym);
  std::vector<uint32_t> q((size_t)(nsym + nranges));
  for (auto& x : q) x = br.unary();
  if (extra)
    for (int i = 0; i < nsym; i++) q[(size_t)i] = (q[(size_t)i] << extra) | br.get(extra);
  std::vector<int> lens((size_t)nsym);
  uint32_t sum = 0x1E;
  for (int i = 0; i < nsym; i++) {
    int d = unzigzag(q[(size_t)i]);
    int len = (byte)(d + (int)(sum >> 2) + 1);
    need(len >= 1 && len <= 11);
    lens[(size_t)i] = len;
    sum += (uint32_t)d;
  }
  auto ranges = read_symbol_ranges(br, nsym, nranges, q.data() + nsym);
  size_t k = 0;
  for (const auto& r : ranges)
    for (int j = 0; j < r.count; j++) codes.push_back({r.first + j, lens[k++]});
}

// Three interleaved streams: A forward from the start, B backward from the end and C forward from
// the split point; symbols go out as A, B, C, A, B, C, ...
inline byte huff_symbol(const HuffTable& t, LsbBits& r) {
  const uint32_t e = t.e[r.bits() & 2047];
  r.drop((int)(e >> 8));
  return (byte)e;
}

void huffman_streams(const HuffTable& t, const byte* p, const byte* end, size_t a_len, byte* out, size_t n) {
  need(a_len <= (size_t)(end - p));
  size_t rest = (size_t)(end - p) - a_len;
  LsbBits a(p, a_len), b(p + a_len, rest, true), c(p + a_len, rest);
  size_t i = 0;
  // a refill leaves at least 57 bits: five symbols of at most 11 bits per stream
  for (; i + 15 <= n; i += 15) {
    a.refill();
    b.refill();
    c.refill();
    byte* o = out + i;
    for (int k = 0; k < 15; k += 3) {
      o[k] = huff_symbol(t, a);
      o[k + 1] = huff_symbol(t, b);
      o[k + 2] = huff_symbol(t, c);
    }
  }
  for (; i < n; i++) {
    LsbBits& r = i % 3 == 0 ? a : i % 3 == 1 ? b : c;
    r.refill();
    out[i] = huff_symbol(t, r);
  }
  need(a.bytes_used() == a_len && b.bytes_used() + c.bytes_used() == rest);
}

void decode_huffman(const byte* p, size_t n, byte* out, size_t outn, int halves) {
  MsbBits br(p, n);
  std::vector<std::pair<int, int>> codes;
  if (!br.bit())
    read_code_lengths_v1(br, codes);
  else if (!br.bit())
    read_code_lengths_v2(br, codes);
  else
    bad();
  need(!codes.empty());
  size_t hdr = br.bytes_used();
  need(hdr <= n);
  if (codes.size() == 1) {
    memset(out, codes[0].first, outn);
    return;
  }
  static thread_local HuffTable t;
  build_huffman(codes, t);
  const byte* q = p + hdr;
  const byte* end = p + n;
  if (halves == 1) {
    need(end - q >= 3);
    size_t a_len = rd16le(q);
    huffman_streams(t, q + 2, end, a_len, out, outn);
  } else {
    need(end - q >= 6);
    size_t first_len = rd24le(q);
    q += 3;
    need(first_len <= (size_t)(end - q));
    const byte* mid = q + first_len;
    need(mid - q >= 2 && end - mid >= 2);
    size_t half = (outn + 1) / 2;
    huffman_streams(t, q + 2, mid, rd16le(q), out, half);
    huffman_streams(t, mid + 2, end, rd16le(mid), out + half, outn - half);
  }
}

// ---- tANS arrays (type 1) ----

struct TansEntry {
  byte sym;
  byte bits;
  uint16_t base;
};

void read_tans_weights(MsbBits& br, int lbits, std::vector<int>& ones, std::vector<std::pair<int, int>>& more) {
  const int L = 1 << lbits;
  if (br.bit()) {
    int qbits = (int)br.get(3);
    int nsym = (int)br.get(8) + 1;
    need(nsym >= 2);
    int nranges = read_range_count(br, nsym);
    std::vector<uint32_t> q((size_t)(nsym + nranges));
    for (auto& x : q) x = br.unary();
    auto ranges = read_symbol_ranges(br, nsym, nranges, q.data() + nsym);
    int avg = 6, total = 0;
    size_t k = 0;
    for (const auto& r : ranges) {
      for (int j = 0; j < r.count; j++) {
        int sym = r.first + j;
        int nx = qbits + (int)q[k++];
        need(nx <= 15);
        int v = (int)br.get(nx) + (1 << nx) - (1 << qbits);
        int a4 = avg >> 2, limit = 2 * a4;
        if (v <= limit) v = a4 + unzigzag((uint32_t)v);
        if (limit > v) limit = v;
        v += 1;
        avg += limit - a4;
        need(v >= 1);
        if (v == 1)
          ones.push_back(sym);
        else
          more.push_back({sym, v});
        total += v;
      }
    }
    need(total == L);
    return;
  }
  // short form: a few symbols with nondecreasing weights; the last one takes what is left
  bool seen[256] = {};
  int count = (int)br.get(3) + 1;
  int delta_bits = (int)br.get(bit_length((uint32_t)lbits));
  need(delta_bits >= 1 && delta_bits <= lbits);
  int w = 0, total = 0;
  for (int i = 0; i < count; i++) {
    int sym = (int)br.get(8);
    need(!seen[sym]);
    seen[sym] = true;
    w += (int)br.get(delta_bits);
    need(w != 0);
    if (w == 1)
      ones.push_back(sym);
    else
      more.push_back({sym, w});
    total += w;
  }
  int sym = (int)br.get(8);
  need(!seen[sym]);
  need(L - total >= w && L - total > 1);
  more.push_back({sym, L - total});
  std::sort(ones.begin(), ones.end());
  std::sort(more.begin(), more.end());
}

// State table: weight-1 symbols fill the top of the table; the rest are spread over four lanes,
// each symbol's k-th slot going to lane (running weight + k) mod 4.
void build_tans(int lbits, const std::vector<int>& ones, const std::vector<std::pair<int, int>>& more,
                std::vector<TansEntry>& lut) {
  const uint32_t L = 1u << lbits;
  need(ones.size() <= L);
  lut.assign(L, TansEntry{});
  uint32_t rest = L - (uint32_t)ones.size();
  uint32_t lane_pos[4], lane_end[4];
  uint32_t q = rest >> 2, at = 0;
  for (uint32_t j = 0; j < 4; j++) {
    lane_pos[j] = at;
    at += q + ((rest & 3) > j ? 1 : 0);
    lane_end[j] = at;
  }
  for (size_t i = 0; i < ones.size(); i++) lut[rest + i] = {(byte)ones[i], (byte)lbits, 0};
  uint32_t run = 0;
  for (const auto& m : more) {
    uint32_t weight = (uint32_t)m.second, x = weight;
    for (uint32_t j = 0; j < 4; j++) {
      uint32_t cnt = (weight + ((run - j - 1) & 3)) >> 2;
      for (uint32_t c = 0; c < cnt; c++, x++) {
        need(lane_pos[j] < lane_end[j]);
        int nb = lbits - (bit_length(x) - 1);
        lut[lane_pos[j]++] = {(byte)m.first, (byte)nb, (uint16_t)((x << nb) - L)};
      }
    }
    run += weight;
  }
  for (uint32_t j = 0; j < 4; j++) need(lane_pos[j] == lane_end[j]);
}

void decode_tans(const byte* p, size_t n, byte* out, size_t outn) {
  need(n >= 8 && outn >= 5);
  MsbBits br(p, n);
  need(!br.bit());
  int lbits = (int)br.get(2) + 8;
  std::vector<int> ones;
  std::vector<std::pair<int, int>> more;
  read_tans_weights(br, lbits, ones, more);
  std::vector<TansEntry> lut;
  build_tans(lbits, ones, more, lut);
  size_t start = br.bytes_used();
  need(start < n);
  // five interleaved states; refill bits come from a forward and a backward stream in turn
  LsbBits fwd(p + start, n - start), bwd(p + start, n - start, true);
  uint32_t st[5];
  st[0] = fwd.get(lbits);
  st[1] = bwd.get(lbits);
  st[2] = fwd.get(lbits);
  st[3] = bwd.get(lbits);
  st[4] = fwd.get(lbits);
  size_t count = outn - 5, i = 0;
  while (i < count) {
    for (int side = 0; side < 2 && i < count; side++) {
      LsbBits& r = side ? bwd : fwd;
      for (int s = 0; s < 5 && i < count; s++) {
        const TansEntry& e = lut[st[s]];
        out[i++] = e.sym;
        st[s] = e.base + r.get(e.bits);
      }
    }
  }
  need(fwd.bytes_used() + bwd.bytes_used() == n - start);
  for (int s = 0; s < 5; s++) {
    need(st[s] < 256);
    out[count + (size_t)s] = (byte)st[s];
  }
}

// ---- RLE arrays (type 3) ----

void decode_rle(const byte* p, size_t n, byte* out, size_t outn, int depth) {
  if (n <= 1) {
    need(n == 1);
    memset(out, p[0], outn);
    return;
  }
  // literal bytes are read from the front of the command buffer, commands from its back
  std::vector<byte> buf;
  const byte* lit = p + 1;
  const byte* cmd_end = p + n;
  if (p[0]) {  // the front is itself an entropy-coded array
    buf.resize(0x40000);
    size_t got = 0;
    size_t used = decode_array(p, p + n, buf.data(), buf.size(), &got, depth + 1);
    buf.resize(got);
    buf.insert(buf.end(), p + used, p + n);
    lit = buf.data();
    cmd_end = lit + buf.size();
  }
  byte fill = 0;
  byte* o = out;
  byte* oend = out + outn;
  while (lit < cmd_end) {
    uint32_t cmd = cmd_end[-1];
    size_t copy = 0, run = 0;
    if (cmd == 0 || cmd >= 0x30) {
      cmd_end -= 1;
      copy = (~cmd) & 0xF;
      run = cmd >> 4;
    } else if (cmd >= 0x10) {
      need(cmd_end - lit >= 2);
      uint32_t v = rd16le(cmd_end - 2) - 0x1000;
      cmd_end -= 2;
      copy = v & 0x3F;
      run = v >> 6;
    } else if (cmd == 1) {
      need(cmd_end - lit >= 2);
      fill = *lit++;
      cmd_end -= 1;
      continue;
    } else if (cmd >= 9) {
      need(cmd_end - lit >= 2);
      run = (size_t)(rd16le(cmd_end - 2) - 0x8FF) * 128;
      cmd_end -= 2;
    } else {
      need(cmd_end - lit >= 2);
      copy = (size_t)(rd16le(cmd_end - 2) - 0x1FF) * 64;
      cmd_end -= 2;
    }
    need(copy <= (size_t)(cmd_end - lit) && copy + run <= (size_t)(oend - o));
    memcpy(o, lit, copy);
    o += copy;
    lit += copy;
    memset(o, fill, run);
    o += run;
  }
  need(lit == cmd_end && o == oend);
}

// ---- multi-part arrays (type 5) ----

// Several entropy arrays whose contents are cut into pieces and interleaved by an index list.
size_t decode_multi(const byte* p, const byte* end, byte* out, size_t outn, int depth) {
  const byte* start = p;
  need(end - p >= 4);
  int nparts = *p++ & 0x3F;
  need(nparts > 0);
  std::vector<std::vector<byte>> parts((size_t)nparts);
  std::vector<size_t> part_pos((size_t)nparts, 0);
  for (auto& part : parts) {
    part.resize(0x40000);
    size_t got = 0;
    p += decode_array(p, end, part.data(), part.size(), &got, depth + 1);
    part.resize(got);
  }
  need(end - p >= 3);
  uint32_t ctl = rd16le(p);
  p += 2;
  ArrayHeader ih = read_array_header(p, end);
  size_t nidx = ih.usize;
  std::vector<byte> idx(nidx), lenlog((size_t)nidx);
  size_t nlens;
  const bool packed = (ctl & 0x8000) != 0;
  size_t got = 0;
  p += decode_array(p, end, idx.data(), nidx, &got, depth + 1);
  need(got == nidx);
  if (packed) {
    for (size_t i = 0; i < nidx; i++) {
      lenlog[i] = idx[i] >> 4;
      idx[i] &= 0xF;
    }
    nlens = nidx;
  } else {
    need(nidx >= 2);
    nlens = nidx - 1;  // one terminator for the single output array
    p += decode_array(p, end, lenlog.data(), nlens, &got, depth + 1);
    need(got == nlens);
    for (size_t i = 0; i < nlens; i++) need(lenlog[i] <= 16);
  }
  size_t vlen = ctl & 0x3FFF;
  need(vlen <= (size_t)(end - p));
  // piece lengths: an implicit leading one bit plus lenlog bits, alternately from a forward and a
  // backward bit stream
  MsbBits fwd(p, vlen), bwd(p, vlen, true);
  std::vector<uint32_t> lens(nlens);
  for (size_t i = 0; i < nlens; i++) {
    MsbBits& r = (i & 1) ? bwd : fwd;
    int k = lenlog[i];
    lens[i] = (1u << k) | r.get(k);
  }
  need(fwd.bytes_used() + bwd.bytes_used() <= vlen);
  p += vlen;
  size_t ii = 0, li = 0, o = 0;
  for (;;) {
    need(ii < nidx);
    int src = idx[ii++];
    if (src == 0) break;
    need(src <= nparts && li < nlens);
    size_t len = lens[li++];
    auto& part = parts[(size_t)src - 1];
    size_t& pos = part_pos[(size_t)src - 1];
    need(len <= part.size() - pos && len <= outn - o);
    memcpy(out + o, part.data() + pos, len);
    pos += len;
    o += len;
  }
  if (packed) li++;
  need(ii == nidx && li == nlens && o == outn);
  for (size_t i = 0; i < parts.size(); i++) need(part_pos[i] == parts[i].size());
  return (size_t)(p - start);
}

void decode_recursive(const byte* p, size_t n, byte* out, size_t outn, int depth) {
  need(n >= 6);
  const byte* end = p + n;
  int count = p[0] & 0x7F;
  need(count >= 2);
  if (p[0] & 0x80) {
    need(decode_multi(p, end, out, outn, depth) == n);
    return;
  }
  // plain concatenation of `count` arrays
  const byte* q = p + 1;
  size_t o = 0;
  for (int i = 0; i < count; i++) {
    size_t got = 0;
    q += decode_array(q, end, out + o, outn - o, &got, depth + 1);
    o += got;
  }
  need(o == outn && q == end);
}

size_t decode_array(const byte* p, const byte* end, byte* out, size_t cap, size_t* got, int depth) {
  need(depth < 8);
  ArrayHeader h = read_array_header(p, end);
  need(h.usize <= cap);
  const byte* d = p + h.hdr;
  switch (h.type) {
    case 0: memcpy(out, d, h.csize); break;
    case 1: untested(); decode_tans(d, h.csize, out, h.usize); break;
    case 2: decode_huffman(d, h.csize, out, h.usize, 1); break;
    case 3: untested(); decode_rle(d, h.csize, out, h.usize, depth); break;
    case 4: decode_huffman(d, h.csize, out, h.usize, 2); break;
    case 5: untested(); decode_recursive(d, h.csize, out, h.usize, depth); break;
    default: bad();
  }
  *got = h.usize;
  return h.hdr + h.csize;
}

// ---------------------------------------------------------------------------------------------
// LZ chunks.

uint32_t read_distance(MsbBits& r, uint32_t code) {
  if (code < 0xF0) {
    int n = (int)(code >> 4) + 4;
    uint32_t v = (1u << n) | r.get(n);
    return (v << 4) + (code & 0xF) - 248;
  }
  int n = (int)(code - 0xF0) + 4;
  uint32_t v = (1u << n) | r.get(n);
  return 0x7EFF00u + (v << 12) + r.get(12);
}

// Copies a match of mlen bytes from `from` (before o) to o. Chunks may write up to 15 bytes past the
// match, never past oend: later output overwrites them, and nothing reads them before that.
inline void copy_match(byte* o, const byte* from, size_t mlen, const byte* oend) {
  const size_t dist = (size_t)(o - from);
  size_t j = 0;
  if (dist >= 16) {
    for (; j < mlen && (size_t)(oend - o) - j >= 16; j += 16)
      _mm_storeu_si128((__m128i*)(o + j), _mm_loadu_si128((const __m128i*)(from + j)));
  } else if (dist >= 8) {
    for (; j < mlen && (size_t)(oend - o) - j >= 8; j += 8) memcpy(o + j, from + j, 8);
  }
  for (; j < mlen; j++) o[j] = from[j];
}

// Copies k literal bytes; lit has 16 readable bytes past k. Like copy_match, chunks may write past
// the run but never past oend.
inline void copy_literals(byte* o, const byte* lit, size_t k, const byte* oend) {
  size_t j = 0;
  for (; j < k && (size_t)(oend - o) - j >= 16; j += 16)
    _mm_storeu_si128((__m128i*)(o + j), _mm_loadu_si128((const __m128i*)(lit + j)));
  for (; j < k; j++) o[j] = lit[j];
}

// o[j] = lit[j] + o[j + last] for k bytes ("sub" literals); last <= -8; lit has 16 readable bytes
// past k. Short runs are done in one 8-byte step when the output has room.
inline void add_literals(byte* o, const byte* lit, size_t k, ptrdiff_t last, const byte* oend) {
  if (k <= 8 && (size_t)(oend - o) >= 8) {
    __m128i a = _mm_loadl_epi64((const __m128i*)lit);
    __m128i b = _mm_loadl_epi64((const __m128i*)(o + last));
    _mm_storel_epi64((__m128i*)o, _mm_add_epi8(a, b));
    return;
  }
  size_t j = 0;
  if (last <= -16) {
    for (; j + 16 <= k; j += 16) {
      __m128i a = _mm_loadu_si128((const __m128i*)(lit + j));
      __m128i b = _mm_loadu_si128((const __m128i*)(o + j + last));
      _mm_storeu_si128((__m128i*)(o + j), _mm_add_epi8(a, b));
    }
  }
  if (last <= -8) {
    for (; j + 8 <= k; j += 8) {
      __m128i a = _mm_loadl_epi64((const __m128i*)(lit + j));
      __m128i b = _mm_loadl_epi64((const __m128i*)(o + j + last));
      _mm_storel_epi64((__m128i*)(o + j), _mm_add_epi8(a, b));
    }
  }
  for (; j < k; j++) o[j] = (byte)(lit[j] + o[(ptrdiff_t)j + last]);
}

// Decodes one LZ chunk of `len` bytes at base[pos]. Matches may reach back to base[0].
void decode_lz_chunk(const byte* src, size_t n, byte* base, size_t pos, size_t len, bool delta_literals) {
  const byte* p = src;
  const byte* end = src + n;
  byte* o = base + pos;
  byte* oend = o + len;
  need(n >= 13);
  if (pos == 0) {  // the very first bytes are stored raw
    need(len >= 8);
    memcpy(o, p, 8);
    o += 8;
    p += 8;
  }
  size_t excess = 0;
  bool has_excess = false;
  if (*p & 0x80) {  // long lengths in a trailing substream of `excess` bytes
    has_excess = true;
    uint32_t f = *p++;
    need((f & 0x40) == 0);
    excess = f & 0x3F;
    if (excess > 0x1F) excess = 0x20 + ((excess & 0x1F) | (size_t)*p++ << 5);
  }

  // 16 spare bytes after the literals let short literal runs be copied in one 16-byte chunk
  std::vector<byte> lits(len + 16), cmds(len);
  size_t nlit = 0, ncmd = 0;
  p += decode_array(p, end, lits.data(), len, &nlit, 0);
  p += decode_array(p, end, cmds.data(), len, &ncmd, 0);
  need(end - p >= 3);
  int scale = 0;
  std::vector<byte> ocodes(ncmd), olow;
  size_t noff = 0;
  if (p[0] & 0x80) {  // offsets as (code, scaled) with an optional low-part array
    untested();
    scale = p[0] - 0x7F;
    p++;
    p += decode_array(p, end, ocodes.data(), ncmd, &noff, 0);
    if (scale != 1) {
      olow.resize(noff);
      size_t got = 0;
      p += decode_array(p, end, olow.data(), noff, &got, 0);
      need(got == noff);
    }
  } else {
    p += decode_array(p, end, ocodes.data(), ncmd, &noff, 0);
  }
  std::vector<byte> lcodes(len >> 2);
  size_t nlen = 0;
  p += decode_array(p, end, lcodes.data(), lcodes.size(), &nlen, 0);

  // Extra bits for the offsets: alternately a forward stream (A) and a backward one (B) over what is
  // left of the chunk. Long lengths are in the same streams, or with the excess flag in a trailing
  // byte substream of their own.
  need(excess <= (size_t)(end - p));
  size_t tail = (size_t)(end - p) - excess;
  MsbBits a(p, tail), b(p, tail, true);
  size_t nlong = 0;
  if (!has_excess) {
    int z = b.zeros();
    need(z <= 18);
    b.skip(z);
    nlong = b.get(z + 1) - 1;
  } else {
    for (size_t i = 0; i < nlen; i++) nlong += lcodes[i] == 255;
  }
  std::vector<int32_t> offs(noff);
  if (scale == 0) {
    size_t i = 0;
    for (; i + 2 <= noff; i += 2) {
      offs[i] = -(int32_t)read_distance(a, ocodes[i]);
      offs[i + 1] = -(int32_t)read_distance(b, ocodes[i + 1]);
    }
    if (i < noff) offs[i] = -(int32_t)read_distance(a, ocodes[i]);
  }
  for (size_t i = 0; scale != 0 && i < noff; i++) {
    MsbBits& r = (i & 1) ? b : a;
    uint32_t c = ocodes[i];
    {
      int s = (int)(c >> 3);
      need(s <= 26);
      uint32_t v = ((8u + (c & 7)) << s) | r.get(s);
      offs[i] = 8 - (int32_t)v;
      if (scale != 1) offs[i] = scale * offs[i] - olow[i];
    }
  }
  need(nlong <= nlen);
  std::vector<uint32_t> longs(nlong);
  // a long length: z zero bits, then z + 7 bits starting with the terminating one, minus 64
  auto read_long = [](MsbBits& r) -> uint32_t {
    int zz = r.zeros();
    need(zz <= 12);
    r.skip(zz);
    return r.get(zz + 7) - 64;
  };
  if (!has_excess) {
    for (size_t i = 0; i < nlong; i++) longs[i] = read_long((i & 1) ? b : a);
  } else {
    // same code in a forward and a backward stream over the trailing substream
    const byte* x = end - excess;
    MsbBits xa(x, excess), xb(x, excess, true);
    for (size_t i = 0; i < nlong; i++) longs[i] = read_long((i & 1) ? xb : xa);
    need(xa.bytes_used() + xb.bytes_used() == excess);
  }
  need(a.bytes_used() + b.bytes_used() == tail);
  std::vector<uint32_t> lens(nlen);
  size_t li = 0;
  for (size_t i = 0; i < nlen; i++) {
    uint32_t v = lcodes[i];
    if (v == 255) {
      need(li < nlong);
      v += longs[li++];
    }
    lens[i] = v + 3;
  }
  need(li == nlong);

  // execute the commands: literals, then a match from a recent or a new offset
  const byte* lit = lits.data();
  const byte* lit_end = lit + nlit;
  size_t oi = 0, lni = 0;
  int32_t recent[3] = {-8, -8, -8};
  int32_t last = -8;
  auto put_literals = [&](size_t k) {
    need(k <= (size_t)(lit_end - lit) && k <= (size_t)(oend - o));
    if (delta_literals) {
      need((size_t)(o - base) >= (size_t)-last);
      add_literals(o, lit, k, last, oend);
    } else {
      copy_literals(o, lit, k, oend);
    }
    o += k;
    lit += k;
  };
  for (size_t ci = 0; ci < ncmd; ci++) {
    uint32_t c = cmds[ci];
    size_t litlen = c & 3;
    uint32_t mcode = (c >> 2) & 0xF, which = c >> 6;
    if (litlen == 3) {
      need(lni < nlen);
      litlen = lens[lni++];
    }
    put_literals(litlen);
    int32_t off;
    if (which == 3) {
      need(oi < noff);
      off = offs[oi++];
      recent[2] = recent[1];
      recent[1] = recent[0];
    } else {
      off = recent[which];
      for (uint32_t k = which; k > 0; k--) recent[k] = recent[k - 1];
    }
    recent[0] = off;
    last = off;
    size_t mlen;
    if (mcode != 15) {
      mlen = mcode + 2;
    } else {
      need(lni < nlen);
      mlen = 14 + (size_t)lens[lni++];
    }
    need(off < 0 && (size_t)(-(int64_t)off) <= (size_t)(o - base));
    need(mlen <= (size_t)(oend - o));
    copy_match(o, o + off, mlen, oend);
    o += mlen;
  }
  need(oi == noff && lni == nlen);
  need((size_t)(oend - o) == (size_t)(lit_end - lit));
  put_literals((size_t)(oend - o));
}

// One NAPS half: LZ chunk, stored bytes or a bare entropy array.
void decode_half(const byte* src, size_t n, byte* base, size_t pos, size_t len, bool lz, bool delta) {
  if (n >= len) {
    need(n == len);
    memcpy(base + pos, src, len);
    return;
  }
  if (lz) {
    decode_lz_chunk(src, n, base, pos, len, delta);
    return;
  }
  size_t got = 0;
  need(decode_array(src, src + n, base + pos, len, &got, 0) == n && got == len);
}

}  // namespace

KrakenStatus kraken_decode_block(const uint8_t* payload, size_t payload_n, int flags, int first_chunk_comp,
                                 uint8_t* out, size_t out_n) {
  constexpr size_t kHalf = 0x20000;
  try {
    if (out_n <= kHalf) {
      decode_half(payload, payload_n, out, 0, out_n, (flags & 0x02) != 0, (flags & 0x01) != 0);
    } else {
      need(first_chunk_comp > 0 && (size_t)first_chunk_comp <= payload_n);
      size_t first = (size_t)first_chunk_comp;
      decode_half(payload, first, out, 0, kHalf, (flags & 0x02) != 0, (flags & 0x01) != 0);
      decode_half(payload + first, payload_n - first, out, kHalf, out_n - kHalf, (flags & 0x20) != 0,
                  (flags & 0x10) != 0);
    }
  } catch (const Unsupported&) {
    return KrakenStatus::UnsupportedEntropy;
  } catch (const Malformed&) {
    return KrakenStatus::Malformed;
  } catch (const std::bad_alloc&) {
    return KrakenStatus::Malformed;
  }
  return KrakenStatus::Success;
}

}  // namespace ps5
