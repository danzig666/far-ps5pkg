// ps5pkgx: lists and extracts files of PS4/PS5 fake/debug packages and of .ffpfsc, .ffpfs, .ffpkg
// (UFS2) and exFAT images, using only the GPL-2.0 core (no 7-Zip interfaces). The format is detected
// from the contents. Meant for scripts and launchers.
//
//   ps5pkgx l <package>                      one entry per line: "D|F <size> <path>"; "#" lines describe it
//                                            ("# image pkg|ffpfsc|ffpfs|ffpkg|exfat" first)
//   ps5pkgx x <package> <outdir> <path>...   extracts the named files and directories (recursively),
//                                            printing "#progress <done> <total>" lines
//
// Paths use '/' and match case-insensitively. Exit code 0 on success, 1 on errors, 2 on bad usage.
//
// SPDX-License-Identifier: GPL-2.0-or-later
#include "../src/filesource.h"
#include "../src/image.h"
#include "../src/pkg.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace ps5;
namespace fs = std::filesystem;

namespace {

std::string lower_ascii(std::string s) {
  for (auto& c : s)
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  return s;
}

std::string clean(std::string p) {
  std::replace(p.begin(), p.end(), '\\', '/');
  while (!p.empty() && p.front() == '/') p.erase(p.begin());
  while (!p.empty() && p.back() == '/') p.pop_back();
  return p;
}

fs::path to_path(const std::string& utf8) {
#if defined(__cpp_char8_t)
  return fs::path(std::u8string(utf8.begin(), utf8.end()));
#else
  return fs::u8path(utf8);
#endif
}

int list(Volume& v, ImageKind kind) {
  printf("# image %s\n", image_kind_name(kind));
  printf("# kind %s\n", wide_to_utf8(v.kind()).c_str());
  auto* pkg = dynamic_cast<PkgVolume*>(&v);
  if (pkg) printf("# content_id %s\n", wide_to_utf8(pkg->content_id()).c_str());
  std::string note = pkg ? wide_to_utf8(pkg->note()) : std::string();
  for (size_t a = 0, b; a < note.size(); a = b + 1) {
    b = note.find('\n', a);
    if (b == std::string::npos) b = note.size();
    printf("# note %s\n", note.substr(a, b - a).c_str());
  }
  for (const auto& e : v.entries())
    printf("%c %llu %s\n", e.dir ? 'D' : 'F', (unsigned long long)e.size, wide_to_utf8(e.path).c_str());
  return 0;
}

int extract(Volume& v, const std::string& outdir, const std::vector<std::string>& wanted) {
  const auto& es = v.entries();
  std::vector<std::string> paths(es.size());
  for (size_t i = 0; i < es.size(); i++) paths[i] = clean(wide_to_utf8(es[i].path));
  std::vector<size_t> pick;
  std::vector<bool> chosen(es.size(), false);
  for (const auto& w : wanted) {
    std::string key = lower_ascii(clean(w));
    bool found = false;
    for (size_t i = 0; i < es.size(); i++) {
      std::string p = lower_ascii(paths[i]);
      if (p == key || (p.size() > key.size() && p.compare(0, key.size(), key) == 0 && p[key.size()] == '/')) {
        found = true;
        if (!chosen[i]) {
          chosen[i] = true;
          pick.push_back(i);
        }
      }
    }
    if (!found) {
      fprintf(stderr, "not in the package: %s\n", w.c_str());
      return 1;
    }
  }
  u64 total = 0, done = 0;
  for (size_t i : pick)
    if (!es[i].dir) total += es[i].size;
  printf("#progress 0 %llu\n", (unsigned long long)total);
  fflush(stdout);
  std::vector<u8> buf(16u << 20);
  fs::path root = to_path(outdir);
  for (size_t i : pick) {
    fs::path target = root / to_path(paths[i]);
    if (es[i].dir) {
      fs::create_directories(target);
      continue;
    }
    fs::create_directories(target.parent_path());
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out) throw IoError("cannot create " + paths[i]);
    auto src = v.open(i);
    for (u64 off = 0, size = src->size(); off < size;) {
      size_t n = (size_t)std::min<u64>(buf.size(), size - off);
      src->read(off, buf.data(), n);
      out.write((const char*)buf.data(), (std::streamsize)n);
      if (!out) throw IoError("cannot write " + paths[i]);
      off += n;
      done += n;
      printf("#progress %llu %llu\n", (unsigned long long)done, (unsigned long long)total);
      fflush(stdout);
    }
  }
  return 0;
}

int run(const std::vector<std::string>& a) {
  if (a.size() < 2 || (a[0] == "x" && a.size() < 4) || (a[0] != "l" && a[0] != "x")) {
    fprintf(stderr,
            "usage: ps5pkgx l <package>\n"
            "       ps5pkgx x <package> <outdir> <path>...\n");
    return 2;
  }
  try {
    ImageKind kind = ImageKind::Pkg;
    auto v = open_image(std::make_shared<FileSource>(a[1]), &kind);
    if (a[0] == "l") return list(*v, kind);
    return extract(*v, a[2], std::vector<std::string>(a.begin() + 3, a.end()));
  } catch (const std::exception& e) {
    fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
  std::vector<std::string> a;
  for (int i = 1; i < argc; i++) a.push_back(wide_to_utf8(argv[i]));
  return run(a);
}
#else
int main(int argc, char** argv) { return run(std::vector<std::string>(argv + 1, argv + argc)); }
#endif
