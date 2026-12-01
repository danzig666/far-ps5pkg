// ps5img c pkg: builds a PS5 fake package (nwonly) from a game folder.
//
// ps5img does not sign or encrypt anything itself. It turns the folder into a Publishing
// Tools project (.gp5) the way the "fpkg builder" scripts do, then runs Sony's
// prospero-pub-cmd.exe img_create, which writes the package. The project rules below follow
// scripts/create-gp5-from-folder.py of https://github.com/tsuramatsu1/fpkg-builder:
//
//   - every file of the folder goes into PlayGo chunk 0, except files Publishing Tools
//     generates itself or refuses (pfs-version.dat, playgo-*.dat, about/,
//     *.dds, license files, sce_suppl/, sce_sc/, ...), which are left out and listed;
//   - the folder's 96-byte sce_sys/keystone is used; without one (or with -keystone=new) a
//     keystone is made for the passcode with ks_create;
//   - sce_sys/param.json is copied with applicationDrmType "standard" and an attributePub
//     (package size class) chosen from the folder size;
//   - sce_sys/playgo-scenario.json is used if present, otherwise a single default scenario;
//     each chunk language gets a 1 MiB placeholder file under playgo-languages/;
//   - SELF files with the old magic or a misaligned .sceversion trailer are repaired copies;
//   - the folder itself is never changed. The project and the tool's temporary files live in
//     a work folder beside the output, deleted afterwards unless -keep is given.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "pkgmake.h"

#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

std::string u8(const std::wstring& w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

std::wstring wide(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, 0);
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

[[noreturn]] void fail(const char* fmt, ...) {
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  throw Error(buf);
}

std::string fold(std::string s) {
  for (auto& c : s)
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  return s;
}

std::string read_file(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) fail("cannot read %s", u8(p.wstring()).c_str());
  return std::string(std::istreambuf_iterator<char>(f), {});
}

void write_file(const fs::path& p, const std::string& data) {
  fs::create_directories(p.parent_path());
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  if (!f.write(data.data(), (std::streamsize)data.size())) fail("cannot write %s", u8(p.wstring()).c_str());
}

// ---------------------------------------------------------------- minimal ordered JSON

struct Json {
  enum Type { Null, Bool, Num, Str, Arr, Obj } t = Null;
  std::string raw;  // Null/Bool/Num: the literal as written
  std::string s;    // Str: decoded UTF-8
  std::vector<Json> a;
  std::vector<std::pair<std::string, Json>> o;

  Json* get(const std::string& k) {
    for (auto& kv : o)
      if (kv.first == k) return &kv.second;
    return nullptr;
  }
  Json& set(const std::string& k, Json v) {
    if (Json* p = get(k)) return *p = std::move(v);
    o.push_back({k, std::move(v)});
    return o.back().second;
  }
  void erase(const std::string& k) {
    o.erase(std::remove_if(o.begin(), o.end(), [&](auto& kv) { return kv.first == k; }), o.end());
  }
  bool is_int() const {
    return t == Num && !raw.empty() && raw.find_first_not_of("-0123456789") == std::string::npos;
  }
  long long num() const { return std::stoll(raw); }
  static Json number(long long v) {
    Json j;
    j.t = Num;
    j.raw = std::to_string(v);
    return j;
  }
  static Json string(const std::string& v) {
    Json j;
    j.t = Str;
    j.s = v;
    return j;
  }
};

class JsonParser {
 public:
  JsonParser(const std::string& text, const std::string& what) : p_(text.data()), e_(text.data() + text.size()), what_(what) {
    if (e_ - p_ >= 3 && (unsigned char)p_[0] == 0xEF && (unsigned char)p_[1] == 0xBB && (unsigned char)p_[2] == 0xBF) p_ += 3;
  }
  Json parse() {
    Json v = value();
    ws();
    if (p_ != e_) bad("trailing data");
    return v;
  }

