// ps5img: command-line front end that drives the format handlers through the same
// 7-Zip COM interfaces ArcLite uses. Useful for testing and for scripting.
//
//   ps5img l <image>                       list
//   ps5img x <image> <outdir>              extract everything
//   ps5img t <image>                       read every file (integrity test)
//   ps5img c [fmt] <image> <srcdir> [-label=X] [-free=MiB] [-inner=exfat|ufs2|pfs] [-x=N] [-store]
//   ps5img c pkg <out.pkg> <srcdir> [-pubcmd=<prospero-pub-cmd.exe>] [-passcode=X] [-level=N]
//            [-chunks=N] [-keystone=keep|new] [-verify] [-keep] [-force]
//                                          PS5 fake package, built by Sony's Publishing Tools
//   ps5img conv <image|pkg> <new image>  copy everything into a new .ffpfsc/.ffpfs/.ffpkg/.exfat
//                                          (from a .pkg, the metadata goes back to sce_sys)
//   ps5img a <image> <srcdir> [dest/]      add / replace files
//   ps5img d <image> <path>...             delete files or directories
//   fmt: ffpkg exfat ffpfsc ffpfs
#include "../src/handler.h"
#include "../src/fs.h"
#include "pkgmake.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace ps5;

static const wchar_t* kFmtNames[kFmtCount] = {L"ffpkg", L"exfat", L"ffpfsc", L"ffpfs", L"pkg"};
static const unsigned kOpenOrder[] = {kFmtPkg, kFmtFfpfsc, kFmtPfs, kFmtExfat, kFmtUfs2};

// ---- file streams ----
class FileStream : public IInStream, public IOutStream, public CMyUnknownImp {
  Z7_COM_UNKNOWN_IMP_2(IInStream, IOutStream)
 public:
  HANDLE h = INVALID_HANDLE_VALUE;
  ~FileStream() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
  bool open_read(const std::wstring& p) {
    h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    return h != INVALID_HANDLE_VALUE;
  }
  bool create(const std::wstring& p) {
    h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    return h != INVALID_HANDLE_VALUE;
  }
  Z7_COM7F_IMF(Read(void* d, UInt32 n, UInt32* got)) override {
    DWORD r = 0;
    BOOL ok = ReadFile(h, d, n, &r, nullptr);
    if (got) *got = r;
    return ok ? S_OK : HRESULT_FROM_WIN32(GetLastError());
  }
  Z7_COM7F_IMF(Write(const void* d, UInt32 n, UInt32* got)) override {
    DWORD r = 0;
    BOOL ok = WriteFile(h, d, n, &r, nullptr);
    if (got) *got = r;
    return ok ? S_OK : HRESULT_FROM_WIN32(GetLastError());
  }
  Z7_COM7F_IMF(Seek(Int64 off, UInt32 origin, UInt64* np)) override {
    LARGE_INTEGER li, out;
    li.QuadPart = off;
    if (!SetFilePointerEx(h, li, &out, origin)) return HRESULT_FROM_WIN32(GetLastError());
    if (np) *np = (UInt64)out.QuadPart;
    return S_OK;
  }
  Z7_COM7F_IMF(SetSize(UInt64 n)) override {
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)n;
    return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && SetEndOfFile(h) ? S_OK : E_FAIL;
  }
};

static std::wstring wstr(const char* s) { return utf8_to_wide(s); }

static void die(const char* fmt, ...) {
  va_list a;
  va_start(a, fmt);
  vfprintf(stderr, fmt, a);
  va_end(a);
  fputc('\n', stderr);
  exit(1);
}

