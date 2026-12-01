// krakencheck: decodes the Kraken spans of a PS5 "nwonly" package and reports failures.
//
//   krakencheck <package.pkg> [-every=N] [-threads=N] [-max=N]
//   krakencheck <package.pkg> [-hash=<path>]... [-big=N]
//   krakencheck <package.pkg> [-every=N] [-max=N] -bench=<rounds> | -fuzz=<copies>
//
// -every=N checks every N-th span (in stored order), -max=N stops after N checked spans. -hash and
// -big print the SHA-256 of the named files and of the N largest game files. -bench times decoding
// from memory on one thread; -fuzz decodes into exact-size buffers, also corrupted copies of each
// span (build it with a sanitizer, e.g. MSVC /fsanitize=address). Built with
// KRAKEN_ORACLE defined and an older decoder linked in as kraken_oracle_decode_block, it also
// compares every decoded span byte for byte with that decoder's output (see docs/kraken.md).
//
// SPDX-License-Identifier: GPL-2.0-or-later
#include "../src/kraken.h"
#include "../src/naps.h"
#include "../src/pkg.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cwctype>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace ps5;

#ifdef KRAKEN_ORACLE
namespace ps5 {
KrakenStatus kraken_oracle_decode_block(const uint8_t* payload, size_t payload_n, int flags, int first_chunk_comp,
                                        uint8_t* out, size_t out_n);
extern std::atomic<bool> g_open_with_oracle;  // the package is opened with the oracle decoder
}
#endif

class FileSource : public Source {
 public:
  explicit FileSource(const std::wstring& path) {
    h_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) throw IoError("cannot open the package");
    LARGE_INTEGER sz;
    GetFileSizeEx(h_, &sz);
    size_ = (u64)sz.QuadPart;
  }
  ~FileSource() override { CloseHandle(h_); }
  u64 size() const override { return size_; }
  void read(u64 off, void* buf, size_t n) override {
    u8* p = (u8*)buf;
    while (n) {
      OVERLAPPED ov{};
      ov.Offset = (DWORD)off;
      ov.OffsetHigh = (DWORD)(off >> 32);
      DWORD want = (DWORD)std::min<size_t>(n, 1u << 30), got = 0;
      if (!ReadFile(h_, p, want, &got, &ov) || got == 0) throw IoError("read failed");
      p += got;
      off += got;
      n -= got;
    }
  }

 private:
  HANDLE h_;
  u64 size_ = 0;
};

static double now_s() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// SHA-256 of one file of the package, read through the normal package reader in 16 MiB pieces.
static std::string sha256_entry(PkgVolume& vol, size_t index) {
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE h = nullptr;
  BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
  BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0);
  auto src = vol.open(index);
  std::vector<u8> buf(16u << 20);
  for (u64 off = 0, size = src->size(); off < size;) {
    size_t n = (size_t)std::min<u64>(buf.size(), size - off);
    src->read(off, buf.data(), n);
    BCryptHashData(h, buf.data(), (ULONG)n, 0);
    off += n;
  }
  u8 d[32];
  BCryptFinishHash(h, d, 32, 0);
  BCryptDestroyHash(h);
  BCryptCloseAlgorithmProvider(alg, 0);
  std::string hex;
  char t[3];
  for (u8 b : d) {
    snprintf(t, sizeof t, "%02x", b);
    hex += t;
  }
  return hex;
}

// -hash=<path> / -big=N: hashes the named files and the N largest ones. In an oracle build the
// package is opened twice, once per decoder, and the two hashes must match.
static int hash_files(const wchar_t* pkg, std::vector<std::wstring> paths, size_t big) {
  auto lower = [](std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c == L'\\' ? L'/' : c);
    return s;
  };
  auto open_vol = [&] { return PkgVolume::open(std::make_shared<FileSource>(pkg)); };
#ifdef KRAKEN_ORACLE
  g_open_with_oracle = true;
#endif
  auto vol_a = open_vol();
  const auto& es = vol_a->entries();
  std::vector<size_t> pick;
  for (const auto& p : paths) {
    size_t i = 0;
    while (i < es.size() && lower(es[i].path) != lower(p)) i++;
    if (i == es.size()) {
      printf("%s: not found\n", wide_to_utf8(p).c_str());
      return 1;
    }
    pick.push_back(i);
  }
  std::vector<size_t> by_size;
  for (size_t i = 0; i < es.size(); i++)
    if (!es[i].dir && es[i].path.rfind(L"pkg_metadata/", 0) != 0) by_size.push_back(i);
  std::sort(by_size.begin(), by_size.end(), [&](size_t a, size_t b) { return es[a].size > es[b].size; });
  for (size_t k = 0; k < big && k < by_size.size(); k++) pick.push_back(by_size[k]);
