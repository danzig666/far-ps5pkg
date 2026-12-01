// SPDX-License-Identifier: GPL-2.0-or-later
#include "pfs.h"

#include "crypto.h"
#include "miniz.h"

#include <algorithm>

namespace ps5 {

bool zlib_inflate(const u8* in, size_t n, u8* out, size_t out_n) {
  size_t r = tinfl_decompress_mem_to_mem(out, out_n, in, n, TINFL_FLAG_PARSE_ZLIB_HEADER);
  if (r == out_n) return true;
  r = tinfl_decompress_mem_to_mem(out, out_n, in, n, 0);  // raw deflate fallback
  return r == out_n;
}

Bytes zlib_deflate(const u8* in, size_t n, int level, size_t limit) {
  mz_ulong cap = (mz_ulong)std::max<size_t>(limit, 64);
  Bytes out(cap);
  int r = mz_compress2(out.data(), &cap, in, (mz_ulong)n, level);
  if (r != MZ_OK || cap >= limit) return {};
  out.resize(cap);
  return out;
}

// ---------------- header ----------------

bool pfs_probe(Source& s, u64 off) {
  if (s.size() < off + 0x400) return false;
  u8 h[0x30];
  s.read(off, h, sizeof h);
  u64 ver = le64(h), magic = le64(h + 8);
  u32 bs = le32(h + 0x20);
  return (ver == 1 || ver == 2) && magic == kPfsMagic && bs >= 0x1000 && bs <= 0x100000 && (bs & (bs - 1)) == 0;
}

PfsHeader pfs_read_header(Source& s, u64 off) {
  require(pfs_probe(s, off), "not a PFS image");
  u8 h[0x380];
  s.read(off, h, sizeof h);
  PfsHeader r;
  r.version = le64(h);
  r.mode = le16(h + 0x1C);
  r.block_size = le32(h + 0x20);
  r.ndblock = (i64)le64(h + 0x38);
  r.dinode_count = (i64)le64(h + 0x30);
  r.dinode_block_count = (i64)le64(h + 0x40);
  r.inode_block_start = (i64)le64(h + 0x50 + 0x68 + 32);  // InodeBlockSig (S64) db[0]
  memcpy(r.seed, h + 0x370, 16);
  require(r.dinode_count > 0 && r.dinode_count < 100000000, "bad PFS inode count");
  require(r.dinode_block_count > 0 && r.dinode_block_count < 10000000, "bad PFS inode block count");
  return r;
}

// ---------------- volume ----------------

std::unique_ptr<PfsVolume> PfsVolume::open(SourcePtr src, const Bytes* ekpfs, bool new_crypt, u64 sb_off,
                                            bool assume_plain) {
  auto v = std::unique_ptr<PfsVolume>(new PfsVolume());
  v->hdr_ = pfs_read_header(*src, sb_off);
  v->phys_ = std::min<u64>(src->size(), (u64)std::max<i64>(v->hdr_.ndblock, 1) * v->hdr_.block_size);
  if ((v->hdr_.mode & kPfsModeEncrypted) && !assume_plain) {
    if (sb_off) throw FormatError("encrypted PFS with a relocated superblock needs a decrypted view");
    if (!ekpfs || ekpfs->size() != 32) throw FormatError("PFS image is encrypted (key unknown)");
    Bytes key = *ekpfs;
    Bytes seed(v->hdr_.seed, v->hdr_.seed + 16);
    if (new_crypt) key = hmac_sha256(key, seed);
    Bytes d(4 + 16);
    put32(d.data(), 1);
    memcpy(d.data() + 4, seed.data(), 16);
    Bytes enc = hmac_sha256(key, d);
    // tweak = enc[0:16], data = enc[16:32]
    v->src_ = std::make_shared<XtsSource>(src, enc.data() + 16, enc.data(), 0x1000,
                                          v->hdr_.block_size / 0x1000);
  } else {
    v->src_ = src;
  }
  const auto& h = v->hdr_;
  if (h.mode & kPfsModeSigned)
    v->inode_size_ = (h.mode & kPfsMode64) ? 0x310 : 0x2C8;
  else {
    if (h.mode & kPfsMode64) throw FormatError("unsigned 64-bit PFS inodes are not supported");
    v->inode_size_ = 0xA8;
  }
  u64 per_block = h.block_size / v->inode_size_;
  require((u64)h.dinode_count <= per_block * (u64)h.dinode_block_count, "PFS inode table too small");
  u64 tbl = (u64)h.dinode_block_count * h.block_size;
  u64 tbl_off = sb_off + h.block_size;
  if (h.inode_block_start > 0 && (u64)h.inode_block_start * h.block_size + tbl <= v->src_->size())
    tbl_off = (u64)h.inode_block_start * h.block_size;
  require(tbl_off + tbl <= v->src_->size(), "PFS image truncated (inode table)");
  v->inode_table_ = v->src_->read_vec(tbl_off, (size_t)tbl);

  // superroot is inode 0: find "uroot"
  Inode sr = v->read_inode(0);
  require((sr.mode & 0x4000) != 0, "PFS superroot is not a directory");
  Bytes srd = v->read_inode_data(sr);
  u32 uroot = ~0u;
  for (size_t p = 0; p + 16 <= srd.size();) {
    u32 ino = le32(&srd[p]);
    i32 nlen = (i32)le32(&srd[p + 8]), esz = (i32)le32(&srd[p + 12]);
    if (esz == 0) {
      p = (size_t)align_up(p + 1, h.block_size);
      continue;
    }
    require(esz >= 16 && nlen >= 0 && p + 16 + (size_t)nlen <= srd.size(), "bad PFS dirent");
    std::string name((const char*)&srd[p + 16], (size_t)nlen);
    if (name == "uroot") uroot = ino;
    p += (size_t)esz;
  }
  // publisher PPR-PFS images use inode 0 as the user root directly
  if (uroot == ~0u) uroot = 0;
  v->walk(uroot, L"", 0);
  return v;
}

PfsVolume::Inode PfsVolume::read_inode(u32 n) {
  require(n < (u64)hdr_.dinode_count, "PFS inode number out of range");
  u64 per_block = hdr_.block_size / inode_size_;
  u64 off = (n / per_block) * hdr_.block_size + (n % per_block) * inode_size_;
  const u8* p = &inode_table_[(size_t)off];
  Inode r;
  r.mode = le16(p);
  r.flags = le32(p + 4);
  r.size = (i64)le64(p + 8);
  r.size2 = (i64)le64(p + 0x10);
  for (int i = 0; i < 4; i++) r.times[i] = (i64)le64(p + 0x18 + 8 * i);
  for (int i = 0; i < 4; i++) r.nsec[i] = le32(p + 0x38 + 4 * i);
  r.blocks = le32(p + 0x60);
  if (inode_size_ == 0xA8 && (hdr_.mode & kPfsModePprDirect)) {
    r.data_off = (i64)le64(p + 0x60);
    r.blocks = (u32)ceil_div((u64)std::max<i64>(r.size, 0), hdr_.block_size);
  } else if (inode_size_ == 0xA8) {
    for (int i = 0; i < 12; i++) r.db[i] = (i32)le32(p + 0x64 + 4 * i);
    for (int i = 0; i < 5; i++) r.ib[i] = (i32)le32(p + 0x94 + 4 * i);
  } else if (inode_size_ == 0x2C8) {
    for (int i = 0; i < 12; i++) r.db[i] = (i32)le32(p + 0x64 + 36 * i + 32);
    for (int i = 0; i < 5; i++) r.ib[i] = (i32)le32(p + 0x64 + 36 * (12 + i) + 32);
  } else {
    for (int i = 0; i < 12; i++) r.db[i] = (i64)le64(p + 0x68 + 40 * i + 32);
    for (int i = 0; i < 5; i++) r.ib[i] = (i64)le64(p + 0x68 + 40 * (12 + i) + 32);
  }
  return r;
}

std::vector<Extent> PfsVolume::inode_extents(const Inode& ino) {
  const u64 bs = hdr_.block_size;
  // `size` is the stored length (the PFSC blob for compressed files)
  u64 stored = (u64)std::max<i64>(0, ino.size);
  u64 nblocks = ino.blocks;
  if (nblocks < ceil_div(stored, bs)) nblocks = ceil_div(stored, bs);
  std::vector<Extent> ext;
  if (ino.data_off >= 0) {
    if (stored) ext.push_back({0, (u64)ino.data_off, stored});
    return ext;
  }
  auto add = [&](u64 logical_block, i64 phys_block) {
    require(phys_block >= 0 && (u64)phys_block * bs < src_->size() + bs, "PFS block pointer out of range");
    if (!ext.empty() && ext.back().physical + ext.back().length == (u64)phys_block * bs &&
        ext.back().logical + ext.back().length == logical_block * bs)
      ext.back().length += bs;
    else
      ext.push_back({logical_block * bs, (u64)phys_block * bs, bs});
  };
  bool contiguous = nblocks <= 1 || ino.db[1] == -1 || !(hdr_.mode & kPfsModeSigned);
  if (contiguous) {
    if (nblocks) ext.push_back({0, (u64)ino.db[0] * bs, nblocks * bs});
  } else {
    // signed images: direct, single indirect, double indirect pointer blocks
    const bool s64 = inode_size_ == 0x310;
    const u64 esz = s64 ? 40 : 36;
    const u64 per = bs / esz;
    u64 b = 0;
    for (; b < 12 && b < nblocks; b++) add(b, ino.db[b]);
    auto ptr_at = [&](i64 blk, u64 i) -> i64 {
      u8 tmp[8] = {};
      src_->read((u64)blk * bs + i * esz + 32, tmp, s64 ? 8 : 4);
      return s64 ? (i64)le64(tmp) : (i64)(i32)le32(tmp);
    };
    if (b < nblocks) {
      Bytes ind = src_->read_vec((u64)ino.ib[0] * bs, (size_t)bs);
      for (u64 i = 0; i < per && b < nblocks; i++, b++)
        add(b, s64 ? (i64)le64(&ind[i * esz + 32]) : (i64)(i32)le32(&ind[i * esz + 32]));
    }
    if (b < nblocks) {
      Bytes l1 = src_->read_vec((u64)ino.ib[1] * bs, (size_t)bs);
      for (u64 j = 0; j < per && b < nblocks; j++) {
        i64 blk = s64 ? (i64)le64(&l1[j * esz + 32]) : (i64)(i32)le32(&l1[j * esz + 32]);
        Bytes l2 = src_->read_vec((u64)blk * bs, (size_t)bs);
        for (u64 i = 0; i < per && b < nblocks; i++, b++)
          add(b, s64 ? (i64)le64(&l2[i * esz + 32]) : (i64)(i32)le32(&l2[i * esz + 32]));
      }
      (void)ptr_at;
    }
    require(b >= nblocks, "PFS file too large for supported indirect levels");
  }
  return ext;
}

SourcePtr PfsVolume::inode_source(const Inode& ino) {
  u64 stored = (u64)std::max<i64>(0, ino.size);
  auto ext = inode_extents(ino);
  // clamp final extent to the stored size
  for (auto& e : ext)
    if (e.logical + e.length > stored) e.length = stored > e.logical ? stored - e.logical : 0;
  return std::make_shared<ExtentSource>(src_, std::move(ext), stored);
}

Bytes PfsVolume::read_inode_data(const Inode& ino) {
  auto s = inode_source(ino);
  require(s->size() < (256u << 20), "PFS directory too large");
  return s->read_vec(0, (size_t)s->size());
}

void PfsVolume::walk(u32 dir_ino, const std::wstring& prefix, int depth) {
  require(depth < 64, "PFS directory tree too deep");
  Inode d = read_inode(dir_ino);
  Bytes data = read_inode_data(d);
  for (size_t p = 0; p + 16 <= data.size();) {
    u32 ino = le32(&data[p]);
    i32 type = (i32)le32(&data[p + 4]);
    i32 nlen = (i32)le32(&data[p + 8]), esz = (i32)le32(&data[p + 12]);
    if (esz == 0) {
      // rest of this block is empty; continue at next block
      p = (size_t)align_up(p + 1, hdr_.block_size);
      continue;
    }
    require(esz >= 16 && nlen >= 0 && p + 16 + (size_t)nlen <= data.size(), "bad PFS dirent");
    std::string name((const char*)&data[p + 16], (size_t)nlen);
    p += (size_t)esz;
    if (type == 4 || type == 5 || name == "." || name == "..") continue;
    std::wstring wname = utf8_to_wide(name);
    std::wstring path = prefix.empty() ? wname : prefix + L"/" + wname;
    Inode ci = read_inode(ino);
    Entry e;
    e.path = path;
    e.mtime = ci.times[1] ? unix_to_filetime(ci.times[1], ci.nsec[1]) : 0;
    e.ctime = ci.times[3] ? unix_to_filetime(ci.times[3], ci.nsec[3]) : 0;
    e.atime = ci.times[0] ? unix_to_filetime(ci.times[0], ci.nsec[0]) : 0;
    e.unix_mode = ci.mode;
    if (type == 3 || (ci.mode & 0x4000)) {
      e.dir = true;
      entries_.push_back(e);
      files_.push_back({ino, false});
      walk(ino, path, depth + 1);
    } else {
      bool comp = (ci.flags & 1) != 0;
      if (comp) {
        // size = stored PFSC length, size2 ("size_compressed") = logical length
        e.size = (u64)std::max<i64>(0, ci.size2);
        e.pack_size = (u64)std::max<i64>(0, ci.size);
      } else {
        e.size = (u64)ci.size;
      }
      entries_.push_back(e);
      files_.push_back({ino, comp});
    }
  }
}

bool PfsVolume::file_span(size_t index, u64& first_block, u64& stored) {
  const auto& f = files_.at(index);
  if (entries_[index].dir) return false;
  Inode ino = read_inode(f.ino);
  first_block = (u64)std::max<i64>(0, ino.db[0]);
  stored = (u64)std::max<i64>(0, ino.size);
  return true;
}

SourcePtr PfsVolume::open_raw(size_t index) { return inode_source(read_inode(files_.at(index).ino)); }

SourcePtr PfsVolume::open(size_t index) {
  const auto& f = files_.at(index);
  Inode ino = read_inode(f.ino);
  if (!f.compressed) return inode_source(ino);
  auto blob = inode_source(ino);
  return std::make_shared<PfscSource>(blob, entries_[index].size);
}

std::wstring PfsVolume::kind() const {
  std::wstring k = hdr_.version == 2 ? L"PFS v2 (PS5)" : L"PFS v1 (PS4)";
  if (hdr_.mode & kPfsModeSigned) k += L", signed";
  if (hdr_.mode & kPfsModeEncrypted) k += L", encrypted";
  return k;
}

// ---------------- PFSC ----------------

bool pfsc_probe(Source& s) {
  if (s.size() < 0x30) return false;
  u8 h[0x30];
  s.read(0, h, sizeof h);
  return le32(h) == kPfscMagic;
}

PfscSource::PfscSource(SourcePtr blob, u64 logical_size) : blob_(std::move(blob)) {
  u8 h[0x30];
  require(blob_->size() >= 0x30, "PFSC header truncated");
  blob_->read(0, h, sizeof h);
  require(le32(h) == kPfscMagic, "bad PFSC magic");
  bs_ = le32(h + 0x0C);
  u64 tbl = le64(h + 0x18), data = le64(h + 0x20), len = le64(h + 0x28);
  require(bs_ >= 0x1000 && bs_ <= 0x100000, "bad PFSC block size");
  nblocks_ = ceil_div(len, bs_);
  require(tbl + (nblocks_ + 1) * 8 <= blob_->size(), "PFSC offset table truncated");
  (void)data;
  offs_.resize((size_t)nblocks_ + 1);
  blob_->read(tbl, offs_.data(), offs_.size() * 8);
  for (size_t i = 0; i + 1 < offs_.size(); i++) require(offs_[i] <= offs_[i + 1], "PFSC offsets not monotonic");
  require(offs_.back() <= blob_->size(), "PFSC data truncated");
  size_ = logical_size ? std::min(logical_size, nblocks_ * bs_) : nblocks_ * bs_;
  cache_.resize((size_t)bs_);
}

void PfscSource::load_block(u64 idx, u8* out) {
  u64 a = offs_[(size_t)idx], b = offs_[(size_t)idx + 1];
  u64 len = b - a;
  if (len == bs_) {
    blob_->read(a, out, (size_t)bs_);
  } else if (len > bs_ || len == 0) {
    memset(out, 0, (size_t)bs_);
  } else {
    Bytes in = blob_->read_vec(a, (size_t)len);
    if (!zlib_inflate(in.data(), in.size(), out, (size_t)bs_)) throw FormatError("PFSC block failed to decompress");
  }
}

void PfscSource::read(u64 off, void* buf, size_t n) {
  if (off > size_ || n > size_ - off) throw FormatError("read past end of PFSC file");
  u8* out = (u8*)buf;
  std::lock_guard<std::mutex> lk(mu_);
  while (n) {
    u64 blk = off / bs_;
    size_t in = (size_t)(off % bs_);
    size_t k = (size_t)std::min<u64>(n, bs_ - in);
    if (in == 0 && k == bs_) {
      load_block(blk, out);
    } else {
      if (cached_ != blk) {
        load_block(blk, cache_.data());
        cached_ = blk;
      }
      memcpy(out, cache_.data() + in, k);
    }
    out += k; off += k; n -= k;
  }
}

}  // namespace ps5
