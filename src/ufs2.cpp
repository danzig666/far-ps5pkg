// UFS2 reader (FreeBSD FFS v2; superblock at 64 KiB).
//
// SPDX-License-Identifier: GPL-2.0-or-later
#include "ufs2.h"

#include <algorithm>

namespace ps5 {

namespace {
constexpr u32 kUfs2Magic = 0x19540119;
constexpr u64 kSbOff = 65536;
}  // namespace

bool ufs2_probe(Source& s) {
  if (s.size() < kSbOff + 0x560) return false;
  u8 m[4];
  s.read(kSbOff + 0x55C, m, 4);
  return le32(m) == kUfs2Magic;
}

std::unique_ptr<Ufs2Volume> Ufs2Volume::open(SourcePtr src) {
  auto v = std::unique_ptr<Ufs2Volume>(new Ufs2Volume());
  v->src_ = src;
  Bytes sb = src->read_vec(kSbOff, 0x560);
  require(le32(&sb[0x55C]) == kUfs2Magic, "not a UFS2 volume");
  v->iblkno_ = (i32)le32(&sb[0x10]);
  u32 ncg = le32(&sb[0x2C]);
  v->bsize_ = le32(&sb[0x30]);
  v->fsize_ = le32(&sb[0x34]);
  v->frag_ = le32(&sb[0x38]);
  v->inopb_ = le32(&sb[0x78]);
  v->ipg_ = le32(&sb[0xB8]);
  v->fpg_ = le32(&sb[0xBC]);
  u64 fs_size = le64(&sb[0x438]);
  require(v->bsize_ >= 4096 && v->bsize_ <= (1u << 20) && (v->bsize_ & (v->bsize_ - 1)) == 0, "bad UFS2 block size");
  require(v->fsize_ >= 512 && v->fsize_ <= v->bsize_ && v->bsize_ / v->fsize_ == v->frag_, "bad UFS2 fragment size");
  require(v->ipg_ > 0 && v->fpg_ > 0 && ncg > 0, "bad UFS2 cylinder group geometry");
  require(v->inopb_ == v->bsize_ / 256, "unsupported UFS2 inode size");
  v->phys_ = std::min<u64>(fs_size * v->fsize_, src->size());
  Dinode root = v->read_inode(2);
  require((root.mode & 0xF000) == 0x4000, "UFS2 root inode is not a directory");
  v->walk(2, L"", 0);
  return v;
}

Ufs2Volume::Dinode Ufs2Volume::read_inode(u64 ino) {
  u64 cg = ino / ipg_, idx = ino % ipg_;
  u64 frag = cg * fpg_ + (u64)iblkno_ + (idx / inopb_) * frag_;
  u64 off = frag * fsize_ + (idx % inopb_) * 256;
  require(off + 256 <= src_->size(), "UFS2 inode out of range");
  u8 p[256];
  src_->read(off, p, 256);
  Dinode d;
  d.mode = le16(p);
  d.size = le64(p + 16);
  d.atime = (i64)le64(p + 32);
  d.mtime = (i64)le64(p + 40);
  d.ctime = (i64)le64(p + 48);
  d.birthtime = (i64)le64(p + 56);
  d.mtimensec = (i32)le32(p + 64);
  d.atimensec = (i32)le32(p + 68);
  d.ctimensec = (i32)le32(p + 72);
  d.flags = le32(p + 88);
  for (int i = 0; i < 12; i++) d.db[i] = (i64)le64(p + 112 + 8 * i);
  for (int i = 0; i < 3; i++) d.ib[i] = (i64)le64(p + 208 + 8 * i);
  memcpy(d.raw_inline, p + 112, 120);
  return d;
}

std::vector<Extent> Ufs2Volume::extents(const Dinode& d) {
  std::vector<Extent> ext;
  const u64 bs = bsize_, nindir = bsize_ / 8;
  const u64 nblocks = ceil_div(d.size, bs);
  auto add = [&](u64 lb, i64 frag) {
    if (frag == 0) return;  // hole
    u64 len = std::min<u64>(bs, d.size - lb * bs);
    u64 phys = (u64)frag * fsize_;
    require(phys + len <= src_->size() + bs, "UFS2 block out of range");
    if (!ext.empty() && ext.back().physical + ext.back().length == phys &&
        ext.back().logical + ext.back().length == lb * bs)
      ext.back().length += len;
    else
      ext.push_back({lb * bs, phys, len});
  };
  u64 b = 0;
  for (; b < 12 && b < nblocks; b++) add(b, d.db[b]);
  // indirect levels: walk pointer trees
  std::function<void(i64, int)> walk = [&](i64 blk, int level) {
    if (b >= nblocks) return;
    if (blk == 0) {
      // hole covering nindir^level blocks
      u64 span = 1;
      for (int i = 0; i < level; i++) span *= nindir;
      b = std::min<u64>(nblocks, b + span);
      return;
    }
    Bytes ptrs = src_->read_vec((u64)blk * fsize_, (size_t)bs);
    for (u64 i = 0; i < nindir && b < nblocks; i++) {
      i64 p = (i64)le64(&ptrs[i * 8]);
      if (level == 1) add(b++, p);
      else walk(p, level - 1);
    }
  };
  for (int lvl = 0; lvl < 3 && b < nblocks; lvl++) walk(d.ib[lvl], lvl + 1);
  return ext;
}

Bytes Ufs2Volume::read_all(const Dinode& d) {
  require(d.size < (256u << 20), "UFS2 directory too large");
  ExtentSource s(src_, extents(d), d.size);
  return s.read_vec(0, (size_t)d.size);
}

void Ufs2Volume::walk(u64 dir_ino, const std::wstring& prefix, int depth) {
  require(depth < 64, "UFS2 directory tree too deep");
  Dinode d = read_inode(dir_ino);
  Bytes data = read_all(d);
  for (size_t p = 0; p + 8 <= data.size();) {
    u32 ino = le32(&data[p]);
    u16 reclen = le16(&data[p + 4]);
    u8 type = data[p + 6], namlen = data[p + 7];
    if (reclen < 8 || p + reclen > data.size()) {
      // corrupt chunk: skip to the next 512-byte directory block
      p = (size_t)align_up(p + 1, 512);
      continue;
    }
    size_t q = p;
    p += reclen;
    if (!ino || q + 8 + namlen > data.size()) continue;
    std::string name((const char*)&data[q + 8], namlen);
    if (name == "." || name == "..") continue;
    std::wstring wname = utf8_to_wide(name);
    std::wstring path = prefix.empty() ? wname : prefix + L"/" + wname;
    Dinode c = read_inode(ino);
    u16 fmt = c.mode & 0xF000;
    Entry e;
    e.path = path;
    e.mtime = c.mtime ? unix_to_filetime(c.mtime, (u32)std::max(0, c.mtimensec)) : 0;
    e.atime = c.atime ? unix_to_filetime(c.atime, (u32)std::max(0, c.atimensec)) : 0;
    e.ctime = c.birthtime ? unix_to_filetime(c.birthtime) : 0;
    e.unix_mode = c.mode;
    if (fmt == 0x4000 || (fmt == 0 && type == 4)) {
      e.dir = true;
      entries_.push_back(e);
      inos_.push_back(ino);
      walk(ino, path, depth + 1);
    } else if (fmt == 0x8000 || fmt == 0xA000) {
      e.size = c.size;
      if (fmt == 0xA000) e.comment = L"symbolic link";
      entries_.push_back(e);
      inos_.push_back(ino);
    }
  }
}

SourcePtr Ufs2Volume::open(size_t index) {
  Dinode d = read_inode(inos_.at(index));
  if ((d.mode & 0xF000) == 0xA000 && d.size < 120)  // short symlink stored inline
    return std::make_shared<MemSource>(Bytes(d.raw_inline, d.raw_inline + d.size));
  return std::make_shared<ExtentSource>(src_, extents(d), d.size);
}

}  // namespace ps5