#ifdef KRAKEN_ORACLE
  g_open_with_oracle = false;
  auto vol_b = open_vol();
#endif
  int bad = 0;
  for (size_t i : pick) {
    double t0 = now_s();
#ifdef KRAKEN_ORACLE
    g_open_with_oracle = true;
    std::string ha = sha256_entry(*vol_a, i);
    g_open_with_oracle = false;
    std::string hb = sha256_entry(*vol_b, i);
    bool same = ha == hb;
    bad += !same;
    printf("%s %s %llu bytes, %.1f s: %s\n", hb.c_str(), same ? "same" : "DIFFERENT",
           (unsigned long long)es[i].size, now_s() - t0, wide_to_utf8(es[i].path).c_str());
#else
    printf("%s %llu bytes, %.1f s: %s\n", sha256_entry(*vol_a, i).c_str(), (unsigned long long)es[i].size,
           now_s() - t0, wide_to_utf8(es[i].path).c_str());
#endif
    fflush(stdout);
  }
  return bad ? 1 : 0;
}

// -bench=N: reads the chosen spans into memory, then decodes them all N times on one thread with each
// decoder in turn and reports the best round, so disk speed and other threads do not blur the result.
static int run_bench(NapsImage& img, const std::vector<size_t>& todo, int rounds) {
  const auto& spans = img.spans();
  std::vector<Bytes> payloads(todo.size());
  u64 out_total = 0;
  for (size_t k = 0; k < todo.size(); k++) {
    payloads[k] = img.read_stored(spans[todo[k]]);
    out_total += spans[todo[k]].ulen;
  }
  printf("bench: %zu spans in memory, %.1f MB decoded per round\n", todo.size(), out_total / 1e6);
  std::vector<u8> out(0x40000);
  auto round = [&](bool oracle) {
    double t0 = now_s();
    for (size_t k = 0; k < todo.size(); k++) {
      const auto& s = spans[todo[k]];
      int flags = 0, first = 0;
      NapsImage::kraken_params(s, flags, first);
#ifdef KRAKEN_ORACLE
      if (oracle) {
        kraken_oracle_decode_block(payloads[k].data(), payloads[k].size(), flags, first, out.data(), s.ulen);
        continue;
      }
#endif
      (void)oracle;
      kraken_decode_block(payloads[k].data(), payloads[k].size(), flags, first, out.data(), s.ulen);
    }
    return now_s() - t0;
  };
  double best_new = 1e30, best_old = 1e30;
  for (int r = 0; r < rounds; r++) {
    best_new = std::min(best_new, round(false));
#ifdef KRAKEN_ORACLE
    best_old = std::min(best_old, round(true));
#endif
  }
  printf("new decoder: %.1f MB/s\n", out_total / 1e6 / best_new);
#ifdef KRAKEN_ORACLE
  printf("oracle:      %.1f MB/s\n", out_total / 1e6 / best_old);
#endif
  return 0;
}

// -fuzz=N: decodes every chosen span into a buffer of exactly its size, then N corrupted copies of it
// (random byte changes or a truncation), each in exact-size buffers. Build with a sanitizer to catch
// reads or writes outside them; corrupted input must fail cleanly or decode to something.
static int run_fuzz(NapsImage& img, const std::vector<size_t>& todo, int variants) {
  const auto& spans = img.spans();
  uint64_t seed = 0x9E3779B97F4A7C15ull;
  auto rnd = [&seed] {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
  };
  size_t ok = 0, failed = 0, mismatch = 0, valid = 0;
  for (size_t k = 0; k < todo.size(); k++) {
    const auto& s = spans[todo[k]];
    int flags = 0, first = 0;
    NapsImage::kraken_params(s, flags, first);
    Bytes payload = img.read_stored(s);
    {
      std::vector<u8> a(s.ulen);
      Bytes in(payload);
      KrakenStatus st = kraken_decode_block(in.data(), in.size(), flags, first, a.data(), a.size());
#ifdef KRAKEN_ORACLE
      std::vector<u8> b(s.ulen);
      KrakenStatus so = kraken_oracle_decode_block(payload.data(), payload.size(), flags, first, b.data(), b.size());
      if (st != so || (st == KrakenStatus::Success && a != b)) mismatch++;
#endif
      valid += st == KrakenStatus::Success;
    }
    for (int v = 0; v < variants; v++) {
      Bytes in(payload);
      if (v % 4 == 3 && in.size() > 1) {
        in.resize((size_t)(rnd() % in.size()));
      } else {
        int changes = 1 + (int)(rnd() % 8);
        for (int c = 0; c < changes && !in.empty(); c++) in[(size_t)(rnd() % in.size())] ^= (u8)(1 + rnd() % 255);
      }
      std::vector<u8> out(s.ulen);
      int f = flags, fc = first;
      if (v % 16 == 5) fc = (int)(rnd() % (in.size() + 1));
      KrakenStatus st = kraken_decode_block(in.data(), in.size(), f, fc, out.data(), out.size());
      (st == KrakenStatus::Success ? ok : failed)++;
    }
    if ((k + 1) % 2000 == 0) {
      printf("  %zu/%zu spans\n", k + 1, todo.size());
      fflush(stdout);
    }
  }
  printf("fuzz: %zu spans decoded correctly (%zu differ from the oracle); corrupted copies: %zu failed cleanly, %zu decoded\n",
         valid, mismatch, failed, ok);
  return mismatch ? 1 : 0;
}

