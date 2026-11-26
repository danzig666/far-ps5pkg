// 7-Zip archive handler (IInArchive / IOutArchive) for PS5 package and image formats.
#include "handler.h"

#include "exfat.h"
#include "pfs.h"
#include "pfs_write.h"
#include "pkg.h"
#include "ufs2.h"

#include <algorithm>
#include <map>

namespace ps5 {

// ---------------- format table ----------------

static const unsigned char kSigUfs2[] = {0x19, 0x01, 0x54, 0x19};
static const unsigned char kSigExfat[] = {'E', 'X', 'F', 'A', 'T', ' ', ' ', ' '};
static const unsigned char kSigPfs[] = {0x0B, 0x2A, 0x33, 0x01, 0, 0, 0, 0};
static const unsigned char kSigPkg[] = {4, 0x7F, 'C', 'N', 'T', 4, 0x7F, 'F', 'I', 'H'};

static const FormatInfo kFormats[kFmtCount] = {
    {L"UFS2 (PS5 ffpkg)", L"ffpkg", true, kSigUfs2, sizeof kSigUfs2, 0x10000 + 0x55C, false},
    {L"exFAT", L"exfat", true, kSigExfat, sizeof kSigExfat, 3, false},
    {L"PS5 ffpfsc", L"ffpfsc", true, kSigPfs, sizeof kSigPfs, 8, false},
    {L"PFS", L"ffpfs pfs", true, kSigPfs, sizeof kSigPfs, 8, false},
    {L"PS4/PS5 PKG", L"pkg", false, kSigPkg, sizeof kSigPkg, 0, true},
};

const FormatInfo& format_info(unsigned id) { return kFormats[id]; }

// ---------------- stream adapters ----------------

class InStreamSource : public Source {
 public:
  explicit InStreamSource(IInStream* s) : s_(s) {
    UInt64 end = 0;
    if (s_->Seek(0, STREAM_SEEK_END, &end) != S_OK) throw IoError("seek failed");
    size_ = end;
  }
  u64 size() const override { return size_; }
  void read(u64 off, void* buf, size_t n) override {
    if (off > size_ || n > size_ - off) throw FormatError("read past end of archive");
    std::lock_guard<std::mutex> lk(mu_);
    if (s_->Seek((Int64)off, STREAM_SEEK_SET, nullptr) != S_OK) throw IoError("seek failed");
    u8* p = (u8*)buf;
    while (n) {
      UInt32 k = (UInt32)std::min<size_t>(n, 1u << 30), got = 0;
      HRESULT hr = s_->Read(p, k, &got);
      if (hr != S_OK) throw IoError("read failed", hr);
      if (!got) throw FormatError("unexpected end of archive");
      p += got; n -= got;
    }
  }
 private:
  CMyComPtr<IInStream> s_;
  u64 size_ = 0;
  std::mutex mu_;
};

class OutStreamSink : public Sink {
 public:
  explicit OutStreamSink(ISequentialOutStream* s) : s_(s) {
    s->QueryInterface(IID_IOutStream, (void**)&seek_);
    if (seek_) {
      UInt64 p = 0;
      if (seek_->Seek(0, STREAM_SEEK_CUR, &p) == S_OK) pos_ = p;
    }
  }
  void write(const void* p, size_t n) override {
    const u8* b = (const u8*)p;
    while (n) {
      UInt32 k = (UInt32)std::min<size_t>(n, 1u << 30), got = 0;
      HRESULT hr = s_->Write(b, k, &got);
      if (hr != S_OK) throw IoError("write failed", hr);
      if (!got) throw IoError("write failed (disk full?)");
      b += got; n -= got; pos_ += got;
    }
  }
  bool can_seek() const override { return seek_ != nullptr; }
  void seek(u64 pos) override {
    if (!seek_) throw IoError("output is not seekable");
    if (seek_->Seek((Int64)pos, STREAM_SEEK_SET, nullptr) != S_OK) throw IoError("seek failed");
    pos_ = pos;
  }
  u64 pos() const override { return pos_; }
 private:
  CMyComPtr<ISequentialOutStream> s_;
  CMyComPtr<IOutStream> seek_;
  u64 pos_ = 0;
};

// IInStream over a Source (for nested archives / GetStream).
class SourceInStream : public IInStream, public IStreamGetSize, public CMyUnknownImp {
  Z7_COM_UNKNOWN_IMP_2(IInStream, IStreamGetSize)
 public:
  explicit SourceInStream(SourcePtr s) : s_(std::move(s)) {}
  Z7_COM7F_IMF(Read(void* data, UInt32 size, UInt32* processed)) override {
    if (processed) *processed = 0;
    try {
      u64 left = pos_ < s_->size() ? s_->size() - pos_ : 0;
      UInt32 k = (UInt32)std::min<u64>(size, left);
      if (k) s_->read(pos_, data, k);
      pos_ += k;
      if (processed) *processed = k;
      return S_OK;
    } catch (...) {
      return S_FALSE;
    }
  }
  Z7_COM7F_IMF(Seek(Int64 off, UInt32 origin, UInt64* newpos)) override {
    Int64 base = origin == STREAM_SEEK_SET ? 0 : origin == STREAM_SEEK_CUR ? (Int64)pos_ : (Int64)s_->size();
    if (origin > 2) return STG_E_INVALIDFUNCTION;
    Int64 p = base + off;
    if (p < 0) return HRESULT_WIN32_ERROR_NEGATIVE_SEEK;
    pos_ = (u64)p;
    if (newpos) *newpos = pos_;
    return S_OK;
  }
  Z7_COM7F_IMF(GetSize(UInt64* size)) override {
    *size = s_->size();
    return S_OK;
  }
 private:
  SourcePtr s_;
  u64 pos_ = 0;
};

// SeqReader over an update-callback input stream.
class CallbackReader : public SeqReader {
 public:
  CallbackReader(IArchiveUpdateCallback* cb, UInt32 index) : cb_(cb) {
    ISequentialInStream* s = nullptr;
    HRESULT hr = cb_->GetStream(index, &s);
    if (hr == E_ABORT) throw Cancelled();
    if (hr != S_OK && hr != S_FALSE) throw IoError("cannot open source file", hr);
    s_.Attach(s);
  }
  ~CallbackReader() override {
    if (cb_) cb_->SetOperationResult(NArchive::NUpdate::NOperationResult::kOK);
  }
  size_t read(void* buf, size_t n) override {
    if (!s_) return 0;
    UInt32 got = 0;
    HRESULT hr = s_->Read(buf, (UInt32)std::min<size_t>(n, 1u << 30), &got);
    if (hr == E_ABORT) throw Cancelled();
    if (hr != S_OK) throw IoError("read failed", hr);
    return got;
  }
 private:
  IArchiveUpdateCallback* cb_;
  CMyComPtr<ISequentialInStream> s_;
};

// ---------------- handler ----------------

static bool is_wrapper_candidate(PfsVolume& v) {
  return v.entries().size() == 1 && !v.entries()[0].dir;
}

enum class InnerType { None, Exfat, Ufs2, Pfs };

static InnerType probe_inner(Source& s) {
  if (exfat_probe(s)) return InnerType::Exfat;
  if (ufs2_probe(s)) return InnerType::Ufs2;
  if (pfs_probe(s)) return InnerType::Pfs;
  return InnerType::None;
}

static VolumePtr open_inner(InnerType t, SourcePtr s) {
  switch (t) {
    case InnerType::Exfat: return ExfatVolume::open(s);
    case InnerType::Ufs2: return Ufs2Volume::open(s);
    case InnerType::Pfs: return PfsVolume::open(s);
    default: throw FormatError("unknown inner image");
  }
}

class CHandler : public IInArchive,
                 public IInArchiveGetStream,
                 public IOutArchive,
                 public ISetProperties,
                 public CMyUnknownImp {
  Z7_COM_UNKNOWN_IMP_4(IInArchive, IInArchiveGetStream, IOutArchive, ISetProperties)
  Z7_IFACE_COM7_IMP(IInArchive)
  Z7_IFACE_COM7_IMP(IInArchiveGetStream)
  Z7_IFACE_COM7_IMP(IOutArchive)
  Z7_IFACE_COM7_IMP(ISetProperties)

 public:
  explicit CHandler(unsigned fmt) : fmt_(fmt) {}

 private:
  void open_impl(IInStream* stream);
  void update_impl(ISequentialOutStream* out, UInt32 n, IArchiveUpdateCallback* cb);
  std::wstring title_id_from(const std::vector<WriteItem>& items);

  unsigned fmt_;
  SourcePtr src_;
  VolumePtr outer_;  // PFS wrapper for ffpfsc
  VolumePtr vol_;
  InnerType inner_type_ = InnerType::None;
  std::wstring inner_name_;
  bool inner_compressed_ = true;
  // options
  int level_ = 6;
  unsigned threads_ = 0;
  std::wstring label_;
  u64 extra_free_ = ~0ULL;
  InnerType want_inner_ = InnerType::None;
  bool force_store_ = false;
  u32 ufs_block_ = 0;
};

void CHandler::open_impl(IInStream* stream) {
  src_ = std::make_shared<InStreamSource>(stream);
  switch (fmt_) {
    case kFmtUfs2: vol_ = Ufs2Volume::open(src_); break;
    case kFmtExfat: vol_ = ExfatVolume::open(src_); break;
    case kFmtPkg: vol_ = PkgVolume::open(src_); break;
    case kFmtPfs: {
      auto v = PfsVolume::open(src_);
      if (is_wrapper_candidate(*v)) {
        auto inner = v->open(0);
        if (probe_inner(*inner) != InnerType::None) throw FormatError("wrapped image: use ffpfsc handler");
      }
      vol_ = std::move(v);
      break;
    }
    case kFmtFfpfsc: {
      auto v = PfsVolume::open(src_);
      require(is_wrapper_candidate(*v), "not a single-image PFS container");
      auto inner = v->open(0);
      inner_type_ = probe_inner(*inner);
      require(inner_type_ != InnerType::None, "PFS container does not hold an image");
      inner_name_ = v->entries()[0].path;
      inner_compressed_ = v->entry_compressed(0);
      vol_ = open_inner(inner_type_, inner);
      outer_ = std::move(v);
      break;
    }
    default: throw FormatError("bad format");
  }
}

Z7_COM7F_IMF(CHandler::Open(IInStream* stream, const UInt64*, IArchiveOpenCallback*)) {
  Close();
  try {
    open_impl(stream);
    return S_OK;
  } catch (const FormatError&) {
    Close();
    return S_FALSE;
  } catch (const IoError& e) {
    Close();
    return e.hr ? (HRESULT)e.hr : E_FAIL;
  } catch (const std::bad_alloc&) {
    Close();
    return E_OUTOFMEMORY;
  } catch (...) {
    Close();
    return S_FALSE;
  }
}

Z7_COM7F_IMF(CHandler::Close()) {
  vol_.reset();
  outer_.reset();
  src_.reset();
  inner_type_ = InnerType::None;
  inner_name_.clear();
  return S_OK;
}

Z7_COM7F_IMF(CHandler::GetNumberOfItems(UInt32* n)) {
  *n = vol_ ? (UInt32)vol_->entries().size() : 0;
  return S_OK;
}

static const PROPID kProps[] = {kpidPath, kpidIsDir, kpidSize, kpidPackSize, kpidMTime, kpidCTime, kpidATime,
                                kpidAttrib, kpidPosixAttrib};
static const VARTYPE kPropTypes[] = {VT_BSTR, VT_BOOL, VT_UI8, VT_UI8, VT_FILETIME, VT_FILETIME, VT_FILETIME,
                                     VT_UI4, VT_UI4};
static const PROPID kArcProps[] = {kpidPhySize, kpidComment, kpidVolumeName};
static const VARTYPE kArcPropTypes[] = {VT_UI8, VT_BSTR, VT_BSTR};

Z7_COM7F_IMF(CHandler::GetNumberOfProperties(UInt32* n)) {
  *n = (UInt32)(sizeof kProps / sizeof kProps[0]);
  return S_OK;
}
Z7_COM7F_IMF(CHandler::GetPropertyInfo(UInt32 i, BSTR* name, PROPID* id, VARTYPE* vt)) {
  if (i >= sizeof kProps / sizeof kProps[0]) return E_INVALIDARG;
  *name = nullptr;
  *id = kProps[i];
  *vt = kPropTypes[i];
  return S_OK;
}
Z7_COM7F_IMF(CHandler::GetNumberOfArchiveProperties(UInt32* n)) {
  *n = (UInt32)(sizeof kArcProps / sizeof kArcProps[0]);
  return S_OK;
}
Z7_COM7F_IMF(CHandler::GetArchivePropertyInfo(UInt32 i, BSTR* name, PROPID* id, VARTYPE* vt)) {
  if (i >= sizeof kArcProps / sizeof kArcProps[0]) return E_INVALIDARG;
  *name = nullptr;
  *id = kArcProps[i];
  *vt = kArcPropTypes[i];
  return S_OK;
}

Z7_COM7F_IMF(CHandler::GetArchiveProperty(PROPID id, PROPVARIANT* v)) {
  v->vt = VT_EMPTY;
  if (!vol_) return S_OK;
  try {
    switch (id) {
      case kpidPhySize:
        prop_u64(v, outer_ ? outer_->phys_size() : vol_->phys_size());
        break;
      case kpidComment: {
        std::wstring c = vol_->kind();
        if (outer_) c = outer_->kind() + L" holding " + inner_name_ + L" (" + c + L")";
        if (auto* p = dynamic_cast<PkgVolume*>(vol_.get())) {
          if (!p->content_id().empty()) c += L"\nContent ID: " + p->content_id();
          if (!p->note().empty()) c += L"\n" + p->note();
        }
        prop_str(v, c);
        break;
      }
      case kpidVolumeName:
        if (auto* e = dynamic_cast<ExfatVolume*>(vol_.get()))
          if (!e->label().empty()) prop_str(v, e->label());
        break;
      case kpidMainSubfile:
        break;
    }
  } catch (...) {
  }
  return S_OK;
}

Z7_COM7F_IMF(CHandler::GetProperty(UInt32 index, PROPID id, PROPVARIANT* v)) {
  v->vt = VT_EMPTY;
  if (!vol_ || index >= vol_->entries().size()) return E_INVALIDARG;
  const Entry& e = vol_->entries()[index];
  switch (id) {
    case kpidPath: {
      std::wstring p = e.path;
      std::replace(p.begin(), p.end(), L'/', L'\\');
      prop_str(v, p);
      break;
    }
    case kpidIsDir: prop_bool(v, e.dir); break;
    case kpidSize: if (!e.dir) prop_u64(v, e.size); break;
    case kpidPackSize: if (!e.dir) prop_u64(v, e.pack_size ? e.pack_size : e.size); break;
    case kpidMTime: if (e.mtime) prop_time(v, e.mtime); break;
    case kpidCTime: if (e.ctime) prop_time(v, e.ctime); break;
    case kpidATime: if (e.atime) prop_time(v, e.atime); break;
    case kpidAttrib: {
      u32 a = e.attrib ? e.attrib : (e.dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE);
      if (e.dir) a |= FILE_ATTRIBUTE_DIRECTORY;
      prop_u32(v, a);
      break;
    }
    case kpidPosixAttrib: if (e.unix_mode) prop_u32(v, e.unix_mode); break;
    case kpidComment: if (!e.comment.empty()) prop_str(v, e.comment); break;
  }
  return S_OK;
}

Z7_COM7F_IMF(CHandler::Extract(const UInt32* indices, UInt32 num, Int32 test, IArchiveExtractCallback* cb)) {
  if (!vol_) return E_FAIL;
  const auto& ents = vol_->entries();
  bool all = num == (UInt32)(Int32)-1;
  if (all) num = (UInt32)ents.size();
  u64 total = 0;
  for (UInt32 i = 0; i < num; i++) {
    UInt32 idx = all ? i : indices[i];
    if (idx < ents.size() && !ents[idx].dir) total += ents[idx].size;
  }
  cb->SetTotal(total);
  u64 done = 0;
  Bytes buf(16u << 20);  // large reads let NAPS images decode spans in parallel
  for (UInt32 i = 0; i < num; i++) {
    UInt32 idx = all ? i : indices[i];
    if (idx >= ents.size()) return E_INVALIDARG;
    const Entry& e = ents[idx];
    CMyComPtr<ISequentialOutStream> out;
    Int32 mode = test ? NArchive::NExtract::NAskMode::kTest : NArchive::NExtract::NAskMode::kExtract;
    RINOK(cb->GetStream(idx, &out, mode))
    if (e.dir) {
      RINOK(cb->PrepareOperation(mode))
      RINOK(cb->SetOperationResult(NArchive::NExtract::NOperationResult::kOK))
      continue;
    }
    if (!test && !out) continue;
    RINOK(cb->PrepareOperation(mode))
    Int32 res = NArchive::NExtract::NOperationResult::kOK;
    try {
      SourcePtr s = vol_->open(idx);
      u64 left = s->size(), off = 0;
      while (left) {
        size_t k = (size_t)std::min<u64>(left, buf.size());
        s->read(off, buf.data(), k);
        if (out) {
          UInt32 w = 0;
          HRESULT hr = out->Write(buf.data(), (UInt32)k, &w);
          if (hr != S_OK) return hr;
        }
        off += k; left -= k; done += k;
        RINOK(cb->SetCompleted(&done))
      }
    } catch (const FormatError&) {
      res = NArchive::NExtract::NOperationResult::kDataError;
    } catch (const std::bad_alloc&) {
      return E_OUTOFMEMORY;
    } catch (const IoError& ex) {
      if (ex.hr && ex.hr != E_FAIL) return (HRESULT)ex.hr;
      res = NArchive::NExtract::NOperationResult::kDataError;
    } catch (...) {
      res = NArchive::NExtract::NOperationResult::kDataError;
    }
    out.Release();
    RINOK(cb->SetOperationResult(res))
  }
  return S_OK;
}

Z7_COM7F_IMF(CHandler::GetStream(UInt32 index, ISequentialInStream** stream)) {
  *stream = nullptr;
  if (!vol_ || index >= vol_->entries().size() || vol_->entries()[index].dir) return S_FALSE;
  try {
    CMyComPtr<ISequentialInStream> s = new SourceInStream(vol_->open(index));
    *stream = s.Detach();
    return S_OK;
  } catch (...) {
    return S_FALSE;
  }
}

// ---------------- update ----------------

Z7_COM7F_IMF(CHandler::GetFileTimeType(UInt32* type)) {
  *type = NFileTimeType::kWindows;
  return S_OK;
}

static std::wstring lower(std::wstring s) {
  CharLowerBuffW(s.data(), (DWORD)s.size());
  return s;
}

Z7_COM7F_IMF(CHandler::SetProperties(const wchar_t* const* names, const PROPVARIANT* values, UInt32 n)) {
  for (UInt32 i = 0; i < n; i++) {
    std::wstring name = lower(names[i]);
    const PROPVARIANT& v = values[i];
    auto num = [&](u64 def) -> u64 {
      if (v.vt == VT_UI4) return v.ulVal;
      if (v.vt == VT_UI8) return v.uhVal.QuadPart;
      if (v.vt == VT_BSTR) return _wcstoui64(v.bstrVal, nullptr, 10);
      return def;
    };
    std::wstring str = v.vt == VT_BSTR ? std::wstring(v.bstrVal) : L"";
    if (name == L"x") level_ = (int)std::min<u64>(9, num(6));
    else if (name == L"mt") threads_ = (unsigned)num(0);
    else if (name == L"label") label_ = str;
    else if (name == L"free") extra_free_ = num(0) << 20;  // MiB
    else if (name == L"inner") {
      std::wstring s = lower(str);
      want_inner_ = s == L"ufs2" || s == L"ffpkg" ? InnerType::Ufs2 : s == L"pfs" ? InnerType::Pfs : InnerType::Exfat;
    } else if (name == L"store") force_store_ = true;
    else if (name == L"bs") ufs_block_ = (u32)num(65536);
    // unknown options are ignored (ArcLite passes generic ones)
  }
  return S_OK;
}

std::wstring CHandler::title_id_from(const std::vector<WriteItem>& items) {
  for (const auto& it : items) {
    std::wstring p = lower(it.path);
    std::replace(p.begin(), p.end(), L'\\', L'/');
    if (p != L"sce_sys/param.json" || it.dir || !it.open || it.size > (4u << 20)) continue;
    try {
      auto r = it.open();
      std::string s((size_t)it.size, '\0');
      r->read_full(s.data(), s.size());
      auto k = s.find("\"titleId\"");
      if (k == std::string::npos) continue;
      auto q1 = s.find('"', s.find(':', k) + 1);
      auto q2 = s.find('"', q1 + 1);
      if (q1 == std::string::npos || q2 == std::string::npos || q2 - q1 > 20) continue;
      std::wstring id = utf8_to_wide(s.substr(q1 + 1, q2 - q1 - 1));
      bool ok = !id.empty();
      for (wchar_t c : id) ok = ok && iswalnum(c);
      if (ok) return id;
    } catch (...) {
    }
  }
  return L"";
}

void CHandler::update_impl(ISequentialOutStream* outStream, UInt32 n, IArchiveUpdateCallback* cb) {
  std::vector<WriteItem> items;
  items.reserve(n);
  u64 total = 0;
  for (UInt32 i = 0; i < n; i++) {
    Int32 newData = 0, newProps = 0;
    UInt32 old = 0;
    HRESULT hr = cb->GetUpdateItemInfo(i, &newData, &newProps, &old);
    if (hr != S_OK) throw IoError("GetUpdateItemInfo failed", hr);
    WriteItem w;
    const Entry* oe = nullptr;
    if (!newProps || !newData) {
      if (!vol_ || old >= vol_->entries().size()) throw IoError("bad old item index", E_INVALIDARG);
      oe = &vol_->entries()[old];
    }
    if (newProps) {
      PROPVARIANT p;
      PropVariantInit(&p);
      cb->GetProperty(i, kpidIsAnti, &p);
      bool anti = p.vt == VT_BOOL && p.boolVal != VARIANT_FALSE;
      PropVariantClear(&p);
      if (anti) continue;
      cb->GetProperty(i, kpidPath, &p);
      if (p.vt == VT_BSTR) w.path = p.bstrVal;
      PropVariantClear(&p);
      cb->GetProperty(i, kpidIsDir, &p);
      w.dir = p.vt == VT_BOOL && p.boolVal != VARIANT_FALSE;
      PropVariantClear(&p);
      cb->GetProperty(i, kpidMTime, &p);
      if (p.vt == VT_FILETIME) w.mtime = ((u64)p.filetime.dwHighDateTime << 32) | p.filetime.dwLowDateTime;
      PropVariantClear(&p);
      std::replace(w.path.begin(), w.path.end(), L'\\', L'/');
    } else {
      w.path = oe->path;
      w.dir = oe->dir;
      w.mtime = oe->mtime;
    }
    if (!w.dir) {
      if (newData) {
        PROPVARIANT p;
        PropVariantInit(&p);
        cb->GetProperty(i, kpidSize, &p);
        if (p.vt == VT_UI8) w.size = p.uhVal.QuadPart;
        else if (p.vt == VT_UI4) w.size = p.ulVal;
        PropVariantClear(&p);
        w.open = [cb, i]() -> std::unique_ptr<SeqReader> { return std::make_unique<CallbackReader>(cb, i); };
      } else {
        w.size = oe->size;
        Volume* v = vol_.get();
        UInt32 oi = old;
        w.open = [v, oi]() -> std::unique_ptr<SeqReader> { return std::make_unique<SourceSeqReader>(v->open(oi)); };
      }
      total += w.size;
    }
    if (split_path(w.path).empty()) continue;
    items.push_back(std::move(w));
  }
  cb->SetTotal(total);
  Progress prog;
  prog.total = total;
  prog.report = [cb](u64 done, u64) {
    HRESULT hr = cb->SetCompleted(&done);
    if (hr == E_ABORT) throw Cancelled();
  };
  OutStreamSink out(outStream);

  auto exfat_opts = [&] {
    ExfatOptions o;
    o.label = label_;
    if (o.label.empty())
      if (auto* e = dynamic_cast<ExfatVolume*>(vol_.get())) o.label = e->label();
    if (extra_free_ != ~0ULL) o.extra_free = extra_free_;
    return o;
  };
  auto ufs2_opts = [&] {
    Ufs2Options o;
    if (extra_free_ != ~0ULL) o.extra_free = extra_free_;
    if (ufs_block_) o.block_size = o.frag_size = ufs_block_;
    else if (auto* u = dynamic_cast<Ufs2Volume*>(vol_.get()))
      if (u->block_size() == u->frag_size()) o.block_size = o.frag_size = u->block_size();
    return o;
  };
  PfsWriteOptions po;
  po.zlib_level = level_;
  po.threads = threads_;

  switch (fmt_) {
    case kFmtExfat: exfat_write(items, exfat_opts(), out, &prog); break;
    case kFmtUfs2: ufs2_write(items, ufs2_opts(), out, &prog); break;
    case kFmtPfs: pfs_write_tree(items, po, out, &prog); break;
    case kFmtFfpfsc: {
      InnerType t = want_inner_ != InnerType::None ? want_inner_
                    : inner_type_ != InnerType::None ? inner_type_ : InnerType::Exfat;
      std::wstring name = inner_name_;
      const wchar_t* ext = t == InnerType::Ufs2 ? L".ffpkg" : t == InnerType::Pfs ? L".ffpfs" : L".exfat";
      if (name.empty() || t != inner_type_) {
        std::wstring id = title_id_from(items);
        if (id.empty() && !inner_name_.empty()) id = inner_name_.substr(0, inner_name_.find_last_of(L'.'));
        if (id.empty()) id = L"image";
        name = id + ext;
      }
      u64 raw = 0;
      std::function<void(Sink&)> produce;
      if (t == InnerType::Exfat) {
        auto o = exfat_opts();
        if (extra_free_ == ~0ULL) o.extra_free = 0;
        raw = exfat_image_size(items, o);
        produce = [&, o](Sink& s) { exfat_write(items, o, s, &prog); };
      } else if (t == InnerType::Ufs2) {
        auto o = ufs2_opts();
        raw = ufs2_image_size(items, o);
        produce = [&, o](Sink& s) { ufs2_write(items, o, s, &prog); };
      } else {
        raw = pfs_tree_image_size(items, po);
        produce = [&](Sink& s) { pfs_write_tree(items, po, s, &prog); };
      }
      bool compress = !force_store_ && (inner_compressed_ || inner_type_ == InnerType::None);
      pfs_write_single(name, raw, produce, compress, po, out, &prog);
      break;
    }
    default: throw IoError("this format is read-only", E_NOTIMPL);
  }
}

Z7_COM7F_IMF(CHandler::UpdateItems(ISequentialOutStream* out, UInt32 n, IArchiveUpdateCallback* cb)) {
  if (!format_info(fmt_).update) return E_NOTIMPL;
  try {
    update_impl(out, n, cb);
    return S_OK;
  } catch (const Cancelled&) {
    return E_ABORT;
  } catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
  } catch (const IoError& e) {
    if (e.hr && e.hr != E_FAIL) return (HRESULT)e.hr;
    return E_FAIL;
  } catch (const std::exception&) {
    return E_FAIL;
  }
}

IInArchive* create_handler(unsigned id) {
  if (id >= kFmtCount) return nullptr;
  CHandler* h = new CHandler(id);
  IInArchive* a = h;
  a->AddRef();
  return a;
}

}  // namespace ps5