 private:
  [[noreturn]] void bad(const char* m) { fail("cannot parse %s: %s", what_.c_str(), m); }
  void ws() {
    while (p_ < e_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) p_++;
  }
  Json value() {
    ws();
    if (p_ >= e_) bad("unexpected end");
    Json j;
    char c = *p_;
    if (c == '{') {
      j.t = Json::Obj;
      p_++;
      ws();
      if (p_ < e_ && *p_ == '}') { p_++; return j; }
      for (;;) {
        ws();
        if (p_ >= e_ || *p_ != '"') bad("expected a key");
        std::string k = str();
        ws();
        if (p_ >= e_ || *p_ != ':') bad("expected ':'");
        p_++;
        j.o.push_back({k, value()});
        ws();
        if (p_ < e_ && *p_ == ',') { p_++; continue; }
        if (p_ < e_ && *p_ == '}') { p_++; return j; }
        bad("expected ',' or '}'");
      }
    }
    if (c == '[') {
      j.t = Json::Arr;
      p_++;
      ws();
      if (p_ < e_ && *p_ == ']') { p_++; return j; }
      for (;;) {
        j.a.push_back(value());
        ws();
        if (p_ < e_ && *p_ == ',') { p_++; continue; }
        if (p_ < e_ && *p_ == ']') { p_++; return j; }
        bad("expected ',' or ']'");
      }
    }
    if (c == '"') {
      j.t = Json::Str;
      j.s = str();
      return j;
    }
    const char* b = p_;
    while (p_ < e_ && (isalnum((unsigned char)*p_) || *p_ == '-' || *p_ == '+' || *p_ == '.')) p_++;
    j.raw.assign(b, p_);
    if (j.raw == "true" || j.raw == "false") j.t = Json::Bool;
    else if (j.raw == "null") j.t = Json::Null;
    else if (!j.raw.empty() && (isdigit((unsigned char)j.raw[0]) || j.raw[0] == '-')) j.t = Json::Num;
    else bad("unexpected token");
    return j;
  }
  unsigned hex4() {
    if (e_ - p_ < 4) bad("short \\u escape");
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
      char c = *p_++;
      v <<= 4;
      if (c >= '0' && c <= '9') v |= c - '0';
      else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
      else bad("bad \\u escape");
    }
    return v;
  }
  std::string str() {
    p_++;
    std::string r;
    for (;;) {
      if (p_ >= e_) bad("unterminated string");
      char c = *p_++;
      if (c == '"') return r;
      if (c != '\\') { r += c; continue; }
      if (p_ >= e_) bad("unterminated escape");
      char x = *p_++;
      switch (x) {
        case '"': r += '"'; break;
        case '\\': r += '\\'; break;
        case '/': r += '/'; break;
        case 'b': r += '\b'; break;
        case 'f': r += '\f'; break;
        case 'n': r += '\n'; break;
        case 'r': r += '\r'; break;
        case 't': r += '\t'; break;
        case 'u': {
          unsigned cp = hex4();
          if (cp >= 0xD800 && cp < 0xDC00 && e_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
            p_ += 2;
            unsigned lo = hex4();
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          }
          if (cp < 0x80) r += (char)cp;
          else if (cp < 0x800) { r += (char)(0xC0 | cp >> 6); r += (char)(0x80 | (cp & 63)); }
          else if (cp < 0x10000) { r += (char)(0xE0 | cp >> 12); r += (char)(0x80 | ((cp >> 6) & 63)); r += (char)(0x80 | (cp & 63)); }
          else { r += (char)(0xF0 | cp >> 18); r += (char)(0x80 | ((cp >> 12) & 63)); r += (char)(0x80 | ((cp >> 6) & 63)); r += (char)(0x80 | (cp & 63)); }
          break;
        }
        default: bad("bad escape");
      }
    }
  }
  const char* p_;
  const char* e_;
  std::string what_;
};

void json_str(std::string& out, const std::string& s) {
  out += '"';
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      default:
        if (c < 0x20) {
          char b[8];
          snprintf(b, sizeof b, "\\u%04x", c);
          out += b;
        } else {
          out += (char)c;
        }
    }
  }
  out += '"';
}

// Same layout as Python's json.dumps(value, indent=2, ensure_ascii=False).
void json_dump(std::string& out, const Json& j, int level) {
  std::string pad(2 * (level + 1), ' '), end(2 * level, ' ');
  switch (j.t) {
    case Json::Str: json_str(out, j.s); return;
    case Json::Arr:
      if (j.a.empty()) { out += "[]"; return; }
      out += "[\n";
      for (size_t i = 0; i < j.a.size(); i++) {
        out += pad;
        json_dump(out, j.a[i], level + 1);
        out += i + 1 < j.a.size() ? ",\n" : "\n";
      }
      out += end + "]";
      return;
    case Json::Obj:
      if (j.o.empty()) { out += "{}"; return; }
      out += "{\n";
      for (size_t i = 0; i < j.o.size(); i++) {
        out += pad;
        json_str(out, j.o[i].first);
        out += ": ";
        json_dump(out, j.o[i].second, level + 1);
        out += i + 1 < j.o.size() ? ",\n" : "\n";
      }
      out += end + "}";
      return;
    default: out += j.raw;
  }
}

std::string json_text(const Json& j) {
  std::string s;
  json_dump(s, j, 0);
  return s + "\n";
}

// ---------------------------------------------------------------- project rules

const std::set<std::string> kGeneratedSceSys = {
    "keystone", "pfs-version.dat", "disc_info.dat", "ext_info.dat", "imagedigs.dat", "license.info",
    "license.dat", "playgo-chunk.dat", "playgo-hash-table.dat", "playgo-ficm.dat", "playgo-scenario.json",
    "playgo-manifest.xml", "playgo-chunk.crc", "pfsimage.xml", "pfs-region-hints.json", "param.sfo",
    "param_cp_values.json", "pronunciation.sig", "origin-deltainfo.dat", "target-deltainfo.dat",
    "origin-param.json", "target-param.json", "origin-relocinfo.dat", "target-relocinfo.dat"};
const std::set<std::string> kGeneratedRootDirs = {"sce_suppl", "sce_sc", "playgo-languages"};
const char* const kLanguages[] = {"ja-JP", "en-US", "fr-FR", "es-ES", "de-DE", "it-IT", "nl-NL", "pt-PT",
                                  "ru-RU", "ko-KR", "zh-Hant", "zh-Hans", "fi-FI", "sv-SE", "da-DK", "no-NO",
                                  "pl-PL", "pt-BR", "en-GB", "tr-TR", "es-419", "ar-AE", "fr-CA", "cs-CZ",
                                  "hu-HU", "el-GR", "ro-RO", "th-TH", "vi-VN", "id-ID", "uk-UA"};
const uint64_t kMiB = 1ull << 20;
const uint64_t kStandardLimit = 162514599936ull;
const uint64_t kLv1Limit = 195878191104ull;
const uint64_t kLv2Limit = 260436918272ull;
const uint64_t kAddcontLv2Limit = 97945387008ull;
const uint64_t kLv2FileLimit = 500000;
const int kMaxScenarios = 5;

