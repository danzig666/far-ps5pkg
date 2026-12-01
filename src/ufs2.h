// FreeBSD UFS2 volume images (PS5 .ffpkg backups, PS4 download0 images).
//
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "fs.h"

namespace ps5 {

bool ufs2_probe(Source& s);

class Ufs2Volume : public Volume {
 public:
  static std::unique_ptr<Ufs2Volume> open(SourcePtr src);
  const std::vector<Entry>& entries() const override { return entries_; }
  SourcePtr open(size_t index) override;
  std::wstring kind() const override { return L"UFS2"; }
  u64 phys_size() const override { return phys_; }
  u32 block_size() const { return bsize_; }
  u32 frag_size() const { return fsize_; }

 private:
  struct Dinode {
    u16 mode = 0;
    u64 size = 0;
    i64 mtime = 0, atime = 0, ctime = 0, birthtime = 0;
    i32 mtimensec = 0, atimensec = 0, ctimensec = 0;
    u32 flags = 0;
    i64 db[12] = {}, ib[3] = {};
    u8 raw_inline[120] = {};  // for short symlinks
  };
  Dinode read_inode(u64 ino);
  std::vector<Extent> extents(const Dinode& d);
  Bytes read_all(const Dinode& d);
  void walk(u64 dir_ino, const std::wstring& prefix, int depth);

  SourcePtr src_;
  u32 bsize_ = 0, fsize_ = 0, frag_ = 0, ipg_ = 0, fpg_ = 0, inopb_ = 0;
  i32 iblkno_ = 0;
  u64 phys_ = 0;
  std::vector<Entry> entries_;
  std::vector<u64> inos_;
};

struct Ufs2Options {
  u32 block_size = 65536;
  u32 frag_size = 65536;
  u32 sector_size = 4096;  // only recorded; layout uses fragments
  u32 bytes_per_inode = 262144;
  u64 extra_free = 64ull << 20;  // headroom so the console can mount it read-write
  std::string label;
};

u64 ufs2_image_size(const std::vector<WriteItem>& items, const Ufs2Options& o);
void ufs2_write(const std::vector<WriteItem>& items, const Ufs2Options& o, Sink& out, Progress* prog);

}  // namespace ps5
