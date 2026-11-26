// Kraken (newLZ) decoder for PS5 NAPS spans.
//
// SPDX-License-Identifier: GPL-3.0-or-later
// Line-by-line C++ translation of LibProsperoPkg's KrakenDecoder.cs (drakmor/LibProsperoPKG,
// branch feature/full-ppr-pkg-roundtrip), which is an index-based translation of the ooz
// decompressor. Array accesses are bounds-checked: corrupt input fails instead of crashing.
#include "kraken.h"

#include <cstring>
#include <vector>

namespace ps5 {

namespace {

using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;
using Buf = std::vector<u8>;

struct Bad {};  // thrown on out-of-range access (C# IndexOutOfRangeException)

constexpr int kChunkMax = 0x20000;
constexpr int kSeedSize = 8;

inline u8 ix(const Buf& b, long long i) {
  if (i < 0 || (size_t)i >= b.size()) throw Bad{};
  return b[(size_t)i];
}
inline u8& wx(Buf& b, long long i) {
  if (i < 0 || (size_t)i >= b.size()) throw Bad{};
  return b[(size_t)i];
}
inline u8 at0(const Buf& b, long long i) { return (i >= 0 && (size_t)i < b.size()) ? b[(size_t)i] : 0; }

inline int lzcnt(u32 x) {
  if (!x) return 32;
  int n = 0;
  while (!(x & 0x80000000u)) { x <<= 1; n++; }
  return n;
}
inline int tzcnt(u32 x) {
  if (!x) return 32;
  int n = 0;
  while (!(x & 1)) { x >>= 1; n++; }
  return n;
}
inline int Bsr(u32 x) { return x == 0 ? 0 : 31 - lzcnt(x); }
inline int Bsf(u32 x) { return x == 0 ? 0 : tzcnt(x); }
inline int Clz(u32 x) { return x == 0 ? 31 : lzcnt(x); }
inline u32 rotl(u32 x, int n) { n &= 31; return n ? (x << n) | (x >> (32 - n)) : x; }
// C# shifts mask the count to 5 bits; mirror that to stay faithful.
inline u32 shr(u32 x, int n) { return x >> (n & 31); }
inline u32 shl(u32 x, int n) { return x << (n & 31); }

u32 ReadLE32(const Buf& b, long long off) {
  u32 r = 0;
  for (int i = 0; i < 4; i++)
    if (off + i >= 0 && (size_t)(off + i) < b.size()) r |= (u32)b[(size_t)(off + i)] << (8 * i);
  return r;
}
u64 ReadLE64(const Buf& b, long long off) {
  u64 r = 0;
  for (int i = 0; i < 8; i++)
    if (off + i >= 0 && (size_t)(off + i) < b.size()) r |= (u64)b[(size_t)(off + i)] << (8 * i);
  return r;
}
void WriteLE32(Buf& b, long long off, u32 v) {
  for (int i = 0; i < 4; i++)
    if (off + i >= 0 && (size_t)(off + i) < b.size()) b[(size_t)(off + i)] = (u8)(v >> (8 * i));
}
void WriteLE64(Buf& b, long long off, u64 v) {
  for (int i = 0; i < 8; i++)
    if (off + i >= 0 && (size_t)(off + i) < b.size()) b[(size_t)(off + i)] = (u8)(v >> (8 * i));
}
inline u32 BSwap32(u32 v) { return (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24); }
inline u64 BSwap64(u64 v) { return ((u64)BSwap32((u32)v) << 32) | BSwap32((u32)(v >> 32)); }

// ---------------- MSB-first bit reader, forward / backward ----------------
struct RefBitReader {
  const Buf* B = nullptr;
  int P = 0;
  int Bound = 0;  // forward: high bound (exclusive); backward: low bound (inclusive)
  u32 Bits = 0;
  int BitPos = 24;
  bool bwd = false;

