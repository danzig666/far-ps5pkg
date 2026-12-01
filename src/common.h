// Shared helpers: integer packing, errors, strings, time conversion.
//
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <functional>

namespace ps5 {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i32 = int32_t;
using i64 = int64_t;
using Bytes = std::vector<u8>;

// Format error: the data is not what the reader expected.
struct FormatError : std::runtime_error {
  explicit FormatError(const std::string& m) : std::runtime_error(m) {}
};
// I/O or other failure that is not a format mismatch.
struct IoError : std::runtime_error {
  long hr;
  explicit IoError(const std::string& m, long h = 0x80004005L) : std::runtime_error(m), hr(h) {}
};
// The user (or the host) cancelled the operation.
struct Cancelled : std::runtime_error {
  Cancelled() : std::runtime_error("cancelled") {}
};

inline void require(bool ok, const char* what) {
  if (!ok) throw FormatError(what);
}

inline u16 le16(const void* p) { u16 v; memcpy(&v, p, 2); return v; }
inline u32 le32(const void* p) { u32 v; memcpy(&v, p, 4); return v; }
inline u64 le64(const void* p) { u64 v; memcpy(&v, p, 8); return v; }
inline u16 be16(const void* p) { auto b = (const u8*)p; return (u16)((b[0] << 8) | b[1]); }
inline u32 be32(const void* p) { auto b = (const u8*)p; return ((u32)b[0] << 24) | ((u32)b[1] << 16) | ((u32)b[2] << 8) | b[3]; }
inline u64 be64(const void* p) { auto b = (const u8*)p; return ((u64)be32(b) << 32) | be32(b + 4); }

inline void put16(void* p, u16 v) { memcpy(p, &v, 2); }
inline void put32(void* p, u32 v) { memcpy(p, &v, 4); }
inline void put64(void* p, u64 v) { memcpy(p, &v, 8); }
inline void putbe32(void* p, u32 v) { auto b = (u8*)p; b[0] = (u8)(v >> 24); b[1] = (u8)(v >> 16); b[2] = (u8)(v >> 8); b[3] = (u8)v; }

inline u64 ceil_div(u64 a, u64 b) { return (a + b - 1) / b; }
inline u64 align_up(u64 a, u64 b) { return ceil_div(a, b) * b; }

// UTF-8 <-> UTF-16 (Windows wide strings).
std::wstring utf8_to_wide(const std::string& s);
std::string wide_to_utf8(const std::wstring& s);

// Unix seconds (+ nanoseconds) <-> Windows FILETIME ticks (100 ns since 1601).
inline u64 unix_to_filetime(i64 sec, u32 nsec = 0) {
  return (u64)((sec + 11644473600LL) * 10000000LL + nsec / 100);
}
inline i64 filetime_to_unix(u64 ft) { return (i64)(ft / 10000000ULL) - 11644473600LL; }
inline u32 filetime_nsec(u64 ft) { return (u32)(ft % 10000000ULL) * 100; }

// Split "a/b/c" (either slash) into components; drops empty parts.
std::vector<std::wstring> split_path(const std::wstring& p);

}  // namespace ps5
