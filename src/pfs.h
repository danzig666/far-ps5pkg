// PlayStation File System (PFS) images and PFSC compressed files.
//
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "fs.h"

namespace ps5 {

constexpr u64 kPfsMagic = 20130315;
constexpr u32 kPfscMagic = 0x43534650;  // "PFSC"

enum : u16 {
  kPfsModeSigned = 1, kPfsMode64 = 2, kPfsModeEncrypted = 4, kPfsModeCaseInsensitive = 8,
  kPfsModePprDirect = 0x10  // PS5 publisher "PPR-PFS": inodes hold an absolute byte offset
};

struct PfsHeader {
  u64 version = 0;
  u16 mode = 0;
  u32 block_size = 0;
  i64 ndblock = 0, dinode_count = 0, dinode_block_count = 0;
  i64 inode_block_start = 0;  // from the superblock's inode-table descriptor (0 = unknown)
  u8 seed[16] = {};
};

bool pfs_probe(Source& s, u64 off = 0);
PfsHeader pfs_read_header(Source& s, u64 off = 0);

// Opens a PFS image. For encrypted images pass the EKPFS (32 bytes).
class PfsVolume : public Volume {
 public:
  // sb_off: superblock position (non-zero for PS5 "data-first" images; block numbers stay
  // relative to the image start). assume_plain: the view is already decrypted (or stored
  // in the clear despite the encrypted mode bit).
  static std::unique_ptr<PfsVolume> open(SourcePtr src, const Bytes* ekpfs = nullptr, bool new_crypt = false,
                                         u64 sb_off = 0, bool assume_plain = false);
  // Stored location of a file (first block) and its stored length; for layout analysis.
  bool file_span(size_t index, u64& first_block, u64& stored);
  // Stored bytes of a file without PFSC decompression.
  SourcePtr open_raw(size_t index);
  const std::vector<Entry>& entries() const override { return entries_; }
  SourcePtr open(size_t index) override;
  std::wstring kind() const override;
  u64 phys_size() const override { return phys_; }
  const PfsHeader& header() const { return hdr_; }
  bool entry_compressed(size_t index) const { return files_[index].compressed; }

 private:
  struct Inode {
    u16 mode = 0;
    u32 flags = 0;
    i64 size = 0, size2 = 0;
    i64 times[4] = {};
    u32 nsec[4] = {};
    u32 blocks = 0;
    i64 db[12] = {}, ib[5] = {};
    i64 data_off = -1;  // PPR-PFS: absolute byte offset of the data
  };
  struct FileRef { u32 ino = 0; bool compressed = false; };
  Inode read_inode(u32 n);
  Bytes read_inode_data(const Inode& ino);
  SourcePtr inode_source(const Inode& ino);
  std::vector<Extent> inode_extents(const Inode& ino);
  void walk(u32 dir_ino, const std::wstring& prefix, int depth);

  SourcePtr src_;   // decrypted view
  PfsHeader hdr_;
  u32 inode_size_ = 0;
  Bytes inode_table_;
  std::vector<Entry> entries_;
  std::vector<FileRef> files_;
  u64 phys_ = 0;
};

// Decompressing view over a PFSC blob.
class PfscSource : public Source {
 public:
  // logical_size: the file's real size (may be smaller than the PFSC padded length).
  PfscSource(SourcePtr blob, u64 logical_size);
  u64 size() const override { return size_; }
  void read(u64 off, void* buf, size_t n) override;
  u64 padded_size() const { return nblocks_ * bs_; }

 private:
  void load_block(u64 idx, u8* out);
  SourcePtr blob_;
  u64 size_ = 0, bs_ = 0, nblocks_ = 0;
  std::vector<u64> offs_;
  std::mutex mu_;
  u64 cached_ = ~0ULL;
  Bytes cache_;
};
bool pfsc_probe(Source& s);

// zlib helpers (miniz)
bool zlib_inflate(const u8* in, size_t n, u8* out, size_t out_n);
// Returns compressed bytes (zlib format); empty if not smaller than limit.
Bytes zlib_deflate(const u8* in, size_t n, int level, size_t limit);

}  // namespace ps5