  static RefBitReader Forward(const Buf& b, int start, int end) {
    RefBitReader r;
    r.B = &b; r.P = start; r.Bound = end; r.Bits = 0; r.BitPos = 24; r.bwd = false;
    r.RefillF();
    return r;
  }
  static RefBitReader Backward(const Buf& b, int low, int high) {
    RefBitReader r;
    r.B = &b; r.P = high; r.Bound = low; r.Bits = 0; r.BitPos = 24; r.bwd = true;
    r.RefillB();
    return r;
  }
  void Refill() { if (bwd) RefillB(); else RefillF(); }
  void RefillF() {
    while (BitPos > 0) {
      Bits |= shl((u32)(P < Bound ? ix(*B, P) : 0), BitPos);
      BitPos -= 8;
      P++;
    }
  }
  void RefillB() {
    while (BitPos > 0) {
      P--;
      Bits |= shl((u32)(P >= Bound ? ix(*B, P) : 0), BitPos);
      BitPos -= 8;
    }
  }
  int ReadBit() {
    Refill();
    int r = (int)(Bits >> 31);
    Bits <<= 1; BitPos += 1;
    return r;
  }
  int ReadBitNoRefill() {
    int r = (int)(Bits >> 31);
    Bits <<= 1; BitPos += 1;
    return r;
  }
  u32 ReadBitsNoRefill(int n) {
    u32 r = shr(Bits, 32 - n);
    Bits = shl(Bits, n); BitPos += n;
    return r;
  }
  u32 ReadBitsNoRefillZero(int n) {
    u32 r = shr(Bits >> 1, 31 - n);
    Bits = shl(Bits, n); BitPos += n;
    return r;
  }
  int ReadFluff(int numSymbols) {
    if (numSymbols == 256) return 0;
    int x = 257 - numSymbols;
    if (x > numSymbols) x = numSymbols;
    x *= 2;
    int y = Bsr((u32)(x - 1)) + 1;
    u32 v = shr(Bits, 32 - y);
    u32 z = (u32)((1 << y) - x);
    if ((v >> 1) >= z) {
      Bits = shl(Bits, y); BitPos += y;
      return (int)(v - z);
    }
    Bits = shl(Bits, y - 1); BitPos += (y - 1);
    return (int)(v >> 1);
  }
  u32 ReadMoreThan24Bits(int n) {
    u32 rv;
    if (n <= 24) rv = ReadBitsNoRefillZero(n);
    else { rv = shl(ReadBitsNoRefill(24), n - 24); RefillF(); rv += ReadBitsNoRefill(n - 24); }
    RefillF();
    return rv;
  }
  u32 ReadMoreThan24BitsB(int n) {
    u32 rv;
    if (n <= 24) rv = ReadBitsNoRefillZero(n);
    else { rv = shl(ReadBitsNoRefill(24), n - 24); RefillB(); rv += ReadBitsNoRefill(n - 24); }
    RefillB();
    return rv;
  }
  u32 ReadDistanceImpl(u32 v, bool back) {
    u32 w, m, rv;
    int n;
    if (v < 0xF0) {
      n = (int)(v >> 4) + 4;
      w = rotl(Bits | 1, n);
      BitPos += n;
      m = shl(2u, n) - 1;
      Bits = w & ~m;
      rv = ((w & m) << 4) + (v & 0xF) - 248;
    } else {
      n = (int)(v - 0xF0) + 4;
      w = rotl(Bits | 1, n);
      BitPos += n;
      m = shl(2u, n) - 1;
      Bits = w & ~m;
      rv = 8322816 + ((w & m) << 12);
      if (back) RefillB(); else RefillF();
      rv += Bits >> 20;
      BitPos += 12;
      Bits <<= 12;
    }
    if (back) RefillB(); else RefillF();
    return rv;
  }
  u32 ReadDistance(u32 v) { return ReadDistanceImpl(v, false); }
  u32 ReadDistanceB(u32 v) { return ReadDistanceImpl(v, true); }
  bool ReadLengthImpl(u32& v, bool back) {
    v = 0;
    int n = 31 - Bsr(Bits);
    if (n > 12) return false;
    BitPos += n; Bits = shl(Bits, n);
    if (back) RefillB(); else RefillF();
    n += 7;
    BitPos += n;
    v = shr(Bits, 32 - n) - 64;
    Bits = shl(Bits, n);
    if (back) RefillB(); else RefillF();
    return true;
  }
  bool ReadLength(u32& v) { return ReadLengthImpl(v, false); }
  bool ReadLengthB(u32& v) { return ReadLengthImpl(v, true); }
};

struct RefBitReader2 { const Buf* B; int P; int PEnd; int BitPos; };

const u32 kCodePrefixOrg[12] = {0x0, 0x0, 0x2, 0x6, 0xE, 0x1E, 0x3E, 0x7E, 0xFE, 0x1FE, 0x2FE, 0x3FE};

const u32 kRiceVal[256] = {
    0x80000000, 0x00000007, 0x10000006, 0x00000006, 0x20000005, 0x00000105, 0x10000005, 0x00000005,
    0x30000004, 0x00000204, 0x10000104, 0x00000104, 0x20000004, 0x00010004, 0x10000004, 0x00000004,
    0x40000003, 0x00000303, 0x10000203, 0x00000203, 0x20000103, 0x00010103, 0x10000103, 0x00000103,
    0x30000003, 0x00020003, 0x10010003, 0x00010003, 0x20000003, 0x01000003, 0x10000003, 0x00000003,
    0x50000002, 0x00000402, 0x10000302, 0x00000302, 0x20000202, 0x00010202, 0x10000202, 0x00000202,
    0x30000102, 0x00020102, 0x10010102, 0x00010102, 0x20000102, 0x01000102, 0x10000102, 0x00000102,
    0x40000002, 0x00030002, 0x10020002, 0x00020002, 0x20010002, 0x01010002, 0x10010002, 0x00010002,
    0x30000002, 0x02000002, 0x11000002, 0x01000002, 0x20000002, 0x00000012, 0x10000002, 0x00000002,
    0x60000001, 0x00000501, 0x10000401, 0x00000401, 0x20000301, 0x00010301, 0x10000301, 0x00000301,
    0x30000201, 0x00020201, 0x10010201, 0x00010201, 0x20000201, 0x01000201, 0x10000201, 0x00000201,
    0x40000101, 0x00030101, 0x10020101, 0x00020101, 0x20010101, 0x01010101, 0x10010101, 0x00010101,
    0x30000101, 0x02000101, 0x11000101, 0x01000101, 0x20000101, 0x00000111, 0x10000101, 0x00000101,
    0x50000001, 0x00040001, 0x10030001, 0x00030001, 0x20020001, 0x01020001, 0x10020001, 0x00020001,
    0x30010001, 0x02010001, 0x11010001, 0x01010001, 0x20010001, 0x00010011, 0x10010001, 0x00010001,
    0x40000001, 0x03000001, 0x12000001, 0x02000001, 0x21000001, 0x01000011, 0x11000001, 0x01000001,
    0x30000001, 0x00000021, 0x10000011, 0x00000011, 0x20000001, 0x00001001, 0x10000001, 0x00000001,
    0x70000000, 0x00000600, 0x10000500, 0x00000500, 0x20000400, 0x00010400, 0x10000400, 0x00000400,
    0x30000300, 0x00020300, 0x10010300, 0x00010300, 0x20000300, 0x01000300, 0x10000300, 0x00000300,
    0x40000200, 0x00030200, 0x10020200, 0x00020200, 0x20010200, 0x01010200, 0x10010200, 0x00010200,
    0x30000200, 0x02000200, 0x11000200, 0x01000200, 0x20000200, 0x00000210, 0x10000200, 0x00000200,
    0x50000100, 0x00040100, 0x10030100, 0x00030100, 0x20020100, 0x01020100, 0x10020100, 0x00020100,
    0x30010100, 0x02010100, 0x11010100, 0x01010100, 0x20010100, 0x00010110, 0x10010100, 0x00010100,
    0x40000100, 0x03000100, 0x12000100, 0x02000100, 0x21000100, 0x01000110, 0x11000100, 0x01000100,
    0x30000100, 0x00000120, 0x10000110, 0x00000110, 0x20000100, 0x00001100, 0x10000100, 0x00000100,
    0x60000000, 0x00050000, 0x10040000, 0x00040000, 0x20030000, 0x01030000, 0x10030000, 0x00030000,
    0x30020000, 0x02020000, 0x11020000, 0x01020000, 0x20020000, 0x00020010, 0x10020000, 0x00020000,
    0x40010000, 0x03010000, 0x12010000, 0x02010000, 0x21010000, 0x01010010, 0x11010000, 0x01010000,
    0x30010000, 0x00010020, 0x10010010, 0x00010010, 0x20010000, 0x00011000, 0x10010000, 0x00010000,
    0x50000000, 0x04000000, 0x13000000, 0x03000000, 0x22000000, 0x02000010, 0x12000000, 0x02000000,
    0x31000000, 0x01000020, 0x11000010, 0x01000010, 0x21000000, 0x01001000, 0x11000000, 0x01000000,
    0x40000000, 0x00000030, 0x10000020, 0x00000020, 0x20000010, 0x00001010, 0x10000010, 0x00000010,
    0x30000000, 0x00002000, 0x10001000, 0x00001000, 0x20000000, 0x00100000, 0x10000000, 0x00000000,
};
const u8 kRiceLen[256] = {
    0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4, 1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5,
    1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5, 2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
    1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5, 2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
    2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6, 3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7,
    1, 2, 2, 3, 2, 3, 3, 4, 2, 3, 3, 4, 3, 4, 4, 5, 2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6,
    2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6, 3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7,
    2, 3, 3, 4, 3, 4, 4, 5, 3, 4, 4, 5, 4, 5, 5, 6, 3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7,
    3, 4, 4, 5, 4, 5, 5, 6, 4, 5, 5, 6, 5, 6, 6, 7, 4, 5, 5, 6, 5, 6, 6, 7, 5, 6, 6, 7, 6, 7, 7, 8,
};

// ---------------- Huffman ----------------
struct NewHuffLut {
  Buf Bits2Len = Buf(2048 + 16);
  Buf Bits2Sym = Buf(2048 + 16);
};

void FillByte(Buf& dst, int off, u8 v, int n) {
  for (int i = 0; i < n; i++) wx(dst, off + i) = v;
}

bool HuffMakeLut(const u32* prefixOrg, const u32* prefixCur, NewHuffLut& lut, const Buf& syms) {
  u32 currslot = 0;
  for (u32 i = 1; i < 11; i++) {
    u32 start = prefixOrg[i];
    u32 count = prefixCur[i] - start;
    if (count != 0) {
      u32 stepsize = 1u << (11 - i);
      u32 numToSet = count << (11 - i);
      if (currslot + numToSet > 2048) return false;
      FillByte(lut.Bits2Len, (int)currslot, (u8)i, (int)numToSet);
      int p = (int)currslot;
      for (u32 j = 0; j != count; j++, p += (int)stepsize) FillByte(lut.Bits2Sym, p, ix(syms, start + j), (int)stepsize);
      currslot += numToSet;
    }
  }
  if (prefixCur[11] - prefixOrg[11] != 0) {
    u32 numToSet = prefixCur[11] - prefixOrg[11];
    if (currslot + numToSet > 2048) return false;
    FillByte(lut.Bits2Len, (int)currslot, 11, (int)numToSet);
    for (u32 k = 0; k < numToSet; k++) wx(lut.Bits2Sym, currslot + k) = ix(syms, prefixOrg[11] + k);
    currslot += numToSet;
  }
  return currslot == 2048;
}

int Reverse11(int v) {
  int r = 0;
  for (int k = 0; k < 11; k++) { r = (r << 1) | (v & 1); v >>= 1; }
  return r;
}
void ReverseBitsArray2048(const Buf& in, Buf& out) {
  for (int i = 0; i < 2048; i++) out[(size_t)i] = in[(size_t)Reverse11(i)];
}

int HuffReadCodeLengthsOld(RefBitReader& bits, Buf& syms, u32* codePrefix) {
  if (bits.ReadBitNoRefill() != 0) {
    int sym = 0, codelen, numSymbols = 0;
    int avgBitsX4 = 32;
    int forcedBits = (int)bits.ReadBitsNoRefill(2);
    u32 thres = shl(1u, 31 - (int)(20u >> forcedBits));
    int n;
    bool skip = bits.ReadBit() != 0;
    while (true) {
      if (!skip) {
        if ((bits.Bits & 0xFF000000) == 0) return -1;
        sym += (int)bits.ReadBitsNoRefill(2 * (Clz(bits.Bits) + 1)) - 2 + 1;
        if (sym >= 256) break;
      }
      skip = false;
      bits.Refill();
      if ((bits.Bits & 0xFF000000) == 0) return -1;
      n = (int)bits.ReadBitsNoRefill(2 * (Clz(bits.Bits) + 1)) - 2 + 1;
      if (sym + n > 256) return -1;
      bits.Refill();
      numSymbols += n;
      do {
        if (bits.Bits < thres) return -1;
        int lz = Clz(bits.Bits);
        int v = (int)bits.ReadBitsNoRefill(lz + forcedBits + 1) + ((lz - 1) << forcedBits);
        codelen = (-(v & 1) ^ (v >> 1)) + ((avgBitsX4 + 2) >> 2);
        if (codelen < 1 || codelen > 11) return -1;
        avgBitsX4 = codelen + ((3 * avgBitsX4 + 2) >> 2);
        bits.Refill();
        wx(syms, codePrefix[codelen]++) = (u8)sym++;
      } while (--n != 0);
      if (sym == 256) break;
    }
    return (sym == 256 && numSymbols >= 2) ? numSymbols : -1;
  }
  int numSymbols = (int)bits.ReadBitsNoRefill(8);
  if (numSymbols == 0) return -1;
  if (numSymbols == 1) {
    wx(syms, 0) = (u8)bits.ReadBitsNoRefill(8);
  } else {
    int codelenBits = (int)bits.ReadBitsNoRefill(3);
    if (codelenBits > 4) return -1;
    for (int i = 0; i < numSymbols; i++) {
      bits.Refill();
      int sym = (int)bits.ReadBitsNoRefill(8);
      int codelen = (int)bits.ReadBitsNoRefillZero(codelenBits) + 1;
      if (codelen > 11) return -1;
      wx(syms, codePrefix[codelen]++) = (u8)sym;
    }
  }
  return numSymbols;
}

bool DecodeGolombRiceLengths(Buf& dst, int size, RefBitReader2& br) {
  int p = br.P, pEnd = br.PEnd;
  int dstPos = 0, dstEnd = size;
  if (p >= pEnd) return false;
  int count = -br.BitPos;
  u32 v = (u32)(at0(*br.B, p++) & (255 >> br.BitPos));
  for (;;) {
    if (v == 0) {
      count += 8;
    } else {
      u32 x = kRiceVal[v];
      u32 lo = (u32)count + (x & 0x0F0F0F0F);
      WriteLE32(dst, dstPos, lo);
      WriteLE32(dst, dstPos + 4, (x >> 4) & 0x0F0F0F0F);
      dstPos += kRiceLen[v];
      if (dstPos >= dstEnd) break;
      count = (int)(x >> 28);
    }
    if (p >= pEnd) return false;
    v = at0(*br.B, p++);
  }
  if (dstPos > dstEnd) {
    int nn = dstPos - dstEnd;
    do { v &= v - 1; } while (--nn != 0);
  }
  int bitpos = 0;
  if ((v & 1) == 0) {
    p--;
    int q = Bsf(v);
    bitpos = 8 - q;
  }
  br.P = p;
  br.BitPos = bitpos;
  return true;
}

bool DecodeGolombRiceBits(Buf& dst, int size, int bitcount, RefBitReader2& br) {
  if (bitcount == 0) return true;
  int dstPos = 0, dstEnd = size;
  int p = br.P;
  int bitpos = br.BitPos;
  int bitsRequired = bitpos + bitcount * size;
  int bytesRequired = (bitsRequired + 7) >> 3;
  if (bytesRequired > br.PEnd - p) return false;
  br.P = p + (bitsRequired >> 3);
  br.BitPos = bitsRequired & 7;
  u64 bak = ReadLE64(dst, dstEnd);
  const Buf& B = *br.B;
  if (bitcount == 1) {
    do {
      u64 bits = (u8)(BSwap32(ReadLE32(B, p)) >> (24 - bitpos));
      p += 1;
      bits = (bits | (bits << 28)) & 0xF0000000FULL;
      bits = (bits | (bits << 14)) & 0x3000300030003ULL;
      bits = (bits | (bits << 7)) & 0x0101010101010101ULL;
      u64 cur = ReadLE64(dst, dstPos);
      WriteLE64(dst, dstPos, cur * 2 + BSwap64(bits));
      dstPos += 8;
    } while (dstPos < dstEnd);
  } else if (bitcount == 2) {
    do {
      u64 bits = (uint16_t)(BSwap32(ReadLE32(B, p)) >> (16 - bitpos));
      p += 2;
      bits = (bits | (bits << 24)) & 0xFF000000FFULL;
      bits = (bits | (bits << 12)) & 0xF000F000F000FULL;
      bits = (bits | (bits << 6)) & 0x0303030303030303ULL;
      u64 cur = ReadLE64(dst, dstPos);
      WriteLE64(dst, dstPos, cur * 4 + BSwap64(bits));
      dstPos += 8;
    } while (dstPos < dstEnd);
  } else {
    do {
      u64 bits = (u64)((BSwap32(ReadLE32(B, p)) >> (8 - bitpos)) & 0xFFFFFF);
      p += 3;
      bits = (bits | (bits << 20)) & 0xFFF00000FFFULL;
      bits = (bits | (bits << 10)) & 0x3F003F003F003FULL;
      bits = (bits | (bits << 5)) & 0x0707070707070707ULL;
      u64 cur = ReadLE64(dst, dstPos);
      WriteLE64(dst, dstPos, cur * 8 + BSwap64(bits));
      dstPos += 8;
    } while (dstPos < dstEnd);
  }
  WriteLE64(dst, dstEnd, bak);
  return true;
}

struct HuffRange { int Symbol = 0; int Num = 0; };

int HuffConvertToRanges(HuffRange* range, int numSymbols, int p, const Buf& symlen, int symlenOff, RefBitReader& bits) {
  int numRanges = p >> 1, v, symIdx = 0;
  if (numRanges >= 127) return -1;
  if ((p & 1) != 0) {
    bits.Refill();
    v = ix(symlen, symlenOff++);
    if (v >= 8) return -1;
    symIdx = (int)bits.ReadBitsNoRefill(v + 1) + (1 << (v + 1)) - 1;
  }
  int symsUsed = 0;
  for (int i = 0; i < numRanges; i++) {
    bits.Refill();
    v = ix(symlen, symlenOff);
    if (v >= 9) return -1;
    int num = (int)bits.ReadBitsNoRefillZero(v) + (1 << v);
    v = ix(symlen, symlenOff + 1);
    if (v >= 8) return -1;
    int space = (int)bits.ReadBitsNoRefill(v + 1) + (1 << (v + 1)) - 1;
    range[i].Symbol = symIdx;
    range[i].Num = num;
    symsUsed += num;
    symIdx += num + space;
    symlenOff += 2;
  }
  if (symIdx >= 256 || symsUsed >= numSymbols || symIdx + numSymbols - symsUsed > 256) return -1;
  range[numRanges].Symbol = symIdx;
  range[numRanges].Num = numSymbols - symsUsed;
  return numRanges + 1;
}

int HuffReadCodeLengthsNew(RefBitReader& bits, Buf& syms, u32* codePrefix) {
  int forcedBits = (int)bits.ReadBitsNoRefill(2);
  int numSymbols = (int)bits.ReadBitsNoRefill(8) + 1;
  int fluff = bits.ReadFluff(numSymbols);
  Buf codeLen(512 + 16);
  RefBitReader2 br2{bits.B, bits.P - ((24 - bits.BitPos + 7) >> 3), bits.Bound, (bits.BitPos - 24) & 7};
  if (!DecodeGolombRiceLengths(codeLen, numSymbols + fluff, br2)) return -1;
  for (int z = 0; z < 16; z++) wx(codeLen, numSymbols + fluff + z) = 0;
  if (!DecodeGolombRiceBits(codeLen, numSymbols, forcedBits, br2)) return -1;
  bits.BitPos = 24;
  bits.P = br2.P;
  bits.Bits = 0;
  bits.Refill();
  bits.Bits = shl(bits.Bits, br2.BitPos);
  bits.BitPos += br2.BitPos;
  u32 runningSum = 0x1e;
  for (int i = 0; i < numSymbols; i++) {
    int v = codeLen[(size_t)i];
    v = -(v & 1) ^ (v >> 1);
    int cl = v + (int)(runningSum >> 2) + 1;
    if (cl < 1 || cl > 11) return -1;
    codeLen[(size_t)i] = (u8)cl;
    runningSum = (u32)((int)runningSum + v);
  }
  HuffRange range[128];
  int ranges = HuffConvertToRanges(range, numSymbols, fluff, codeLen, numSymbols, bits);
  if (ranges <= 0) return -1;
  int cp = 0;
  for (int i = 0; i < ranges; i++) {
    int sym = range[i].Symbol;
    int nn = range[i].Num;
    do {
      wx(syms, codePrefix[ix(codeLen, cp++)]++) = (u8)sym++;
    } while (--nn != 0);
  }
  return numSymbols;
}

struct HuffReader {
  const Buf* B;
  Buf* Out;
  int Src = 0, SrcEnd = 0, SrcMid = 0, SrcMidOrg = 0;
  u32 SrcBits = 0, SrcMidBits = 0, SrcEndBits = 0;
  int SrcBitpos = 0, SrcMidBitpos = 0, SrcEndBitpos = 0;
  int OutOff = 0, OutEnd = 0;
};

bool DecodeBytesCore(HuffReader& hr, const NewHuffLut& lut) {
  const Buf& B = *hr.B;
  Buf& outp = *hr.Out;
  const Buf& b2len = lut.Bits2Len;
  const Buf& b2sym = lut.Bits2Sym;
  int src = hr.Src;
  u32 srcBits = hr.SrcBits;
  int srcBitpos = hr.SrcBitpos;
  int srcMid = hr.SrcMid;
  u32 srcMidBits = hr.SrcMidBits;
  int srcMidBitpos = hr.SrcMidBitpos;
  int srcEnd = hr.SrcEnd;
  u32 srcEndBits = hr.SrcEndBits;
  int srcEndBitpos = hr.SrcEndBitpos;
  int dst = hr.OutOff;
  int dstEnd = hr.OutEnd;
  if (src > srcMid) return false;
  int k, n;
  for (;;) {
    if (dst >= dstEnd) break;
    if (srcMid - src <= 1) {
      if (srcMid - src == 1) srcBits |= shl((u32)ix(B, src), srcBitpos);
    } else {
      srcBits |= shl((u32)(ix(B, src) | (ix(B, src + 1) << 8)), srcBitpos);
    }
    k = (int)(srcBits & 0x7FF);
    n = b2len[(size_t)k];
    srcBitpos -= n;
    srcBits = shr(srcBits, n);
    wx(outp, dst++) = b2sym[(size_t)k];
    src += (7 - srcBitpos) >> 3;
    srcBitpos &= 7;
    if (dst < dstEnd) {
      if (srcEnd - srcMid <= 1) {
        if (srcEnd - srcMid == 1) {
          srcEndBits |= shl((u32)ix(B, srcMid), srcEndBitpos);
          srcMidBits |= shl((u32)ix(B, srcMid), srcMidBitpos);
        }
      } else {
        u32 vv = (u32)(ix(B, srcEnd - 2) | (ix(B, srcEnd - 1) << 8));
        srcEndBits |= shl((((vv >> 8) | (vv << 8)) & 0xFFFF), srcEndBitpos);
        srcMidBits |= shl((u32)(ix(B, srcMid) | (ix(B, srcMid + 1) << 8)), srcMidBitpos);
      }
      k = (int)(srcEndBits & 0x7FF);
      n = b2len[(size_t)k];
      wx(outp, dst++) = b2sym[(size_t)k];
      srcEndBitpos -= n;
      srcEndBits = shr(srcEndBits, n);
      srcEnd -= (7 - srcEndBitpos) >> 3;
      srcEndBitpos &= 7;
      if (dst < dstEnd) {
        k = (int)(srcMidBits & 0x7FF);
        n = b2len[(size_t)k];
        wx(outp, dst++) = b2sym[(size_t)k];
        srcMidBitpos -= n;
        srcMidBits = shr(srcMidBits, n);
        srcMid += (7 - srcMidBitpos) >> 3;
        srcMidBitpos &= 7;
      }
    }
    if (src > srcMid || srcMid > srcEnd) return false;
  }
  if (src != hr.SrcMidOrg || srcEnd != srcMid) return false;
  return true;
}

int DecodeBytesType12(const Buf& src, int srcStart, int srcSize, Buf& output, int outputSize, int type) {
  int srcEnd = srcStart + srcSize;
  auto bits = RefBitReader::Forward(src, srcStart, srcEnd);
  u32 codePrefix[12];
  memcpy(codePrefix, kCodePrefixOrg, sizeof codePrefix);
  Buf syms(1280);
  int numSyms;
  if (bits.ReadBitNoRefill() == 0) numSyms = HuffReadCodeLengthsOld(bits, syms, codePrefix);
  else if (bits.ReadBitNoRefill() == 0) numSyms = HuffReadCodeLengthsNew(bits, syms, codePrefix);
  else return -1;
  if (numSyms < 1) return -1;
  int sp = bits.P - ((24 - bits.BitPos) / 8);
  if (numSyms == 1) {
    u8 fill = syms[0];
    for (int i = 0; i < outputSize; i++) output[(size_t)i] = fill;
    return srcSize;
  }
  NewHuffLut lut;
  if (!HuffMakeLut(kCodePrefixOrg, codePrefix, lut, syms)) return -1;
  NewHuffLut rev;
  ReverseBitsArray2048(lut.Bits2Len, rev.Bits2Len);
  ReverseBitsArray2048(lut.Bits2Sym, rev.Bits2Sym);
  if (type == 1) {
    if (sp + 3 > srcEnd) return -1;
    int splitMid = ix(src, sp) | (ix(src, sp + 1) << 8);
    sp += 2;
    HuffReader hr{&src, &output};
    hr.OutOff = 0; hr.OutEnd = outputSize;
    hr.Src = sp; hr.SrcEnd = srcEnd;
    hr.SrcMidOrg = hr.SrcMid = sp + splitMid;
    if (!DecodeBytesCore(hr, rev)) return -1;
  } else {
    if (sp + 6 > srcEnd) return -1;
    int halfOut = (outputSize + 1) >> 1;
    int splitMid = ix(src, sp) | (ix(src, sp + 1) << 8) | (ix(src, sp + 2) << 16);
    sp += 3;
    if (splitMid > srcEnd - sp) return -1;
    int srcMid = sp + splitMid;
    int splitLeft = ix(src, sp) | (ix(src, sp + 1) << 8);
    sp += 2;
    if (srcMid - sp < splitLeft + 2 || srcEnd - srcMid < 3) return -1;
    int splitRight = ix(src, srcMid) | (ix(src, srcMid + 1) << 8);
    if (srcEnd - (srcMid + 2) < splitRight + 2) return -1;
    HuffReader hr1{&src, &output};
    hr1.OutOff = 0; hr1.OutEnd = halfOut;
    hr1.Src = sp; hr1.SrcEnd = srcMid;
    hr1.SrcMidOrg = hr1.SrcMid = sp + splitLeft;
    if (!DecodeBytesCore(hr1, rev)) return -1;
    HuffReader hr2{&src, &output};
    hr2.OutOff = halfOut; hr2.OutEnd = outputSize;
    hr2.Src = srcMid + 2; hr2.SrcEnd = srcEnd;
    hr2.SrcMidOrg = hr2.SrcMid = srcMid + 2 + splitRight;
    if (!DecodeBytesCore(hr2, rev)) return -1;
  }
  return srcSize;
}

// Returns srcUsed, -1 malformed, -2 unsupported entropy type.
int DecodeBytes(const Buf& src, int sp, int srcEnd, int outputCap, Buf& output, int& decodedSize) {
  output.clear();
  decodedSize = 0;
  int srcOrg = sp;
  if (srcEnd - sp < 2) return -1;
  int chunkType = (ix(src, sp) >> 4) & 0x7;
  int srcSize, dstSize;
  if (chunkType == 0) {
    if (ix(src, sp) >= 0x80) {
      srcSize = ((ix(src, sp) << 8) | ix(src, sp + 1)) & 0xFFF;
      sp += 2;
    } else {
      if (srcEnd - sp < 3) return -1;
      srcSize = (ix(src, sp) << 16) | (ix(src, sp + 1) << 8) | ix(src, sp + 2);
      if ((srcSize & ~0x3FFFF) != 0) return -1;
      sp += 3;
    }
    if (srcSize > outputCap || srcEnd - sp < srcSize) return -1;
    output.assign(src.begin() + sp, src.begin() + sp + srcSize);
    decodedSize = srcSize;
    return sp + srcSize - srcOrg;
  }
  if (ix(src, sp) >= 0x80) {
    if (srcEnd - sp < 3) return -1;
    u32 bits = (u32)((ix(src, sp) << 16) | (ix(src, sp + 1) << 8) | ix(src, sp + 2));
    srcSize = (int)(bits & 0x3FF);
    dstSize = (int)(srcSize + ((bits >> 10) & 0x3FF) + 1);
    sp += 3;
  } else {
    if (srcEnd - sp < 5) return -1;
    u32 bits = ((u32)ix(src, sp + 1) << 24) | ((u32)ix(src, sp + 2) << 16) | ((u32)ix(src, sp + 3) << 8) | ix(src, sp + 4);
    srcSize = (int)(bits & 0x3FFFF);
    dstSize = (int)((((bits >> 18) | ((u32)ix(src, sp) << 14)) & 0x3FFFF) + 1);
    if (srcSize >= dstSize) return -1;
    sp += 5;
  }
  if (srcEnd - sp < srcSize || dstSize > outputCap) return -1;
  output.assign((size_t)dstSize, 0);
  int used;
  switch (chunkType) {
    case 2:
    case 4: used = DecodeBytesType12(src, sp, srcSize, output, dstSize, chunkType >> 1); break;
    default: return -2;  // TANS / RLE / recursive: not used by NAPS spans seen so far
  }
  if (used != srcSize) return -1;
  decodedSize = dstSize;
  return sp + srcSize - srcOrg;
}

struct LzTable {
  Buf LitStream;
  int LitStreamSize = 0;
  Buf CmdStream;
  int CmdStreamSize = 0;
  std::vector<int> OffsStream;
  int OffsStreamSize = 0;
  std::vector<int> LenStream;
  int LenStreamSize = 0;
};

bool UnpackOffsets(const Buf& src, int bsBegin, int bsEnd, bool excessFlag, int excessCount, const Buf& packedOffs,
                   int offsCount, int offsScaling, const Buf& packedOffsExtra, const Buf& packedLitLen, int lenCount,
                   std::vector<int>& offsStream, std::vector<int>& lenStream) {
  auto a = RefBitReader::Forward(src, bsBegin, bsEnd);
  auto b = RefBitReader::Backward(src, bsBegin, bsEnd);
  int u32LenStreamSize = 0;
  if (!excessFlag) {
    if (b.Bits < 0x2000) return false;
    int nn = 31 - Bsr(b.Bits);
    b.BitPos += nn; b.Bits = shl(b.Bits, nn); b.RefillB();
    nn++;
    u32LenStreamSize = (int)(shr(b.Bits, 32 - nn) - 1);
    b.BitPos += nn; b.Bits = shl(b.Bits, nn); b.RefillB();
  } else {
    for (int q = 0; q < lenCount; q++)
      if (packedLitLen[(size_t)q] == 255) u32LenStreamSize++;
  }
  if (offsScaling == 0) {
    int i = 0;
    while (i < offsCount) {
      offsStream[(size_t)i] = -(int)a.ReadDistance(packedOffs[(size_t)i]); i++;
      if (i >= offsCount) break;
      offsStream[(size_t)i] = -(int)b.ReadDistanceB(packedOffs[(size_t)i]); i++;
    }
  } else {
    int i = 0;
    while (i < offsCount) {
      u32 cmd = packedOffs[(size_t)i];
      if ((cmd >> 3) > 26) return false;
      u32 off = shl(8u + (cmd & 7), (int)(cmd >> 3)) | a.ReadMoreThan24Bits((int)(cmd >> 3));
      offsStream[(size_t)i] = 8 - (int)off; i++;
      if (i >= offsCount) break;
      cmd = packedOffs[(size_t)i];
      if ((cmd >> 3) > 26) return false;
      off = shl(8u + (cmd & 7), (int)(cmd >> 3)) | b.ReadMoreThan24BitsB((int)(cmd >> 3));
      offsStream[(size_t)i] = 8 - (int)off; i++;
    }
    if (offsScaling != 1)
      for (int k = 0; k < offsCount; k++)
        offsStream[(size_t)k] = (int8_t)ix(packedOffsExtra, k) - offsStream[(size_t)k] * offsScaling;
  }
  if (u32LenStreamSize > 512) return false;
  std::vector<u32> u32s((size_t)u32LenStreamSize);
  if (excessFlag) {
    auto ea = RefBitReader::Forward(src, bsEnd, bsEnd + excessCount);
    auto eb = RefBitReader::Backward(src, bsEnd, bsEnd + excessCount);
    int i = 0;
    for (; i + 1 < u32LenStreamSize; i += 2) {
      if (!ea.ReadLength(u32s[(size_t)i])) return false;
      if (!eb.ReadLengthB(u32s[(size_t)i + 1])) return false;
    }
    if (i < u32LenStreamSize && !ea.ReadLength(u32s[(size_t)i])) return false;
  } else {
    int i = 0;
    for (; i + 1 < u32LenStreamSize; i += 2) {
      if (!a.ReadLength(u32s[(size_t)i])) return false;
      if (!b.ReadLengthB(u32s[(size_t)i + 1])) return false;
    }
    if (i < u32LenStreamSize && !a.ReadLength(u32s[(size_t)i])) return false;
  }
  int aSeam = a.P - ((24 - a.BitPos) >> 3);
  int bSeam = b.P + ((24 - b.BitPos) >> 3);
  if (aSeam != bSeam && !excessFlag) return false;
  int u = 0;
  for (int i = 0; i < lenCount; i++) {
    u32 v = packedLitLen[(size_t)i];
    if (v == 255) {
      if (u >= u32LenStreamSize) return false;
      v = u32s[(size_t)u++] + 255;
    }
    lenStream[(size_t)i] = (int)v + 3;
  }
  return u == u32LenStreamSize;
}

int ReadLzTable(const Buf& src, int& sp, int srcEnd, Buf& dst, int dstStart, int dstSize, int offset, LzTable& lzt) {
  if (offset == 0) {
    if (srcEnd - sp < kSeedSize) return -1;
    for (int i = 0; i < kSeedSize; i++) wx(dst, dstStart + i) = ix(src, sp + i);
    sp += kSeedSize;
  }
  bool excessFlag = false;
  int excessCount = 0;
  if (sp < srcEnd && (ix(src, sp) & 0x80) != 0) {
    u8 flag = ix(src, sp++);
    if ((flag & 0xC0) != 0x80) return -1;
    excessFlag = true;
    excessCount = flag & 0x3F;
    if (excessCount > 0x1F) {
      if (sp >= srcEnd) return -1;
      excessCount += ix(src, sp++) * 0x20;
    }
    srcEnd -= excessCount;
    if (srcEnd < sp) return -1;
  }
  int n = DecodeBytes(src, sp, srcEnd, dstSize, lzt.LitStream, lzt.LitStreamSize);
  if (n < 0) return n;
  sp += n;
  n = DecodeBytes(src, sp, srcEnd, dstSize, lzt.CmdStream, lzt.CmdStreamSize);
  if (n < 0) return n;
  sp += n;
  int cmdCount = lzt.CmdStreamSize;
  if (srcEnd - sp < 3) return -1;
  int offsScaling = 0;
  Buf packedOffsExtra, packedOffs;
  int offsCount = 0;
  if ((ix(src, sp) & 0x80) != 0) {
    offsScaling = ix(src, sp) - 127;
    sp++;
    n = DecodeBytes(src, sp, srcEnd, cmdCount, packedOffs, offsCount);
    if (n < 0) return n;
    sp += n;
    if (offsScaling != 1) {
      int extraCount = 0;
      n = DecodeBytes(src, sp, srcEnd, offsCount, packedOffsExtra, extraCount);
      if (n < 0) return n;
      if (extraCount != offsCount) return -1;
      sp += n;
    }
  } else {
    n = DecodeBytes(src, sp, srcEnd, cmdCount, packedOffs, offsCount);
    if (n < 0) return n;
    sp += n;
  }
  lzt.OffsStreamSize = offsCount;
  Buf packedLitLen;
  int lenCount = 0;
  n = DecodeBytes(src, sp, srcEnd, dstSize >> 2, packedLitLen, lenCount);
  if (n < 0) return n;
  sp += n;
  lzt.LenStreamSize = lenCount;
  lzt.OffsStream.assign((size_t)offsCount, 0);
  lzt.LenStream.assign((size_t)lenCount, 0);
  return UnpackOffsets(src, sp, srcEnd, excessFlag, excessCount, packedOffs, offsCount, offsScaling, packedOffsExtra,
                       packedLitLen, lenCount, lzt.OffsStream, lzt.LenStream)
             ? sp
             : -1;
}

bool ProcessLzRunsT(bool sub, LzTable& lzt, Buf& dst, int dstPos, int dstEnd, int dstStart) {
  const Buf& cmd = lzt.CmdStream;
  int cmdPos = 0, cmdEnd = lzt.CmdStreamSize;
  const std::vector<int>& len = lzt.LenStream;
  int lenPos = 0, lenEnd = lzt.LenStreamSize;
  const Buf& lit = lzt.LitStream;
  int litPos = 0, litEnd = lzt.LitStreamSize;
  const std::vector<int>& offs = lzt.OffsStream;
  int offsPos = 0, offsEnd = lzt.OffsStreamSize;
  int recent[7] = {0, 0, 0, -8, -8, -8, 0};
  int lastOffset = -8;
  while (cmdPos < cmdEnd) {
    u32 f = cmd[(size_t)cmdPos++];
    u32 litlen = f & 3;
    int offsIndex = (int)(f >> 6);
    u32 matchlen = (f >> 2) & 0xF;
    if (litlen == 3) {
      if (lenPos >= lenEnd) return false;
      litlen = (u32)len[(size_t)lenPos++];
    }
    recent[6] = offsPos < offsEnd ? offs[(size_t)offsPos] : 0;
    if (litlen != 0) {
      if ((u32)litPos + litlen > (u32)litEnd || (u32)dstPos + litlen > (u32)dstEnd) return false;
      if (sub)
        for (u32 c = 0; c < litlen; c++)
          wx(dst, dstPos + c) = (u8)(ix(lit, litPos + c) + ix(dst, (long long)dstPos + (int)c + lastOffset));
      else
        for (u32 c = 0; c < litlen; c++) wx(dst, dstPos + c) = ix(lit, litPos + c);
      dstPos += (int)litlen;
      litPos += (int)litlen;
    }
    int offset = recent[offsIndex + 3];
    recent[offsIndex + 3] = recent[offsIndex + 2];
    recent[offsIndex + 2] = recent[offsIndex + 1];
    recent[offsIndex + 1] = recent[offsIndex + 0];
    recent[3] = offset;
    lastOffset = offset;
    offsPos += ((offsIndex + 1) & 4) >> 2;
    if (dstPos + offset < dstStart) return false;
    int copyFrom = dstPos + offset;
    u32 actual;
    if (matchlen != 15) {
      actual = matchlen + 2;
    } else {
      if (lenPos >= lenEnd) return false;
      actual = 14 + (u32)len[(size_t)lenPos++];
    }
    if ((u32)dstPos + actual > (u32)dstEnd) return false;
    for (u32 c = 0; c < actual; c++) wx(dst, dstPos + c) = ix(dst, copyFrom + c);
    dstPos += (int)actual;
  }
  if (offsPos != offsEnd || lenPos != lenEnd) return false;
  int finalLen = dstEnd - dstPos;
  if (finalLen != litEnd - litPos) return false;
  if (sub)
    for (int c = 0; c < finalLen; c++) wx(dst, dstPos + c) = (u8)(ix(lit, litPos + c) + ix(dst, dstPos + c + lastOffset));
  else
    for (int c = 0; c < finalLen; c++) wx(dst, dstPos + c) = ix(lit, litPos + c);
  return true;
}

KrakenStatus DecodeChunk(const Buf& src, int srcStart, int srcLen, Buf& dst, int dstStart, int dstSize, bool withSeed,
                         int literalMode) {
  if (dstSize <= 0 || dstStart + dstSize > (int)dst.size() || srcLen < 0 || srcStart + srcLen > (int)src.size())
    return KrakenStatus::Malformed;
  int srcEnd = srcStart + srcLen;
  int sp = srcStart;
  int offset = withSeed ? 0 : dstStart;
  LzTable table;
  int rc = ReadLzTable(src, sp, srcEnd, dst, dstStart, dstSize, offset, table);
  if (rc < 0) return rc == -2 ? KrakenStatus::UnsupportedEntropy : KrakenStatus::Malformed;
  int dEnd = dstStart + dstSize;
  int start = dstStart + (offset == 0 ? kSeedSize : 0);
  int dstBase = dstStart - offset;
  if (literalMode != 0 && literalMode != 1) return KrakenStatus::Malformed;
  bool ok = ProcessLzRunsT(literalMode == 0, table, dst, start, dEnd, dstBase);
  return ok ? KrakenStatus::Success : KrakenStatus::Malformed;
}

KrakenStatus DecodeStoredOrBare(const Buf& src, int srcStart, int srcLen, Buf& out, int dstStart, int dstLen) {
  if (srcLen == dstLen) {
    for (int i = 0; i < dstLen; i++) wx(out, dstStart + i) = ix(src, srcStart + i);
    return KrakenStatus::Success;
  }
  if (srcLen < 0 || srcStart + srcLen > (int)src.size() || dstLen < 0 || dstStart + dstLen > (int)out.size())
    return KrakenStatus::Malformed;
  Buf dec;
  int decCount = 0;
  int n = DecodeBytes(src, srcStart, srcStart + srcLen, dstLen, dec, decCount);
  if (n < 0) return n == -2 ? KrakenStatus::UnsupportedEntropy : KrakenStatus::Malformed;
  if (n != srcLen || decCount != dstLen) return KrakenStatus::Malformed;
  memcpy(out.data() + dstStart, dec.data(), (size_t)dstLen);
  return KrakenStatus::Success;
}

}  // namespace

KrakenStatus kraken_decode_block(const uint8_t* payload, size_t payload_n, int flags, int first_chunk_comp,
                                 uint8_t* out, size_t out_n) {
  if (out_n == 0) return payload_n == 0 ? KrakenStatus::Success : KrakenStatus::Malformed;
  if (payload_n > (1u << 24) || out_n > (1u << 24)) return KrakenStatus::Malformed;
  try {
    Buf src(payload, payload + payload_n);
    Buf outBuf(out_n);
    const int dstLen = (int)out_n;
    bool chunk0NewLz = (flags & 0x02) != 0;
    int litMode0 = (flags & 0x01) != 0 ? 0 : 1;
    KrakenStatus st;
    if (dstLen <= kChunkMax) {
      st = chunk0NewLz ? DecodeChunk(src, 0, (int)src.size(), outBuf, 0, dstLen, true, litMode0)
                       : DecodeStoredOrBare(src, 0, (int)src.size(), outBuf, 0, dstLen);
    } else {
      if (first_chunk_comp <= 0 || first_chunk_comp > (int)src.size()) return KrakenStatus::Malformed;
      bool chunk1NewLz = (flags & 0x20) != 0;
      int litMode1 = (flags & 0x10) != 0 ? 0 : 1;
      int chunk1Comp = (int)src.size() - first_chunk_comp;
      int chunk1Dst = dstLen - kChunkMax;
      st = chunk0NewLz ? DecodeChunk(src, 0, first_chunk_comp, outBuf, 0, kChunkMax, true, litMode0)
                       : DecodeStoredOrBare(src, 0, first_chunk_comp, outBuf, 0, kChunkMax);
      if (st != KrakenStatus::Success) return st;
      st = chunk1NewLz ? DecodeChunk(src, first_chunk_comp, chunk1Comp, outBuf, kChunkMax, chunk1Dst, false, litMode1)
                       : DecodeStoredOrBare(src, first_chunk_comp, chunk1Comp, outBuf, kChunkMax, chunk1Dst);
    }
    if (st == KrakenStatus::Success) memcpy(out, outBuf.data(), out_n);
    return st;
  } catch (const Bad&) {
    return KrakenStatus::Malformed;
  }
}

}  // namespace ps5