std::string canonical_language(const std::string& s) {
  for (const char* l : kLanguages)
    if (fold(l) == fold(s)) return l;
  return {};
}

std::string ext_of(const std::string& name) {
  auto d = name.rfind('.');
  return d == std::string::npos ? std::string() : fold(name.substr(d));
}

struct Input {
  std::string rel;  // package path, '/'-separated
  fs::path src;
  uint64_t size = 0;
  int chunk = 0;
  bool no_compress = false;
};

struct Collected {
  std::vector<Input> files;
  std::vector<std::string> skipped;
  std::vector<std::string> bad_names, long_paths;
};

// Names Publishing Tools refuses in a project: non-ASCII, < > ; % and "..".
bool name_ok(const std::string& n) {
  for (unsigned char ch : n)
    if (ch < 0x20 || ch > 0x7e || ch == '<' || ch == '>' || ch == ';' || ch == '%') return false;
  return n.find("..") == std::string::npos;
}

bool is_unusable_ucp(const fs::path& p, const std::string& name) {
  if (ext_of(name) != ".ucp") return false;
  std::ifstream f(p, std::ios::binary);
  unsigned char h[4] = {};
  if (!f.read((char*)h, 4)) return true;
  static const unsigned char a[4] = {0xb2, 0x28, 0xc6, 0x0a}, b[4] = {0x0a, 0xc6, 0x28, 0xb2};
  return memcmp(h, a, 4) != 0 && memcmp(h, b, 4) != 0;
}

bool is_service_artifact(const std::vector<std::string>& parts) {
  if (fold(parts[0]) != "sce_sys") return false;
  if (parts.size() >= 2 && fold(parts[1]) == "about") return true;
  if (parts.size() == 2 && kGeneratedSceSys.count(fold(parts[1]))) return true;
  std::string e = ext_of(parts.back());
  return e == ".dds" || e == ".auth_info";
}

void walk(const fs::path& root, const fs::path& dir, const std::vector<std::string>& prefix,
          const std::set<fs::path>& avoid, Collected& c) {
  std::vector<fs::directory_entry> items;
  for (auto& e : fs::directory_iterator(dir)) items.push_back(e);
  std::sort(items.begin(), items.end(), [](auto& x, auto& y) {
    return fold(u8(x.path().filename().wstring())) < fold(u8(y.path().filename().wstring()));
  });
  for (auto& e : items) {
    std::string name = u8(e.path().filename().wstring());
    std::vector<std::string> parts = prefix;
    parts.push_back(name);
    std::string rel;
    for (auto& p : parts) rel += (rel.empty() ? "" : "/") + p;
    DWORD attr = GetFileAttributesW(e.path().c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT))
      fail("symbolic links and junctions cannot go into a package: %s", rel.c_str());
    if (avoid.count(fs::absolute(e.path()).lexically_normal())) {
      c.skipped.push_back(rel + " (this build's output or work folder)");
      continue;
    }
    bool good_name = name_ok(name);
    if (e.is_directory()) {
      if (prefix.empty() && (kGeneratedRootDirs.count(fold(name)) || fold(name) == ".gp5-assets")) {
        c.skipped.push_back(rel + "/ (reserved or generated by Publishing Tools)");
        continue;
      }
      if (!good_name) {
        c.bad_names.push_back(rel + "/");
        continue;
      }
      walk(root, e.path(), parts, avoid, c);
      continue;
    }
    if (!e.is_regular_file()) {
      c.skipped.push_back(rel + " (not a regular file)");
      continue;
    }
    std::string ext = ext_of(name), frel = fold(rel);
    if (ext == ".gp4" || ext == ".gp5" || ext == ".esbak") {
      c.skipped.push_back(rel + " (project file)");
      continue;
    }
    if (frel.size() > 21 && frel.compare(frel.size() - 21, 21, ".playgo-scenario.json") == 0) {
      c.skipped.push_back(rel + " (generated scenario file)");
      continue;
    }
    if (frel == "ampr_emu.index" || frel == "fakelib/libsceampr.sprx" || frel == "fakelib/libsceplaygo.sprx") {
      c.skipped.push_back(rel + " (emulator or SDK runtime file)");
      continue;
    }
    if (is_unusable_ucp(e.path(), name)) {
      c.skipped.push_back(rel + " (encrypted UCP; the package will have no trophy set)");
      continue;
    }
    if (is_service_artifact(parts)) {
      if (frel == "sce_sys/keystone") {
      } else if (frel != "sce_sys/playgo-scenario.json") c.skipped.push_back(rel + " (generated by Publishing Tools)");
      continue;
    }
    if (!good_name) {
      c.bad_names.push_back(rel);
      continue;
    }
    if (fs::absolute(e.path()).wstring().size() >= MAX_PATH) c.long_paths.push_back(rel);
    Input in;
    in.rel = rel;
    in.src = e.path();
    in.size = e.file_size();
    c.files.push_back(in);
  }
}

int png_color_type(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  unsigned char h[26] = {};
  if (!f.read((char*)h, 26)) return -1;
  static const unsigned char sig[16] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
  if (memcmp(h, sig, 16) != 0 || h[24] != 8) return -1;
  return h[25];
}