// With PS5IMG_DLL=<path to ps5pkg.format> the handlers come from the DLL's exports
// (CreateObject / GetHandlerProperty2), exactly as ArcLite and 7-Zip load them.
static IInArchive* make_handler(unsigned fmt) {
  static HMODULE dll = [] {
    wchar_t p[MAX_PATH];
    return GetEnvironmentVariableW(L"PS5IMG_DLL", p, MAX_PATH) ? LoadLibraryW(p) : (HMODULE) nullptr;
  }();
  if (!dll) return create_handler(fmt);
  using GetProp2 = HRESULT(WINAPI*)(UInt32, PROPID, PROPVARIANT*);
  using Create = HRESULT(WINAPI*)(const GUID*, const GUID*, void**);
  auto gp = (GetProp2)GetProcAddress(dll, "GetHandlerProperty2");
  auto co = (Create)GetProcAddress(dll, "CreateObject");
  if (!gp || !co) die("DLL lacks exports");
  PROPVARIANT v;
  PropVariantInit(&v);
  if (gp(fmt, NArchive::NHandlerPropID::kClassID, &v) != S_OK || v.vt != VT_BSTR) die("no class id");
  GUID clsid;
  memcpy(&clsid, v.bstrVal, sizeof clsid);
  PropVariantClear(&v);
  void* obj = nullptr;
  if (co(&clsid, &IID_IInArchive, &obj) != S_OK) die("CreateObject failed");
  return (IInArchive*)obj;
}

struct Opened {
  CMyComPtr<IInArchive> arc;
  unsigned fmt = 0;
};

static bool open_image(const std::wstring& path, Opened& o, int force_fmt = -1) {
  for (unsigned f : kOpenOrder) {
    if (force_fmt >= 0 && (unsigned)force_fmt != f) continue;
    CMyComPtr<IInStream> s;
    auto* fs = new FileStream;
    s = fs;
    if (!fs->open_read(path)) die("cannot open %ls", path.c_str());
    CMyComPtr<IInArchive> a;
    a.Attach(make_handler(f));
    if (a->Open(s, nullptr, nullptr) == S_OK) {
      o.arc = a;
      o.fmt = f;
      return true;
    }
  }
  return false;
}

static std::wstring prop_string(IInArchive* a, UInt32 i, PROPID id) {
  PROPVARIANT v;
  PropVariantInit(&v);
  a->GetProperty(i, id, &v);
  std::wstring s = v.vt == VT_BSTR ? v.bstrVal : L"";
  PropVariantClear(&v);
  return s;
}
static u64 prop_num(IInArchive* a, UInt32 i, PROPID id) {
  PROPVARIANT v;
  PropVariantInit(&v);
  a->GetProperty(i, id, &v);
  u64 r = v.vt == VT_UI8 ? v.uhVal.QuadPart : v.vt == VT_UI4 ? v.ulVal : 0;
  return r;
}
static bool prop_flag(IInArchive* a, UInt32 i, PROPID id) {
  PROPVARIANT v;
  PropVariantInit(&v);
  a->GetProperty(i, id, &v);
  return v.vt == VT_BOOL && v.boolVal != VARIANT_FALSE;
}
static u64 prop_ft(IInArchive* a, UInt32 i, PROPID id) {
  PROPVARIANT v;
  PropVariantInit(&v);
  a->GetProperty(i, id, &v);
  return v.vt == VT_FILETIME ? (((u64)v.filetime.dwHighDateTime << 32) | v.filetime.dwLowDateTime) : 0;
}

