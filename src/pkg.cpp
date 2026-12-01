// PS4 fake PKG ("\x7FCNT") and PS5 debug PKG ("\x7FFIH") reader.
//
// Lists the package's metadata entries under "pkg_metadata/" and the game files of the
// inner PFS image at the root. Fake/debug packages use a passcode-derived EKPFS; the common
// all-zero passcode is tried with every known key schedule.
//
// SPDX-License-Identifier: GPL-2.0-or-later
#include "pkg.h"

#include "crypto.h"
#include "naps.h"
#include "pfs.h"

#include <algorithm>
#include <map>

namespace ps5 {

namespace {

struct IdName { u32 id; const char* name; };
const IdName kNames[] = {
// The name table comes from LibOrbisPkg (LGPL-3.0); builds that must stay GPL-2.0-compatible define
// PS5PKG_NO_ENTRY_NAMES and get "entry_XXXX.bin" names for unnamed metadata entries instead.
#ifndef PS5PKG_NO_ENTRY_NAMES
#include "pkg_names.inc"
#else
    {0, ""},
#endif
};

const char* kMetaDir = "pkg_metadata";

std::string entry_name(u32 id, const std::map<u32, std::string>& table_names) {
  auto it = table_names.find(id);
  if (it != table_names.end() && !it->second.empty()) return it->second;
  for (const auto& n : kNames)
    if (n.id == id) return n.name;
  char buf[32];
  snprintf(buf, sizeof buf, "entry_%04X.bin", id);
  return buf;
}

enum class Hash { Sha256, Sha3 };

Bytes hash(Hash h, const Bytes& d) { return h == Hash::Sha256 ? sha256(d) : sha3_256(d.data(), d.size()); }

// EKPFS-style key: H( H(BE32(index)) || H(content_id padded to 48) || passcode )
Bytes compute_keys(const std::string& cid, const std::string& passcode, u32 index, Hash h) {
  Bytes idx(4);
  putbe32(idx.data(), index);
  Bytes c(48, 0);
  memcpy(c.data(), cid.data(), std::min<size_t>(cid.size(), 48));
  Bytes d;
  Bytes a = hash(h, idx), b = hash(h, c);
  d.insert(d.end(), a.begin(), a.end());
  d.insert(d.end(), b.begin(), b.end());
  d.insert(d.end(), passcode.begin(), passcode.end());
  return hash(h, d);
}

struct KeyCandidate { Bytes ekpfs; bool new_crypt; const wchar_t* label; };

std::vector<KeyCandidate> candidates(const std::string& cid, bool prefer_new) {
  const std::string pass(32, '0');
  std::vector<KeyCandidate> v;
  Bytes k256 = compute_keys(cid, pass, 1, Hash::Sha256);
  Bytes k3 = compute_keys(cid, pass, 1, Hash::Sha3);
  v.push_back({k256, prefer_new, L"passcode 0, SHA-256"});
  v.push_back({k256, !prefer_new, L"passcode 0, SHA-256"});
  v.push_back({k3, true, L"passcode 0, SHA3-256"});
  v.push_back({k3, false, L"passcode 0, SHA3-256"});
  return v;
}

// Opens a PFS image, decrypting it with the first working key candidate if needed.
std::unique_ptr<PfsVolume> open_pfs_any(SourcePtr s, const std::vector<KeyCandidate>& keys, std::wstring* used) {
  PfsHeader h = pfs_read_header(*s);
  if (!(h.mode & kPfsModeEncrypted)) return PfsVolume::open(s);
  for (const auto& k : keys) {
    try {
      auto v = PfsVolume::open(s, &k.ekpfs, k.new_crypt);
      if (used) *used = k.label;
      return v;
    } catch (const FormatError&) {
    }
  }
  throw FormatError("encrypted PFS image: no known key opens it (retail package?)");
}

// PS5 finalized ("data-first") outer image: each 64 KiB block is one AES-XTS unit; data blocks of
// pfs_image.dat use sector = block index, all other blocks sector = bit47 | index; the superblock
// block is plaintext.
class OuterXtsSource : public Source {
 public:
  OuterXtsSource(SourcePtr base, const Bytes& enc_key, u64 sb_block, std::vector<std::pair<u64, u64>> data_ranges)
      : base_(std::move(base)), data_(enc_key.data() + 16), tweak_(enc_key.data()), sb_block_(sb_block),
        ranges_(std::move(data_ranges)), cache_(kBs) {}
  u64 size() const override { return base_->size(); }
  void read(u64 off, void* buf, size_t n) override {
    u8* out = (u8*)buf;
    std::lock_guard<std::mutex> lk(mu_);
    while (n) {
      u64 blk = off / kBs;
      size_t in = (size_t)(off % kBs), k = (size_t)std::min<u64>(n, kBs - in);
      if (blk != cached_) {
        size_t len = (size_t)std::min<u64>(kBs, base_->size() - blk * kBs);
        base_->read(blk * kBs, cache_.data(), len);
        if (blk != sb_block_ && (len & 15) == 0) decrypt(cache_.data(), len, blk);
        cached_ = blk;
      }
      memcpy(out, cache_.data() + in, k);
      out += k; off += k; n -= k;
    }
  }
 private:
  static constexpr u64 kBs = 0x10000;
  void decrypt(u8* p, size_t len, u64 blk) {
    bool data = false;
    for (auto& r : ranges_) if (blk >= r.first && blk < r.second) data = true;
    u8 t[16] = {};
    put64(t, data ? blk : (blk | 0x800000000000ULL));
    tweak_.encrypt(t, 16);
    std::vector<u8> tw(len);
    for (size_t i = 0; i < len; i += 16) {
      memcpy(&tw[i], t, 16);
      u8 carry = 0;
      for (int j = 0; j < 16; j++) { u8 nc = t[j] >> 7; t[j] = (u8)((t[j] << 1) | carry); carry = nc; }
      if (carry) t[0] ^= 0x87;
    }
    for (size_t i = 0; i < len; i++) p[i] ^= tw[i];
    data_.decrypt(p, len);
    for (size_t i = 0; i < len; i++) p[i] ^= tw[i];
  }
  SourcePtr base_;
  Aes128 data_, tweak_;
  u64 sb_block_;
  std::vector<std::pair<u64, u64>> ranges_;
  std::mutex mu_;
  u64 cached_ = ~0ULL;
  Bytes cache_;
};

Bytes enc_key(const Bytes& ekpfs, const u8 seed[16], bool new_crypt) {
  Bytes sd(seed, seed + 16);
  Bytes key = new_crypt ? hmac_sha256(ekpfs, sd) : ekpfs;
  Bytes d(20);
  put32(d.data(), 1);
  memcpy(d.data() + 4, seed, 16);
  return hmac_sha256(key, d);  // [0:16] tweak key, [16:32] data key
}

int find_file(PfsVolume& v, const wchar_t* name) {
  const auto& e = v.entries();
  for (size_t i = 0; i < e.size(); i++)
    if (!e[i].dir && _wcsicmp(e[i].path.c_str(), name) == 0) return (int)i;
  return -1;
}

// Opens a data-first outer PFS (superblock at sb_rel).
std::unique_ptr<PfsVolume> open_data_first(SourcePtr outer, u64 sb_rel, const std::vector<KeyCandidate>& keys,
                                           std::wstring* used) {
  try {
    auto v = PfsVolume::open(outer, nullptr, false, sb_rel, true);
    if (used) *used = L"stored unencrypted";
    return v;
  } catch (const FormatError&) {
  }
  PfsHeader h = pfs_read_header(*outer, sb_rel);
  const u64 sb_block = sb_rel / 0x10000;
  for (const auto& k : keys) {
    Bytes ek = enc_key(k.ekpfs, h.seed, k.new_crypt);
    try {
      auto probe_src = std::make_shared<OuterXtsSource>(outer, ek, sb_block, std::vector<std::pair<u64, u64>>{});
      auto probe = PfsVolume::open(probe_src, nullptr, false, sb_rel, true);
      std::vector<std::pair<u64, u64>> ranges;
      int pi = find_file(*probe, L"pfs_image.dat");
      if (pi >= 0) {
        u64 start = 0, stored = 0, end = sb_block;
        probe->file_span((size_t)pi, start, stored);
        for (size_t i = 0; i < probe->entries().size(); i++) {
          u64 b = 0, st = 0;
          if (probe->file_span(i, b, st) && b > start && b < end) end = b;
        }
        ranges.push_back({start, end});
      }
      auto src = std::make_shared<OuterXtsSource>(outer, ek, sb_block, ranges);
      auto v = PfsVolume::open(src, nullptr, false, sb_rel, true);
      if (used) *used = k.label;
      return v;
    } catch (const FormatError&) {
    }
  }
  throw FormatError("encrypted outer PFS: no known key opens it (retail package?)");
}

}  // namespace

bool pkg_probe(Source& s) {
  if (s.size() < 0x1000) return false;
  u8 m[4];
  s.read(0, m, 4);
  return memcmp(m, "\x7F" "CNT", 4) == 0 || memcmp(m, "\x7F" "FIH", 4) == 0;
}

void PkgVolume::add(const Entry& e, Item it) {
  entries_.push_back(e);
  items_.push_back(std::move(it));
}

void PkgVolume::add_volume(std::unique_ptr<Volume> v, const std::wstring& prefix) {
  Volume* raw = v.get();
  vols_.push_back(std::move(v));
  const auto& es = raw->entries();
  for (size_t i = 0; i < es.size(); i++) {
    Entry e = es[i];
    if (!prefix.empty()) e.path = prefix + L"/" + e.path;
    add(e, {nullptr, i, raw});
  }
}

std::unique_ptr<PkgVolume> PkgVolume::open(SourcePtr src) {
  auto v = std::unique_ptr<PkgVolume>(new PkgVolume());
  v->src_ = src;
  v->phys_ = src->size();
  u8 magic[4];
  src->read(0, magic, 4);
  bool ps5 = memcmp(magic, "\x7F" "FIH", 4) == 0;
  require(ps5 || memcmp(magic, "\x7F" "CNT", 4) == 0, "not a PKG file");

  u64 cnt_off = 0, pfs_off = 0, pfs_size = 0, sb_abs = 0;
  if (ps5) {
    Bytes fih = src->read_vec(0, 0x100);
    pfs_off = le64(&fih[0x10]);
    pfs_size = le64(&fih[0x18]);
    sb_abs = le64(&fih[0x20]);
    cnt_off = le64(&fih[0x58]);
    bool debug = fih[5] == 0x00;
    require(cnt_off + 0x1000 <= src->size(), "PS5 PKG: bad CNT offset");
    v->kind_ = debug ? L"PS5 PKG (debug/fake)" : L"PS5 PKG (retail)";
    Entry fe;
    fe.path = utf8_to_wide(std::string(kMetaDir) + "/fih_header.bin");
    fe.size = std::min<u64>(0x10000, src->size());
    v->add(fe, {std::make_shared<SubSource>(src, 0, fe.size)});
  } else {
    v->kind_ = L"PS4 PKG";
  }
  // CNT header (big-endian)
  Bytes h = src->read_vec(cnt_off, 0x5A0);
  require(memcmp(h.data(), "\x7F" "CNT", 4) == 0, "missing CNT header");
  u32 entry_count = be32(&h[0x10]);
  u32 table_off = be32(&h[0x18]);
  std::string cid((const char*)&h[0x40], strnlen((const char*)&h[0x40], 0x30));
  u64 pfs_flags = be64(&h[0x408]);
  if (!ps5) {
    pfs_off = be64(&h[0x410]);
    pfs_size = be64(&h[0x418]);
    u32 drm = be32(&h[0x70]);
    u32 ctype = be32(&h[0x74]);
    static const std::map<u32, const wchar_t*> kTypes = {{0x1A, L"game"}, {0x1B, L"additional content (data)"},
                                                          {0x1C, L"additional content (no data)"},
                                                          {0x1E, L"theme"}, {0x1F, L"system"}};
    auto t = kTypes.find(ctype);
    if (t != kTypes.end()) v->kind_ += std::wstring(L", ") + t->second;
    if (drm == 0xF) v->kind_ += L", fake";
  }
  v->content_id_ = utf8_to_wide(cid);
  require(entry_count < 100000, "PKG: bad entry count");
  require(cnt_off + table_off + (u64)entry_count * 32 <= src->size(), "PKG: entry table truncated");

  // entry table
  struct Ent { u32 id, name_off, flags1, flags2; u64 off, size; };
  std::vector<Ent> ents;
  Bytes tbl = src->read_vec(cnt_off + table_off, (size_t)entry_count * 32);
  for (u32 i = 0; i < entry_count; i++) {
    const u8* p = &tbl[(size_t)i * 32];
    ents.push_back({be32(p), be32(p + 4), be32(p + 8), be32(p + 12), be32(p + 16), be32(p + 20)});
  }
  std::map<u32, std::string> names;
  for (const auto& e : ents) {
    if (e.id != 0x200) continue;
    if (cnt_off + e.off + e.size > src->size() || e.size > (16u << 20)) break;
    Bytes nt = src->read_vec(cnt_off + e.off, (size_t)e.size);
    for (const auto& x : ents)
      if (x.name_off && x.name_off < nt.size())
        names[x.id] = std::string((const char*)&nt[x.name_off], strnlen((const char*)&nt[x.name_off], nt.size() - x.name_off));
  }
  std::map<std::string, int> seen;
  for (const auto& e : ents) {
    if (cnt_off + e.off + e.size > src->size()) continue;
    std::string n = entry_name(e.id, names);
    if (seen[n]++) n += "." + std::to_string(seen[n]);
    Entry me;
    me.path = utf8_to_wide(std::string(kMetaDir) + "/" + n);
    me.size = e.size;
    if (e.flags1 & 0x80000000u) me.comment = L"encrypted entry";
    v->add(me, {std::make_shared<SubSource>(src, cnt_off + e.off, e.size)});
  }
  {
    Entry he;
    he.path = utf8_to_wide(std::string(kMetaDir) + "/cnt_header.bin");
    he.size = 0x1000;
    v->add(he, {std::make_shared<SubSource>(src, cnt_off, 0x1000)});
  }

  // game files: outer PFS -> pfs_image.dat -> inner PFS
  if (pfs_off && pfs_size && pfs_off + pfs_size <= src->size()) {
    auto outer_src = std::make_shared<SubSource>(src, pfs_off, pfs_size);
    bool new_crypt = (pfs_flags & 0x2000000000000000ULL) != 0 || ps5;
    auto keys = candidates(cid, new_crypt);
    std::wstring used;
    try {
      u64 sb_rel = (ps5 && sb_abs > pfs_off && sb_abs < pfs_off + pfs_size) ? sb_abs - pfs_off : 0;
      auto outer = sb_rel ? open_data_first(outer_src, sb_rel, keys, &used) : open_pfs_any(outer_src, keys, &used);
      std::wstring outer_desc = L"outer PFS: " + outer->kind() + (sb_rel ? L", data-first" : L"") +
                                (used.empty() ? L"" : L" (" + used + L")");
      int inner_idx = find_file(*outer, L"pfs_image.dat");
      bool listed = false;
      if (inner_idx >= 0) {
        // what is inside pfs_image.dat?
        auto raw = outer->open_raw((size_t)inner_idx);
        u8 head[16] = {};
        if (raw->size() >= 16) raw->read(0, head, 16);
        bool pfsc = le32(head) == kPfscMagic;
        bool kraken = pfsc && (le16(head + 4) == 2 || le16(head + 4) == 3);
        bool superblock = (le64(head) == 1 || le64(head) == 2) && le64(head + 8) == kPfsMagic;
        if ((pfsc && !kraken) || superblock) {
          auto inner_src = outer->open((size_t)inner_idx);
          std::wstring used_inner;
          auto inner = open_pfs_any(inner_src, keys, &used_inner);
          v->note_ = outer_desc + L"\ninner PFS: " + inner->kind() +
                     (outer->entry_compressed((size_t)inner_idx) ? L", PFSC-compressed" : L"");
          v->vols_.push_back(std::move(outer));
          v->add_volume(std::move(inner), L"");
          listed = true;
        } else if (int ni = find_file(*outer, L"naps_pkg_layout.dat"); ni >= 0 && !kraken) {
          // PS5 nwonly data-first inner image: NAPS spans (Kraken / raw) + PPR-PFS metadata
          std::wstring why;
          try {
            auto ls = outer->open_raw((size_t)ni);
            require(ls->size() < (1ull << 31), "naps layout too large");
            Bytes layout = ls->read_vec(0, (size_t)ls->size());
            auto img = std::make_shared<NapsImage>(raw, layout);
            // the metadata is normally the last NAPS file: probe file starts from the end, then 0
            std::vector<u64> cand(img->file_offsets().rbegin(), img->file_offsets().rend());
            if (cand.size() > 16) cand.resize(16);
            cand.push_back(0);
            std::unique_ptr<PfsVolume> inner;
            for (u64 off : cand) {
              if (off % 0x10000 || !pfs_probe(*img, off)) continue;
              try {
                inner = PfsVolume::open(img, nullptr, false, off, true);
                break;
              } catch (const FormatError& e) {
                why = utf8_to_wide(e.what());
              }
            }
            require(inner != nullptr, "inner superblock not found");
            v->note_ = outer_desc + L"\ninner PFS: " + inner->kind() + L", NAPS data-first (" +
                       std::to_wstring(img->span_count()) + L" spans, Kraken)";
            v->vols_.push_back(std::move(outer));
            v->add_volume(std::move(inner), L"");
            v->naps_ = img;
            v->naps_stored_ = raw;
            v->naps_layout_ = ls;
            listed = true;
          } catch (const FormatError& e) {
            v->note_ = outer_desc + L"\ninner image (NAPS) could not be opened: " + utf8_to_wide(e.what()) +
                       (why.empty() ? L"" : L" / " + why) + L"; the outer files are shown instead";
          }
        } else {
          v->note_ = outer_desc + (kraken ? L"\ninner image: Kraken-compressed PFSC (not supported yet)"
                                          : L"\ninner image: unknown layout; the outer files are shown instead");
        }
      } else {
        v->note_ = outer_desc;
      }
      if (!listed) {
        // show the outer filesystem itself (raw stored bytes)
        PfsVolume* ov = outer.get();
        v->vols_.push_back(std::move(outer));
        const auto& es = ov->entries();
        for (size_t i = 0; i < es.size(); i++) {
          Entry e = es[i];
          if (!e.dir && ov->entry_compressed(i)) {
            u64 bl = 0, st = 0;
            ov->file_span(i, bl, st);
            e.size = st;
            e.pack_size = st;
            e.comment = L"stored bytes (compressed)";
            v->add(e, {ov->open_raw(i)});
          } else {
            v->add(e, {nullptr, i, ov});
          }
        }
      }
    } catch (const FormatError& e) {
      v->note_ = L"game files not available: " + utf8_to_wide(e.what());
      Entry raw;
      raw.path = utf8_to_wide(std::string(kMetaDir) + "/pfs_image_encrypted.bin");
      raw.size = pfs_size;
      raw.comment = L"outer PFS image (could not be decrypted)";
      v->add(raw, {outer_src});
    }
  }
  // synthesize directory entries for pkg_metadata (and subpaths like app/...)
  {
    std::map<std::wstring, bool> dirs;
    for (const auto& e : v->entries_) {
      auto parts = split_path(e.path);
      std::wstring acc;
      for (size_t i = 0; i + 1 < parts.size(); i++) {
        acc += (i ? L"/" : L"") + parts[i];
        dirs[acc] = true;
      }
    }
    for (const auto& e : v->entries_)
      if (e.dir) dirs.erase(e.path);
    for (auto& d : dirs) {
      Entry de;
      de.path = d.first;
      de.dir = true;
      v->add(de, {});
    }
  }
  return v;
}

SourcePtr PkgVolume::open(size_t index) {
  const Item& it = items_.at(index);
  if (it.vol) return it.vol->open(it.vol_index);
  if (it.src) return it.src;
  throw FormatError("not a file");
}

}  // namespace ps5