int required_color_type(const std::string& name) {
  static const std::regex rgb("(icon0|pic0|pic1)(_[0-9]{2})?\\.png", std::regex::icase);
  static const std::regex rgba("pic2(_[0-9]{2})?\\.png", std::regex::icase);
  if (std::regex_match(name, rgb)) return 2;
  if (std::regex_match(name, rgba)) return 6;
  return -1;
}

// ---------------------------------------------------------------- SELF repair

const unsigned char kSelfMagic[4] = {0x54, 0x14, 0xf5, 0xee};
const unsigned char kLegacySelfMagic[4] = {0x4f, 0x15, 0x3d, 0x1d};

bool complete_sceversion(const std::string& r, size_t off) {
  size_t count = 0;
  while (off < r.size()) {
    if (r.size() - off < 5 || r[off] != 0 || r[off + 1] != 0) return false;
    size_t payload = (unsigned char)r[off + 2] | (size_t)(unsigned char)r[off + 3] << 8;
    size_t rec = payload + 4;
    if (payload < 18 || rec > r.size() - off || r[off + 4] != 8) return false;
    size_t nlen = payload - 17;
    std::string name = r.substr(off + 5, nlen);
    size_t ver = off + 5 + nlen;
    if (name.empty() || name.back() != ':') return false;
    for (unsigned char ch : name)
      if (ch < 0x20 || ch > 0x7e) return false;
    if (r.compare(ver, 8, r, ver + 8, 8) != 0) return false;
    off += rec;
    count++;
  }
  return count != 0;
}

struct SelfFix {
  bool magic = false;
  uint64_t trailer = 0;
  uint64_t padding = 0;
};

bool self_repair_plan(const fs::path& p, uint64_t size, SelfFix& fix) {
  if (size < 0x20) return false;
  std::ifstream f(p, std::ios::binary);
  unsigned char h[0x20];
  if (!f.read((char*)h, 0x20)) return false;
  bool legacy = memcmp(h, kLegacySelfMagic, 4) == 0;
  if (!legacy && memcmp(h, kSelfMagic, 4) != 0) return false;
  uint64_t boundary = 0;
  memcpy(&boundary, h + 0x10, 8);
  auto whole = [&] {
    fix = {true, size, 0};
    return legacy;
  };
  if (boundary < 0x20 || boundary > size) return whole();
  uint64_t start = boundary > 0x0f ? boundary - 0x0f : 0;
  uint64_t tail_len = size - start;
  if (tail_len == 0 || tail_len > 64 * kMiB) return whole();
  std::string tail((size_t)tail_len, 0);
  f.seekg((std::streamoff)start);
  if (!f.read(tail.data(), (std::streamsize)tail_len)) return whole();
  uint64_t local = boundary - start;
  for (uint64_t back = 0; back <= std::min<uint64_t>(0x0f, local); back++) {
    if (complete_sceversion(tail, (size_t)(local - back))) {
      if (!legacy && !back) return false;
      fix = {legacy, boundary - back, back};
      return true;
    }
  }
  return whole();
}

void write_repaired_self(const fs::path& from, const fs::path& to, const SelfFix& fix) {
  fs::create_directories(to.parent_path());
  std::ifstream in(from, std::ios::binary);
  std::ofstream out(to, std::ios::binary | std::ios::trunc);
  if (!in || !out) fail("cannot repair %s", u8(from.wstring()).c_str());
  std::vector<char> buf(1 << 20);
  uint64_t left = fix.trailer, pos = 0;
  while (left) {
    size_t k = (size_t)std::min<uint64_t>(buf.size(), left);
    if (!in.read(buf.data(), (std::streamsize)k)) fail("unexpected end of %s", u8(from.wstring()).c_str());
    if (fix.magic && pos == 0) memcpy(buf.data(), kSelfMagic, 4);
    out.write(buf.data(), (std::streamsize)k);
    pos += k;
    left -= k;
  }
  if (fix.padding) out.write(std::string((size_t)fix.padding, '\0').data(), (std::streamsize)fix.padding);
  while (in.read(buf.data(), (std::streamsize)buf.size()) || in.gcount()) out.write(buf.data(), in.gcount());
  if (!out) fail("cannot write %s", u8(to.wstring()).c_str());
}

// ---------------------------------------------------------------- process

std::wstring quote_arg(const std::wstring& a) {
  if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
  std::wstring r = L"\"";
  size_t bs = 0;
  for (wchar_t c : a) {
    if (c == L'\\') { bs++; continue; }
    if (c == L'"') r.append(bs * 2 + 1, L'\\');
    else r.append(bs, L'\\');
    bs = 0;
    r += c;
  }
  r.append(bs * 2, L'\\');
  return r + L"\"";
}

// Runs the tool with TEMP/TMP pointing into the work folder; its console output passes through.
int run(const std::wstring& exe, const std::vector<std::wstring>& args, const fs::path& tmp) {
  std::wstring cmd = quote_arg(exe);
  for (auto& a : args) cmd += L" " + quote_arg(a);
  std::wstring env;
  wchar_t* block = GetEnvironmentStringsW();
  for (wchar_t* p = block; *p; p += wcslen(p) + 1) {
    std::wstring v = p;
    if (_wcsnicmp(v.c_str(), L"TEMP=", 5) != 0 && _wcsnicmp(v.c_str(), L"TMP=", 4) != 0) env += v + L'\0';
  }
  FreeEnvironmentStringsW(block);
  env += L"TEMP=" + tmp.wstring() + L'\0' + L"TMP=" + tmp.wstring() + L'\0' + L'\0';
  STARTUPINFOW si = {sizeof si};
  PROCESS_INFORMATION pi = {};
  fflush(stdout);
  if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT, env.data(),
                      nullptr, &si, &pi))
    fail("cannot run %s (error %lu)", u8(exe).c_str(), GetLastError());
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return (int)code;
}