// ---- extract ----
class ExtractCb : public IArchiveExtractCallback, public CMyUnknownImp {
  Z7_COM_UNKNOWN_IMP_1(IArchiveExtractCallback)
 public:
  IInArchive* arc = nullptr;
  std::wstring outdir;  // empty = test
  int errors = 0;
  u64 total = 0;
  std::wstring cur;
  Z7_COM7F_IMF(SetTotal(UInt64 t)) override { total = t; return S_OK; }
  Z7_COM7F_IMF(SetCompleted(const UInt64*)) override { return S_OK; }
  Z7_COM7F_IMF(GetStream(UInt32 i, ISequentialOutStream** out, Int32 mode)) override {
    *out = nullptr;
    cur = prop_string(arc, i, kpidPath);
    if (outdir.empty() || mode != NArchive::NExtract::NAskMode::kExtract) return S_OK;
    std::wstring full = outdir + L"\\" + cur;
    if (prop_flag(arc, i, kpidIsDir)) {
      SHCreateDirectory(full);
      return S_OK;
    }
    SHCreateDirectory(full.substr(0, full.find_last_of(L'\\')));
    auto* fs = new FileStream;
    CMyComPtr<IOutStream> s = fs;
    if (!fs->create(full)) {
      fprintf(stderr, "cannot create %ls\n", full.c_str());
      errors++;
      return S_OK;
    }
    u64 mt = prop_ft(arc, i, kpidMTime);
    if (mt) {
      FILETIME ft{(DWORD)mt, (DWORD)(mt >> 32)};
      SetFileTime(fs->h, nullptr, nullptr, &ft);
    }
    *out = s.Detach();
    return S_OK;
  }
  Z7_COM7F_IMF(PrepareOperation(Int32)) override { return S_OK; }
  Z7_COM7F_IMF(SetOperationResult(Int32 r)) override {
    if (r != NArchive::NExtract::NOperationResult::kOK) {
      fprintf(stderr, "ERROR %d: %ls\n", (int)r, cur.c_str());
      errors++;
    }
    return S_OK;
  }
  static void SHCreateDirectory(const std::wstring& p) {
    if (p.empty() || CreateDirectoryW(p.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) return;
    auto k = p.find_last_of(L'\\');
    if (k != std::wstring::npos) SHCreateDirectory(p.substr(0, k));
    CreateDirectoryW(p.c_str(), nullptr);
  }
};

// ---- update ----
struct UpItem {
  bool from_old = false;
  UInt32 old_index = 0;
  bool new_props = true;
  std::wstring path;  // archive path
  std::wstring src;   // disk file for new data
  IInArchiveGetStream* from_arc = nullptr;  // or this item of another open image (conv)
  UInt32 from_index = 0;
  bool dir = false;
  u64 size = 0, mtime = 0;
};

class UpdateCb : public IArchiveUpdateCallback, public CMyUnknownImp {
  Z7_COM_UNKNOWN_IMP_1(IArchiveUpdateCallback)
 public:
  std::vector<UpItem> items;
  u64 total = 0, last = 0;
  Z7_COM7F_IMF(SetTotal(UInt64 t)) override { total = t; return S_OK; }
  Z7_COM7F_IMF(SetCompleted(const UInt64* c)) override {
    if (c && total && *c - last > (256ull << 20)) {
      last = *c;
      fprintf(stderr, "\r%3d%%", (int)(*c * 100 / total));
    }
    return S_OK;
  }
  Z7_COM7F_IMF(GetUpdateItemInfo(UInt32 i, Int32* nd, Int32* np, UInt32* old)) override {
    const auto& it = items[i];
    if (nd) *nd = it.from_old ? 0 : 1;
    if (np) *np = it.new_props ? 1 : 0;
    if (old) *old = it.from_old ? it.old_index : (UInt32)(Int32)-1;
    return S_OK;
  }
  Z7_COM7F_IMF(GetProperty(UInt32 i, PROPID id, PROPVARIANT* v)) override {
    const auto& it = items[i];
    v->vt = VT_EMPTY;
    switch (id) {
      case kpidPath: prop_str(v, it.path); break;
      case kpidIsDir: prop_bool(v, it.dir); break;
      case kpidSize: prop_u64(v, it.size); break;
      case kpidMTime: if (it.mtime) prop_time(v, it.mtime); break;
      case kpidIsAnti: prop_bool(v, false); break;
    }
    return S_OK;
  }
  Z7_COM7F_IMF(GetStream(UInt32 i, ISequentialInStream** s)) override {
    *s = nullptr;
    const auto& it = items[i];
    if (it.dir || it.from_old) return S_OK;
    if (it.from_arc) {
      HRESULT hr = it.from_arc->GetStream(it.from_index, s);
      if (hr != S_OK || !*s) {
        fprintf(stderr, "\ncannot read %ls from the source image\n", it.path.c_str());
        return E_FAIL;
      }
      return S_OK;
    }
    auto* fs = new FileStream;
    CMyComPtr<IInStream> st = fs;
    if (!fs->open_read(it.src)) return HRESULT_FROM_WIN32(GetLastError());
    *s = st.Detach();
    return S_OK;
  }
  Z7_COM7F_IMF(SetOperationResult(Int32)) override { return S_OK; }
};

static void scan_dir(const std::wstring& disk, const std::wstring& arcpath, std::vector<UpItem>& out) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((disk + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    std::wstring n = fd.cFileName;
    if (n == L"." || n == L"..") continue;
    UpItem it;
    it.path = arcpath.empty() ? n : arcpath + L"/" + n;
    it.src = disk + L"\\" + n;
    it.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    it.size = ((u64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    it.mtime = ((u64)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
    out.push_back(it);
    if (it.dir) scan_dir(it.src, it.path, out);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}

static int run_update(const std::wstring& target, unsigned fmt, IInArchive* old_arc, UpdateCb* cb,
                      const std::vector<std::pair<std::wstring, std::wstring>>& opts) {
  CMyComPtr<IOutArchive> out;
  CMyComPtr<IInArchive> fresh;
  if (old_arc) {
    if (old_arc->QueryInterface(IID_IOutArchive, (void**)&out) != S_OK) die("format is read-only");
  } else {
    fresh.Attach(make_handler(fmt));
    if (fresh->QueryInterface(IID_IOutArchive, (void**)&out) != S_OK) die("format is read-only");
  }
  if (!opts.empty()) {
    CMyComPtr<ISetProperties> sp;
    out->QueryInterface(IID_ISetProperties, (void**)&sp);
    std::vector<const wchar_t*> names;
    std::vector<PROPVARIANT> vals(opts.size());
    for (size_t i = 0; i < opts.size(); i++) {
      names.push_back(opts[i].first.c_str());
      PropVariantInit(&vals[i]);
      if (!opts[i].second.empty()) prop_str(&vals[i], opts[i].second);
      else prop_bool(&vals[i], true);
    }
    if (sp) sp->SetProperties(names.data(), vals.data(), (UInt32)opts.size());
  }
  std::wstring tmp = target + L".tmp";
  HRESULT hr;
  {
    auto* fs = new FileStream;
    CMyComPtr<IOutStream> os = fs;
    if (!fs->create(tmp)) die("cannot create %ls", tmp.c_str());
    hr = out->UpdateItems(os, (UInt32)cb->items.size(), cb);
  }
  fprintf(stderr, "\r");
  if (hr != S_OK) {
    DeleteFileW(tmp.c_str());
    die("update failed: hr=0x%08lX", (unsigned long)hr);
  }
  out.Release();
  if (old_arc) old_arc->Close();
  if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) die("cannot replace %ls", target.c_str());
  return 0;
}

static std::vector<std::pair<std::wstring, std::wstring>> parse_opts(int argc, wchar_t** argv, int from) {
  std::vector<std::pair<std::wstring, std::wstring>> r;
  for (int i = from; i < argc; i++) {
    std::wstring a = argv[i];
    if (a.size() < 2 || a[0] != L'-') continue;
    auto eq = a.find(L'=');
    r.push_back({a.substr(1, eq == std::wstring::npos ? std::wstring::npos : eq - 1),
                 eq == std::wstring::npos ? L"" : a.substr(eq + 1)});
  }
  return r;
}

int wmain(int argc, wchar_t** argv) {
  if (argc < 3) {
    fprintf(stderr,
            "usage:\n  ps5img l|t <image>\n  ps5img x <image> <outdir> [path...]\n"
            "  ps5img c [ffpkg|exfat|ffpfsc|ffpfs] <image> <srcdir> [-label=X] [-free=MiB] [-inner=exfat|ufs2|pfs] "
            "[-x=level] [-store]\n"
            "  ps5img c pkg <out.pkg> <srcdir> [-pubcmd=<prospero-pub-cmd.exe>] [-passcode=X] [-level=0-9] "
            "[-chunks=N] [-keystone=keep|new] [-verify] [-keep] [-force]\n"
            "  ps5img conv <image or .pkg> <new .ffpfsc|.ffpfs|.ffpkg|.exfat> [-dry] [options of c]\n  ps5img a <image> <srcdir> [destdir]\n  ps5img d <image> <path>...\n");
    return 2;
  }
  std::wstring cmd = argv[1];
  if (cmd == L"l" || cmd == L"t" || cmd == L"x") {
    Opened o;
    if (!open_image(argv[2], o)) die("not a supported image: %ls", argv[2]);
    UInt32 n = 0;
    o.arc->GetNumberOfItems(&n);
    PROPVARIANT v;
    PropVariantInit(&v);
    o.arc->GetArchiveProperty(kpidComment, &v);
    printf("format: %ls\n", format_info(o.fmt).name);
    if (v.vt == VT_BSTR) printf("%ls\n", v.bstrVal);
    PropVariantClear(&v);
    if (cmd == L"l") {
      u64 files = 0, bytes = 0;
      for (UInt32 i = 0; i < n; i++) {
        bool d = prop_flag(o.arc, i, kpidIsDir);
        u64 sz = prop_num(o.arc, i, kpidSize), pk = prop_num(o.arc, i, kpidPackSize);
        printf("%s %14llu %14llu  %ls\n", d ? "D" : "-", sz, pk, prop_string(o.arc, i, kpidPath).c_str());
        if (!d) { files++; bytes += sz; }
      }
      printf("%llu files, %llu bytes\n", files, bytes);
      return 0;
    }
    auto* cb = new ExtractCb;
    CMyComPtr<IArchiveExtractCallback> c = cb;
    cb->arc = o.arc;
    if (cmd == L"x") {
      if (argc < 4) die("missing output dir");
      wchar_t full[MAX_PATH * 4];
      GetFullPathNameW(argv[3], MAX_PATH * 4, full, nullptr);
      cb->outdir = std::wstring(L"\\\\?\\") + full;  // long-path prefix
      ExtractCb::SHCreateDirectory(cb->outdir);
    }
    // optional path filters (prefix match, case-insensitive)
    std::vector<UInt32> sel;
    bool filtered = argc > 4 && cmd == L"x";
    if (filtered) {
      for (UInt32 i = 0; i < n; i++) {
        std::wstring p = prop_string(o.arc, i, kpidPath);
        for (int a = 4; a < argc; a++) {
          std::wstring f = argv[a];
          std::replace(f.begin(), f.end(), L'/', L'\\');
          if (_wcsnicmp(p.c_str(), f.c_str(), f.size()) == 0 && (p.size() == f.size() || p[f.size()] == L'\\')) {
            sel.push_back(i);
            break;
          }
        }
      }
    }
    HRESULT hr = filtered ? o.arc->Extract(sel.data(), (UInt32)sel.size(), 0, c)
                          : o.arc->Extract(nullptr, (UInt32)(Int32)-1, cmd == L"t" ? 1 : 0, c);
    if (hr != S_OK) die("extract failed: hr=0x%08lX", (unsigned long)hr);
    printf("%s: %d errors\n", cmd == L"t" ? "test" : "extract", cb->errors);
    return cb->errors ? 1 : 0;
  }
  if (cmd == L"c") {
    // ps5img c [fmt] <image> <srcdir>: without fmt the image's extension decides
    int fmt = -1, a = 2;
    if (argc > 2)
      for (unsigned i = 0; i < kFmtCount; i++)
        if (_wcsicmp(argv[2], kFmtNames[i]) == 0) fmt = (int)i;
    if (fmt >= 0) {
      a = 3;
    } else if (argc > 2) {
      std::wstring img = argv[2];
      auto dot = img.find_last_of(L'.');
      std::wstring ext = dot == std::wstring::npos ? L"" : img.substr(dot + 1);
      for (unsigned i = 0; i < kFmtCount; i++)
        if (_wcsicmp(ext.c_str(), kFmtNames[i]) == 0) fmt = (int)i;
      if (_wcsicmp(ext.c_str(), L"pfs") == 0) fmt = kFmtPfs;
      if (fmt < 0)
        die("cannot tell the format from '%ls'; use .ffpkg .exfat .ffpfsc .ffpfs, or give it: ps5img c <fmt> <image> <srcdir>",
            argv[2]);
    }
    if (argc < a + 2) die("usage: ps5img c [ffpkg|exfat|ffpfsc|ffpfs|pkg] <image> <srcdir>");
    if (fmt == kFmtPkg) return pkg_make(argv[a], argv[a + 1], parse_opts(argc, argv, a + 2));
    auto* cb = new UpdateCb;
    CMyComPtr<IArchiveUpdateCallback> c = cb;
    scan_dir(argv[a + 1], L"", cb->items);
    return run_update(argv[a], (unsigned)fmt, nullptr, cb, parse_opts(argc, argv, a + 2));
  }
  if (cmd == L"conv") {
    // ps5img conv <source image> <new image> [opts]: copies every file into a new image of the format
    // the new image's extension names, straight from the source (no temporary folder). From a package,
    // the metadata entries a game dump keeps in sce_sys (param.json, icons, pic*, nptitle.dat, playgo-*,
    // trophy2/, uds/, licence files, ...) go back to sce_sys; package-only entries are left out.
    if (argc < 4) die("usage: ps5img conv <source image or .pkg> <new .ffpfsc|.ffpfs|.ffpkg|.exfat> [options of c]");
    std::wstring target = argv[3];
    auto dot = target.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? L"" : target.substr(dot + 1);
    int fmt = -1;
    for (unsigned i = 0; i < kFmtCount; i++)
      if (_wcsicmp(ext.c_str(), kFmtNames[i]) == 0) fmt = (int)i;
    if (_wcsicmp(ext.c_str(), L"pfs") == 0) fmt = kFmtPfs;
    if (fmt < 0 || fmt == kFmtPkg) die("the new image must be .ffpfsc, .ffpfs, .ffpkg or .exfat");
    if (GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) die("%ls already exists", target.c_str());
    Opened o;
    if (!open_image(argv[2], o)) die("not a supported image: %ls", argv[2]);
    CMyComPtr<IInArchiveGetStream> gs;
    if (o.arc->QueryInterface(IID_IInArchiveGetStream, (void**)&gs) != S_OK) die("the source cannot be read file by file");
    UInt32 n = 0;
    o.arc->GetNumberOfItems(&n);
    const bool pkg = o.fmt == kFmtPkg;
    auto lower = [](std::wstring s) {
      CharLowerBuffW(s.data(), (DWORD)s.size());
      return s;
    };
    auto* cb = new UpdateCb;
    CMyComPtr<IArchiveUpdateCallback> c = cb;
    std::map<std::wstring, bool> have;
    size_t to_sys = 0, left = 0, shadowed = 0;
    u64 bytes = 0;
    auto add = [&](UInt32 i, const std::wstring& path) {
      std::wstring key = lower(path);
      bool d = prop_flag(o.arc, i, kpidIsDir);
      if (have.count(key)) {
        if (!d) shadowed++;
        return;
      }
      have[key] = true;
      UpItem it;
      it.path = path;
      it.dir = d;
      it.size = d ? 0 : prop_num(o.arc, i, kpidSize);
      it.mtime = prop_ft(o.arc, i, kpidMTime);
      if (!d) {
        it.from_arc = gs;
        it.from_index = i;
        bytes += it.size;
      }
      cb->items.push_back(it);
    };
    const std::wstring meta = L"pkg_metadata/";
    for (int pass = 0; pass < 2; pass++) {
      for (UInt32 i = 0; i < n; i++) {
        std::wstring p = prop_string(o.arc, i, kpidPath);
        std::replace(p.begin(), p.end(), L'\\', L'/');
        bool is_meta = pkg && (lower(p) + L"/").rfind(meta, 0) == 0;
        if (pass == 0) {
          if (!is_meta) add(i, p);
          continue;
        }
        if (!is_meta) continue;
        std::wstring rest = p.size() > meta.size() ? p.substr(meta.size()) : L"";
        if (rest.empty()) continue;
        std::wstring leaf = rest.substr(rest.find_last_of(L'/') == std::wstring::npos ? 0 : rest.find_last_of(L'/') + 1);
        std::wstring lr = lower(rest);
        if (leaf[0] == L'.' || lr == L"fih_header.bin" || lr == L"cnt_header.bin" || lr == L"imagedigs.dat") {
          if (!prop_flag(o.arc, i, kpidIsDir)) {
            printf("left out: %ls (package only)\n", p.c_str());
            left++;
          }
          continue;
        }
        if (!prop_flag(o.arc, i, kpidIsDir)) to_sys++;
        add(i, L"sce_sys/" + rest);
      }
    }
    size_t files = 0;
    for (auto& it : cb->items) files += it.dir ? 0 : 1;
    printf("%zu files, %llu bytes", files, (unsigned long long)bytes);
    if (pkg) printf("; %zu package metadata files into sce_sys, %zu left out, %zu already in the image", to_sys, left, shadowed);
    printf("\n");
    auto opts = parse_opts(argc, argv, 4);
    bool dry = false;
    for (auto k = opts.begin(); k != opts.end();)
      if (k->first == L"dry") { dry = true; k = opts.erase(k); } else ++k;
    if (dry) {
      for (auto& it : cb->items)
        if (!it.dir) printf("%14llu  %ls\n", (unsigned long long)it.size, it.path.c_str());
      return 0;
    }
    int rc = run_update(target, (unsigned)fmt, nullptr, cb, opts);
    if (rc == 0) printf("wrote %ls\n", target.c_str());
    return rc;
  }
  if (cmd == L"a" || cmd == L"d") {
    Opened o;
    if (!open_image(argv[2], o)) die("not a supported image: %ls", argv[2]);
    UInt32 n = 0;
    o.arc->GetNumberOfItems(&n);
    auto* cb = new UpdateCb;
    CMyComPtr<IArchiveUpdateCallback> c = cb;
    std::vector<UpItem> added;
    std::vector<std::wstring> dels;
    if (cmd == L"a") {
      if (argc < 4) die("missing source dir");
      std::wstring dest = argc > 4 && argv[4][0] != L'-' ? argv[4] : L"";
      while (!dest.empty() && (dest.back() == L'/' || dest.back() == L'\\')) dest.pop_back();
      scan_dir(argv[3], dest, added);
    } else {
      for (int i = 3; i < argc; i++) {
        std::wstring p = argv[i];
        std::replace(p.begin(), p.end(), L'/', L'\\');
        dels.push_back(p);
      }
    }
    auto norm = [](std::wstring s) {
      std::replace(s.begin(), s.end(), L'/', L'\\');
      CharLowerBuffW(s.data(), (DWORD)s.size());
      return s;
    };
    std::map<std::wstring, bool> replaced;
    for (auto& a : added) replaced[norm(a.path)] = true;
    for (UInt32 i = 0; i < n; i++) {
      std::wstring p = prop_string(o.arc, i, kpidPath);
      std::wstring np = norm(p);
      bool del = false;
      for (auto& d : dels) {
        std::wstring nd = norm(d);
        if (np == nd || np.rfind(nd + L"\\", 0) == 0) del = true;
      }
      if (del || replaced.count(np)) continue;
      UpItem it;
      it.from_old = true;
      it.new_props = false;
      it.old_index = i;
      cb->items.push_back(it);
    }
    for (auto& a : added) cb->items.push_back(a);
    return run_update(argv[2], o.fmt, o.arc, cb, parse_opts(argc, argv, 4));
  }
  die("unknown command");
  return 2;
}