int wmain(int argc, wchar_t** argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: krakencheck <package.pkg> [-every=N] [-threads=N] [-max=N] [-hash=<path>] [-big=N] [-stats] [-inner=<out.bin>]\n");
    return 2;
  }
  size_t every = 1, maxn = SIZE_MAX, big = 0;
  int bench = 0, fuzz = 0;
  bool stats = false;
  std::wstring inner_out;
  unsigned threads = std::max(1u, std::thread::hardware_concurrency());
  std::vector<std::wstring> hash_paths;
  for (int i = 2; i < argc; i++) {
    std::wstring a = argv[i];
    if (a.rfind(L"-every=", 0) == 0) every = std::max<size_t>(1, (size_t)_wtoi64(a.c_str() + 7));
    else if (a.rfind(L"-threads=", 0) == 0) threads = std::max(1, _wtoi(a.c_str() + 9));
    else if (a.rfind(L"-max=", 0) == 0) maxn = (size_t)_wtoi64(a.c_str() + 5);
    else if (a.rfind(L"-hash=", 0) == 0) hash_paths.push_back(a.substr(6));
    else if (a.rfind(L"-big=", 0) == 0) big = (size_t)_wtoi64(a.c_str() + 5);
    else if (a.rfind(L"-bench=", 0) == 0) bench = std::max(1, _wtoi(a.c_str() + 7));
    else if (a.rfind(L"-fuzz=", 0) == 0) fuzz = std::max(1, _wtoi(a.c_str() + 6));
    else if (a == L"-stats") stats = true;
    else if (a.rfind(L"-inner=", 0) == 0) inner_out = a.substr(7);
  }
  try {
    if (!hash_paths.empty() || big) return hash_files(argv[1], hash_paths, big);
    auto src = std::make_shared<FileSource>(argv[1]);
    auto vol = PkgVolume::open(src);
    auto img = vol->naps();
    if (!img) {
      fprintf(stderr, "not a NAPS (nwonly) package: %s\n", wide_to_utf8(vol->note()).c_str());
      return 2;
    }
#ifdef KRAKEN_ORACLE
    g_open_with_oracle = false;
#endif
    if (!inner_out.empty()) {
      FILE* f = _wfopen(inner_out.c_str(), L"wb");
      if (!f) throw std::runtime_error("cannot create the -inner file");
      std::vector<u8> buf(1 << 20);
      for (u64 o = 0, n = img->size(); o < n;) {
        size_t k = (size_t)std::min<u64>(buf.size(), n - o);
        img->read(o, buf.data(), k);
        fwrite(buf.data(), 1, k, f);
        o += k;
      }
      fclose(f);
      printf("wrote the inner image (%llu bytes)\n", (unsigned long long)img->size());
      return 0;
    }
    const auto& spans = img->spans();
    std::vector<size_t> order;
    for (size_t i = 0; i < spans.size(); i++) {
      int f, fc;
      if (NapsImage::kraken_params(spans[i], f, fc)) order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return spans[a].stored < spans[b].stored; });
    std::vector<size_t> todo;
    for (size_t k = 0; k < order.size() && todo.size() < maxn; k += every) todo.push_back(order[k]);
    printf("%zu spans, %zu Kraken, checking %zu with %u threads\n", spans.size(), order.size(), todo.size(), threads);
    if (stats) {
      std::map<std::string, size_t> modes;
      size_t stored = 0, holes = 0;
      for (const auto& s : spans) {
        int f, fc;
        bool kraken = NapsImage::kraken_params(s, f, fc);
        if (!kraken && s.clen == s.ulen) stored++;
        else if (!kraken) holes++;
        char key[64];
        snprintf(key, sizeof key, "even=%d odd=%d %s", s.even, s.odd, kraken ? "kraken" : s.clen == s.ulen ? "stored" : "zero");
        modes[key]++;
      }
      printf("spans: %zu, stored %zu, zero %zu, kraken %zu\n", spans.size(), stored, holes, order.size());
      for (const auto& m : modes) printf("  %6zu  %s\n", m.second, m.first.c_str());
      return 0;
    }
    if (bench) return run_bench(*img, todo, bench);
    if (fuzz) return run_fuzz(*img, todo, fuzz);

    std::atomic<size_t> next{0}, done{0}, fails{0}, unsupported{0}, mismatches{0}, oracle_fails{0};
    std::atomic<uint64_t> in_bytes{0}, out_bytes{0}, t_new_us{0}, t_old_us{0};
    std::mutex log_mu;
    double t0 = now_s();
    auto worker = [&] {
      std::vector<u8> a, b;
      for (size_t k; (k = next++) < todo.size();) {
        const auto& s = spans[todo[k]];
        int flags = 0, first = 0;
        NapsImage::kraken_params(s, flags, first);
        Bytes payload = img->read_stored(s);
        a.assign(s.ulen, 0);
        double t1 = now_s();
        KrakenStatus st = kraken_decode_block(payload.data(), payload.size(), flags, first, a.data(), a.size());
        t_new_us += (uint64_t)((now_s() - t1) * 1e6);
        in_bytes += s.clen;
        out_bytes += s.ulen;
        bool report = false;
        const char* what = "";
        if (st == KrakenStatus::UnsupportedEntropy) {
          unsupported++;
          report = true;
          what = "unsupported";
        } else if (st != KrakenStatus::Success) {
          fails++;
          report = true;
          what = "FAILED";
        }
#ifdef KRAKEN_ORACLE
        b.assign(s.ulen, 0);
        double t2 = now_s();
        KrakenStatus so = kraken_oracle_decode_block(payload.data(), payload.size(), flags, first, b.data(), b.size());
        t_old_us += (uint64_t)((now_s() - t2) * 1e6);
        if (so != KrakenStatus::Success) {
          oracle_fails++;
          report = true;
          what = st == KrakenStatus::Success ? "oracle failed, new decoder succeeded (unverified)" : "both failed";
        } else if (st == KrakenStatus::Success && a != b) {
          mismatches++;
          report = true;
          what = "MISMATCH";
        }
#endif
        if (report) {
          std::lock_guard<std::mutex> lk(log_mu);
          size_t diff = 0;
          while (diff < a.size() && diff < b.size() && a[diff] == b[diff]) diff++;
          printf("span %zu (uoff 0x%llx, clen 0x%x, ulen 0x%x, flags 0x%x, first 0x%x): %s",
                 todo[k], (unsigned long long)s.uoff, s.clen, s.ulen, flags, first, what);
          if (!b.empty() && st == KrakenStatus::Success) printf(" at byte 0x%zx", diff);
          printf("\n");
        }
        size_t d = ++done;
        if (d % 20000 == 0) {
          std::lock_guard<std::mutex> lk(log_mu);
          double el = now_s() - t0;
          printf("  %zu/%zu  %.0f MB/s out, %.0f s\n", d, todo.size(), out_bytes / 1e6 / el, el);
          fflush(stdout);
        }
      }
    };
    std::vector<std::thread> th;
    for (unsigned t = 0; t < threads; t++) th.emplace_back(worker);
    for (auto& t : th) t.join();
    double el = now_s() - t0;
    printf("checked %zu spans (%.1f MB in, %.1f MB out) in %.1f s\n", done.load(), in_bytes / 1e6, out_bytes / 1e6, el);
    printf("new decoder: %zu failed, %zu unsupported, %.1f MB/s per thread\n", fails.load(), unsupported.load(),
           t_new_us ? out_bytes / (double)t_new_us : 0.0);
#ifdef KRAKEN_ORACLE
    printf("oracle: %zu failed, %.1f MB/s per thread; mismatches: %zu\n", oracle_fails.load(),
           t_old_us ? out_bytes / (double)t_old_us : 0.0, mismatches.load());
#endif
    return (fails || unsupported || mismatches) ? 1 : 0;
  } catch (const std::exception& e) {
    fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