std::wstring find_pubcmd(const std::wstring& given) {
  std::vector<std::wstring> tries;
  if (!given.empty()) tries.push_back(given);
  wchar_t buf[32768];
  if (GetEnvironmentVariableW(L"PS5IMG_PUBCMD", buf, 32768)) tries.push_back(buf);
  for (auto& t : tries) {
    fs::path p(t);
    if (fs::is_directory(p)) p /= L"prospero-pub-cmd.exe";
    if (fs::is_regular_file(p)) return fs::absolute(p).wstring();
    fail("prospero-pub-cmd.exe not found at %s", u8(t).c_str());
  }
  if (GetModuleFileNameW(nullptr, buf, 32768)) {
    fs::path p = fs::path(buf).parent_path() / L"prospero-pub-cmd.exe";
    if (fs::is_regular_file(p)) return p.wstring();
  }
  if (SearchPathW(nullptr, L"prospero-pub-cmd.exe", nullptr, 32768, buf, nullptr)) return buf;
  fail("prospero-pub-cmd.exe (Publishing Tools) not found; give it with -pubcmd=<path>, set PS5IMG_PUBCMD, "
       "or put it on PATH");
}

std::string xml_attr(const std::string& s) {
  std::string r;
  for (char c : s) {
    switch (c) {
      case '&': r += "&amp;"; break;
      case '<': r += "&lt;"; break;
      case '>': r += "&gt;"; break;
      case '"': r += "&quot;"; break;
      default: r += c;
    }
  }
  return r;
}

bool ascii(const std::wstring& w) {
  for (wchar_t ch : w)
    if (ch < 0x20 || ch > 0x7e) return false;
  return true;
}

// Publishing Tools cannot open source paths with non-ASCII characters; the short (8.3) path
// is ASCII where the volume has short names.
std::wstring tool_path(const fs::path& p) {
  std::wstring w = p.wstring();
  if (ascii(w)) return w;
  std::wstring buf(32768, L'\0');
  DWORD n = GetShortPathNameW(w.c_str(), buf.data(), (DWORD)buf.size());
  if (n && n < buf.size()) {
    buf.resize(n);
    if (ascii(buf)) return buf;
  }
  fail("%s has non-ASCII characters and no short name; Publishing Tools cannot read it, so move the "
       "folder to an ASCII path", u8(w).c_str());
}

struct Scenario {
  long long id = 0;
  std::string type, label;
};

}  // namespace

int pkg_make(const std::wstring& out_pkg, const std::wstring& src_dir,
             const std::vector<std::pair<std::wstring, std::wstring>>& opts) {
  try {
    std::wstring pubcmd_opt, passcode = L"00000000000000000000000000000000", level;
    int chunk_count = 100;
    bool keep = false, verify = false, force = false, new_keystone = false;
    for (auto& [k, v] : opts) {
      if (k == L"pubcmd") pubcmd_opt = v;
      else if (k == L"passcode") passcode = v;
      else if (k == L"level") level = v;
      else if (k == L"chunks") chunk_count = _wtoi(v.c_str());
      else if (k == L"keep") keep = true;
      else if (k == L"verify") verify = true;
      else if (k == L"force") force = true;
      else if (k == L"keystone" && (v == L"new" || v == L"keep")) new_keystone = v == L"new";
      else fail("unknown option -%s for c pkg", u8(k).c_str());
    }
    if (passcode.size() != 32) fail("the passcode must be 32 characters");
    if (chunk_count < 1 || chunk_count > 255) fail("-chunks must be 1..255");
    if (!level.empty() && (level.size() != 1 || level[0] < L'0' || level[0] > L'9')) fail("-level must be 0..9");

    fs::path src = fs::absolute(src_dir).lexically_normal();
    fs::path out = fs::absolute(out_pkg).lexically_normal();
    if (!fs::is_directory(src)) fail("not a folder: %s", u8(src.wstring()).c_str());
    if (fs::exists(out) && !force) fail("%s already exists (use -force to replace it)", u8(out.wstring()).c_str());
    std::wstring pubcmd = find_pubcmd(pubcmd_opt);
    fs::path work = out;
    work += L".work";
    if (fs::exists(work)) fail("work folder %s already exists; remove it first", u8(work.wstring()).c_str());

    Collected c;
    walk(src, src, {}, {out, work}, c);
    auto list_and_fail = [](const std::vector<std::string>& v, const char* why) {
      for (size_t i = 0; i < v.size() && i < 20; i++) fprintf(stderr, "  %s\n", v[i].c_str());
      if (v.size() > 20) fprintf(stderr, "  ... and %zu more\n", v.size() - 20);
      fail("%zu name(s) above %s", v.size(), why);
    };
    if (!c.bad_names.empty())
      list_and_fail(c.bad_names, "cannot go into a package: Publishing Tools accepts only ASCII names without < > ; % or \"..\"");
    if (!c.long_paths.empty())
      list_and_fail(c.long_paths, "have a full path of 260 characters or more, which Publishing Tools cannot read; move the folder to a shorter path");
    auto param_it = std::find_if(c.files.begin(), c.files.end(), [](auto& f) { return fold(f.rel) == "sce_sys/param.json"; });
    if (param_it == c.files.end()) fail("sce_sys/param.json is missing");
    Json param = JsonParser(read_file(param_it->src), "sce_sys/param.json").parse();
    if (param.t != Json::Obj) fail("sce_sys/param.json must hold a JSON object");
    Json* cid = param.get("contentId");
    static const std::regex cid_re("[A-Z]{2}[0-9]{4}-[A-Z]{4}[0-9]{5}_[0-9]{2}-[A-Z0-9]{16}");
    if (!cid || cid->t != Json::Str || !std::regex_match(cid->s, cid_re))
      fail("sce_sys/param.json has no valid contentId (like UP9000-PPSA99099_00-0000000000000000)");
    std::string content_id = cid->s;
    std::string def_lang = "en-US";
    if (Json* lp = param.get("localizedParameters"))
      if (Json* dl = lp->t == Json::Obj ? lp->get("defaultLanguage") : nullptr)
        if (dl->t == Json::Str && !dl->s.empty()) def_lang = dl->s;

    for (auto& f : c.files) {
      if (fold(f.rel).rfind("sce_sys/", 0) != 0 || f.rel.find('/', 8) != std::string::npos) continue;
      std::string name = f.rel.substr(8);
      int need = required_color_type(name);
      if (need >= 0 && png_color_type(f.src) != need)
        fail("%s must be an 8-bit %s PNG", f.rel.c_str(), need == 2 ? "RGB (no alpha)" : "RGBA");
    }

    // PlayGo scenario
    fs::path scen_src = src / L"sce_sys" / L"playgo-scenario.json";
    Json scen;
    if (fs::is_regular_file(scen_src)) {
      scen = JsonParser(read_file(scen_src), "sce_sys/playgo-scenario.json").parse();
    } else {
      std::string lang = canonical_language(def_lang).empty() ? def_lang : canonical_language(def_lang);
      std::string t = "{\"chunkDefaultLanguage\":\"" + lang + "\",\"chunkSupportedLanguages\":[\"" + lang +
                      "\"],\"scenarioCount\":1,\"scenarioDefaultId\":0,\"scenarioDefaultLanguage\":\"" + lang +
                      "\",\"scenarios\":[{\"id\":0,\"type\":\"playmode\",\"" + lang +
                      "\":{\"title\":\"Scenario #0\",\"description\":\"Default play scenario\"}}]}";
      scen = JsonParser(t, "default scenario").parse();
    }
    if (scen.t != Json::Obj) fail("playgo-scenario.json must hold a JSON object");
    Json* jcount = scen.get("scenarioCount");
    Json* jdef = scen.get("scenarioDefaultId");
    Json* jlang = scen.get("scenarioDefaultLanguage");
    Json* jlist = scen.get("scenarios");
    if (!jcount || !jcount->is_int() || jcount->num() < 1 || jcount->num() > kMaxScenarios)
      fail("playgo-scenario.json: scenarioCount must be 1..%d", kMaxScenarios);
    long long count = jcount->num();
    if (!jdef || !jdef->is_int() || jdef->num() < 0 || jdef->num() >= count)
      fail("playgo-scenario.json: scenarioDefaultId is outside the scenario table");
    if (!jlang || jlang->t != Json::Str || canonical_language(jlang->s).empty())
      fail("playgo-scenario.json: missing or unsupported scenarioDefaultLanguage");
    std::string lang = canonical_language(jlang->s);
    if (!jlist || jlist->t != Json::Arr || (long long)jlist->a.size() != count)
      fail("playgo-scenario.json: scenarios must hold exactly %lld entries", count);
    std::vector<Scenario> scenarios;
    std::set<long long> ids;
    for (auto& s : jlist->a) {
      Json* id = s.t == Json::Obj ? s.get("id") : nullptr;
      Json* type = s.t == Json::Obj ? s.get("type") : nullptr;
      if (!id || !id->is_int() || id->num() < 0 || id->num() >= count || ids.count(id->num()))
        fail("playgo-scenario.json: invalid or duplicate scenario id");
      if (!type || type->t != Json::Str || type->s.empty()) fail("playgo-scenario.json: scenario without a type");
      Json* loc = nullptr;
      for (auto& kv : s.o)
        if (fold(kv.first) == fold(lang) && kv.second.t == Json::Obj) loc = &kv.second;
      if (!loc) fail("playgo-scenario.json: scenario %lld has no %s localization", id->num(), lang.c_str());
      Json* title = loc->get("title");
      Scenario sc;
      sc.id = id->num();
      sc.type = type->s;
      sc.label = title && title->t == Json::Str && !title->s.empty() ? title->s : "Scenario #" + std::to_string(sc.id);
      ids.insert(sc.id);
      scenarios.push_back(sc);
    }
    std::sort(scenarios.begin(), scenarios.end(), [](auto& x, auto& y) { return x.id < y.id; });
    std::string chunk_def = lang;
    if (Json* cd = scen.get("chunkDefaultLanguage")) {
      if (cd->t != Json::Str || canonical_language(cd->s).empty())
        fail("playgo-scenario.json: unsupported chunkDefaultLanguage");
      chunk_def = canonical_language(cd->s);
    }
    std::vector<std::string> chunk_langs;
    if (Json* sl = scen.get("chunkSupportedLanguages")) {
      if (sl->t != Json::Arr || sl->a.empty()) fail("playgo-scenario.json: chunkSupportedLanguages must be a list");
      for (auto& l : sl->a) {
        if (l.t != Json::Str || canonical_language(l.s).empty())
          fail("playgo-scenario.json: unsupported chunk language");
        chunk_langs.push_back(canonical_language(l.s));
      }
    } else {
      chunk_langs.push_back(chunk_def);
      for (auto& s : jlist->a)
        for (auto& kv : s.o) {
          std::string cl = canonical_language(kv.first);
          if (!cl.empty() && kv.second.t == Json::Obj &&
              std::find(chunk_langs.begin(), chunk_langs.end(), cl) == chunk_langs.end())
            chunk_langs.push_back(cl);
        }
    }
    std::set<std::string> seen;
    for (auto& l : chunk_langs)
      if (!seen.insert(fold(l)).second) fail("playgo-scenario.json: duplicate chunk language %s", l.c_str());
    if (!seen.count(fold(chunk_def))) fail("playgo-scenario.json: chunkDefaultLanguage is not a supported chunk language");

    if (!ascii(out.filename().wstring())) fail("the package file name must be ASCII");
    fs::create_directories(work / L"tmp");
    struct Cleanup {
      fs::path w;
      bool keep;
      ~Cleanup() {
        std::error_code ec;
        if (!keep) fs::remove_all(w, ec);
      }
    } cleanup{work, keep};
    const fs::path twork = tool_path(work), ttmp = twork / L"tmp";
    const fs::path tout = fs::path(tool_path(out.parent_path())) / out.filename();

    fs::path gen = work / L"assets";
    fs::path scen_out = work / L"project.playgo-scenario.json";
    write_file(scen_out, json_text(scen));

    std::vector<Input> lang_payloads;
    std::string zeros(kMiB, '\0');
    for (size_t i = 0; i < chunk_langs.size(); i++) {
      std::string safe = chunk_langs[i];
      for (auto& ch : safe)
        if (!isalnum((unsigned char)ch) && ch != '.' && ch != '_' && ch != '-') ch = '_';
      char nm[64];
      snprintf(nm, sizeof nm, "%02zu-%s.bin", i + 1, safe.c_str());
      Input in;
      in.rel = std::string("playgo-languages/") + nm;
      in.src = gen / L"playgo-languages" / wide(nm);
      in.size = kMiB;
      in.chunk = (int)std::min<size_t>(i + 1, (size_t)chunk_count - 1);
      in.no_compress = true;
      write_file(in.src, zeros);
      lang_payloads.push_back(in);
    }

    for (auto& f : c.files) {
      SelfFix fix;
      if (!self_repair_plan(f.src, f.size, fix)) continue;
      fs::path to = gen / L"normalized-self" / wide(f.rel);
      printf("repairing SELF %s (%s%s)\n", f.rel.c_str(), fix.magic ? "Prospero magic" : "",
             fix.padding ? (std::string(fix.magic ? ", " : "") + ".sceversion +" + std::to_string(fix.padding) +
                            "-byte alignment").c_str()
                         : "");
      write_repaired_self(f.src, to, fix);
      f.src = to;
      f.size = fs::file_size(to);
    }

    // package size class (attributePub), as for SDK 2.79 Publishing Tools
    uint64_t unpacked = fs::file_size(scen_out);
    size_t nfiles = 1;
    for (auto& f : c.files)
      if (&f != &*param_it) { unpacked += f.size; nfiles++; }
    for (auto& f : lang_payloads) { unpacked += f.size; nfiles++; }
    nfiles++;
    long long orig_mount = 0;
    Json* kernel = param.get("kernel");
    if (kernel && kernel->t != Json::Obj) fail("sce_sys/param.json: kernel must be an object");
    if (Json* m = kernel ? kernel->get("addcontMountLevel") : nullptr) {
      if (!m->is_int() || m->num() < 0 || m->num() > 2) fail("sce_sys/param.json: kernel.addcontMountLevel must be 0, 1 or 2");
      orig_mount = m->num();
    }
    param.set("applicationDrmType", Json::string("standard"));
    Json* cat = param.get("applicationCategoryType");
    if (cat && cat->is_int() && cat->num() == 0) {
      uint64_t est = unpacked + std::max<uint64_t>(512 * kMiB, (unpacked + 99) / 100) + (uint64_t)nfiles * 4096;
      long long mount = orig_mount;
      if (mount == 2 && est > kAddcontLv2Limit) mount = 1;
      if (mount == 1 && est > kLv1Limit) mount = 0;
      int attr = 0;
      if (mount != 2 && est > kStandardLimit) {
        if (est <= kLv1Limit) attr = 1;
        else {
          if (nfiles > kLv2FileLimit) fail("a large (lv2) package holds at most %llu files, this one has %zu", kLv2FileLimit, nfiles);
          attr = 2;
          if (est > kLv2Limit)
            printf("warning: the estimated size %llu exceeds the lv2 limit; img_create decides after compression\n",
                   (unsigned long long)est);
        }
      }
      param.set("attributePub", Json::number(attr));
      Json* k = param.get("kernel");
      if (mount != orig_mount) {
        printf("warning: kernel.addcontMountLevel %lld -> %lld in the packaged param.json\n", orig_mount, mount);
        if (!k) k = &param.set("kernel", Json{Json::Obj});
        k->set("addcontMountLevel", Json::number(mount));
      }
      if (k) k->erase("appSizeInGib");
      printf("%llu bytes in %zu files (estimate %llu), attributePub=%d\n", (unsigned long long)unpacked, nfiles,
             (unsigned long long)est, attr);
    } else {
      printf("note: applicationCategoryType is not 0 (game); attributePub is left as it is\n");
    }
    param_it->src = gen / L"sce_sys" / L"param.json";
    write_file(param_it->src, json_text(param));

    fs::path keystone = work / L"keystone";
    fs::path src_keystone = src / L"sce_sys" / L"keystone";
    std::error_code kec;
    if (!new_keystone && fs::is_regular_file(src_keystone) && fs::file_size(src_keystone, kec) == 96) {
      keystone = src_keystone;
      printf("using the folder's sce_sys/keystone (-keystone=new makes one for the passcode instead)\n");
    } else {
      if (fs::exists(src_keystone))
        printf("left out: sce_sys/keystone (%s; a new one is made for the passcode)\n",
               new_keystone ? "-keystone=new" : "not 96 bytes");
      if (run(pubcmd, {L"ks_create", L"--passcode", passcode, (twork / L"keystone").wstring()}, ttmp) != 0 ||
          !fs::is_regular_file(keystone))
        fail("ks_create failed");
    }

    // project
    std::string x = "<?xml version='1.0' encoding='utf-8'?>\n<psproject fmt=\"gp5\">\n  <volume>\n"
                    "    <volume_type>prospero_app</volume_type>\n";
    x += "    <package passcode=\"" + xml_attr(u8(passcode)) + "\" content_id=\"" + xml_attr(content_id) + "\" />\n";
    x += "    <chunk_info chunk_count=\"" + std::to_string(chunk_count) + "\" scenario_count=\"" + std::to_string(count) + "\">\n";
    std::string all_langs;
    for (auto& l : chunk_langs) all_langs += (all_langs.empty() ? "" : " ") + l;
    x += "      <chunks supported_languages=\"" + xml_attr(all_langs) + "\" default_language=\"" + xml_attr(chunk_def) + "\">\n";
    for (int id = 0; id < chunk_count; id++) {
      std::string assigned;
      for (size_t i = 0; i < chunk_langs.size(); i++)
        if ((int)std::min<size_t>(i + 1, (size_t)chunk_count - 1) == id) assigned += (assigned.empty() ? "" : " ") + chunk_langs[i];
      x += "        <chunk id=\"" + std::to_string(id) + "\" label=\"Chunk #" + std::to_string(id) +
           "\" layer_no=\"0\" languages=\"" + xml_attr(assigned.empty() ? all_langs : assigned) + "\" />\n";
    }
    x += "      </chunks>\n      <scenarios default_id=\"" + std::to_string(jdef->num()) + "\">\n";
    std::string range = chunk_count > 1 ? "0-" + std::to_string(chunk_count - 1) : "0";
    for (auto& s : scenarios)
      x += "        <scenario id=\"" + std::to_string(s.id) + "\" type=\"" + xml_attr(s.type) + "\" initial_chunk_count=\"" +
           std::to_string(chunk_count) + "\" label=\"" + xml_attr(s.label) + "\">" + range + "</scenario>\n";
    x += "      </scenarios>\n    </chunk_info>\n  </volume>\n  <files>\n";
    auto file_line = [&](const std::string& dst, const fs::path& from, int chunk, bool nocomp) {
      x += "    <file dst_path=\"" + xml_attr(dst) + "\" src_path=\"" + xml_attr(u8(tool_path(from))) + "\" chunk=\"" +
           std::to_string(chunk) + "\"" + (nocomp ? " pfs_compression=\"disable\"" : "") + " />\n";
    };
    file_line("sce_sys/playgo-scenario.json", scen_out, 0, false);
    file_line("sce_sys/keystone", keystone, 0, false);
    for (auto& f : lang_payloads) file_line(f.rel, f.src, f.chunk, true);
    for (auto& f : c.files) file_line(f.rel, f.src, 0, false);
    x += "  </files>\n</psproject>\n";
    fs::path gp5 = work / L"project.gp5";
    write_file(gp5, x);

    for (auto& s : c.skipped) printf("left out: %s\n", s.c_str());
    printf("%zu files from %s, content ID %s\n", c.files.size(), u8(src.wstring()).c_str(), content_id.c_str());

    if (fs::exists(out)) fs::remove(out);
    std::vector<std::wstring> args = {L"img_create", L"--oformat", L"nwonly", L"--no_progress_bar"};
    if (!level.empty()) {
      args.push_back(L"--compression_level");
      args.push_back(level);
    }
    args.push_back((twork / L"project.gp5").wstring());
    args.push_back(tout.wstring());
    int rc = run(pubcmd, args, ttmp);
    if (rc != 0 || !fs::is_regular_file(out)) {
      cleanup.keep = true;
      fail("img_create failed (exit code %d); the project is kept in %s", rc, u8(work.wstring()).c_str());
    }
    printf("\nbuilt %s (%llu bytes)\n", u8(out.wstring()).c_str(), (unsigned long long)fs::file_size(out));
    if (verify) {
      int vr = run(pubcmd, {L"img_verify", L"--passcode", passcode, L"--format_check", L"on", L"--integrity_check", L"on",
                            tout.wstring()},
                   ttmp);
      printf("\nimg_verify exit code %d\n", vr);
    }
    if (keep) printf("work folder kept: %s\n", u8(work.wstring()).c_str());
    return 0;
  } catch (const std::exception& e) {
    fprintf(stderr, "ps5img: %s\n", e.what());
    return 1;
  }
}
