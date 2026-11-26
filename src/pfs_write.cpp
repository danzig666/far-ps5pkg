// PFS image writer (unsigned layout as produced by MkPFS / LibOrbisPkg).
#include "pfs_write.h"

#include "pfs.h"

#include <windows.h>
#include <algorithm>
#include <map>
#include <thread>

namespace ps5 {

namespace {

constexpr u32 kD32 = 0xA8;
constexpr u16 kModeDir = 0x4000, kModeFile = 0x8000, kRX = 0x16D;  // r-x for u/g/o
constexpr u32 kFlagCompressed = 0x1, kFlagReadonly = 0x10, kFlagInternal = 0x20000;
constexpr int kDirentMax = 280;

struct Ino {
  u16 mode = 0, nlink = 1;
  u32 flags = kFlagReadonly;
  i64 size = 0, size2 = 0;
  u32 blocks = 1;
  i64 start = 0;
};

void put_inode(u8* p, const Ino& n, i64 now) {
  memset(p, 0, kD32);
  put16(p, n.mode);
  put16(p + 2, n.nlink);
  put32(p + 4, n.flags);
  put64(p + 8, (u64)n.size);
  put64(p + 0x10, (u64)n.size2);
  for (int i = 0; i < 4; i++) put64(p + 0x18 + 8 * i, (u64)now);
  put32(p + 0x60, n.blocks);
  put32(p + 0x64, (u32)n.start);
  for (int i = 1; i < 12; i++) put32(p + 0x64 + 4 * i, 0xFFFFFFFF);
}

Bytes header_block(const PfsWriteOptions& o, u64 inode_count, u64 inode_blocks, u64 ndblock, i64 now) {
  Bytes h(o.block_size, 0);
  u8* p = h.data();
  put64(p, o.version);
  put64(p + 8, kPfsMagic);
  p[0x1A] = 1;  // readonly
  put16(p + 0x1C, (u16)(o.case_insensitive ? kPfsModeCaseInsensitive : 0));
  put32(p + 0x20, o.block_size);
  put64(p + 0x28, 1);
  put64(p + 0x30, inode_count);
  put64(p + 0x38, ndblock);
  put64(p + 0x40, inode_blocks);
  // InodeBlockSig: an S64 inode describing the inode table
  u8* s = p + 0x50;
  put16(s + 2, 1);
  put32(s + 4, kFlagReadonly);
  put64(s + 8, inode_blocks * o.block_size);
  put64(s + 0x10, inode_blocks * o.block_size);
  for (int i = 0; i < 4; i++) put64(s + 0x18 + 8 * i, (u64)now);
  put32(s + 0x60, (u32)inode_blocks);
  put64(s + 0x68 + 32, 1);  // db[0] = block 1
  put32(p + 0x368, 1);
  return h;
}

// dirents, LibOrbisPkg-style: never let an entry straddle a block boundary
void add_dirent(Bytes& b, u32 bs, u32 ino, i32 type, const std::string& name) {
  size_t esz = (size_t)align_up(name.size() + 17, 8);
  size_t in = b.size() % bs;
  if (in > bs - kDirentMax) b.resize(b.size() + (bs - in), 0);
  size_t at = b.size();
  b.resize(at + esz, 0);
  put32(&b[at], ino);
  put32(&b[at + 4], (u32)type);
  put32(&b[at + 8], (u32)name.size());
  put32(&b[at + 12], (u32)esz);
  memcpy(&b[at + 16], name.data(), name.size());
}

u32 fpt_hash(const std::string& path, bool ci) {
  u32 h = 0;
  for (unsigned char c : path) h = (u32)(ci ? toupper(c) : c) + 31 * h;
  return h;
}

std::string ascii_name(const std::wstring& w) {
  std::string s;
  for (wchar_t c : w) {
    if (c < 0x20 || c > 0x7E) throw IoError("PFS images only support ASCII file names: " + wide_to_utf8(w));
    s += (char)c;
  }
  return s;
}

struct TreeLayout {
  std::unique_ptr<TreeNode> tree;
  std::vector<TreeNode*> dirs;   // uroot first, then other dirs (sorted pre-order)
  std::vector<TreeNode*> files;  // sorted pre-order
  std::vector<Ino> inodes;
  Bytes fpt, collision;
  bool has_collision = false;
  u64 inode_blocks = 0, ndblock = 0;
  u32 uroot_ino = 2;
};

TreeLayout layout_tree(const std::vector<WriteItem>& items, const PfsWriteOptions& o) {
  TreeLayout L;
  const u32 bs = o.block_size;
  L.tree = build_tree(items, true);
  // gather (dirs pre-order, files grouped after dirs)
  std::vector<std::pair<std::string, TreeNode*>> all;  // full path for hashing
  std::function<void(TreeNode*, const std::string&)> rec = [&](TreeNode* n, const std::string& prefix) {
    for (auto& k : n->kids) {
      std::string p = prefix + "/" + ascii_name(k->name);
      all.push_back({p, k.get()});
      if (k->dir) rec(k.get(), p);
    }
  };
  rec(L.tree.get(), "");
  L.dirs.push_back(L.tree.get());
  for (auto& a : all) if (a.second->dir) L.dirs.push_back(a.second);
  for (auto& a : all) if (!a.second->dir) L.files.push_back(a.second);

  // collision detection
  std::map<u32, std::vector<std::pair<std::string, TreeNode*>>> by_hash;
  for (auto& a : all) by_hash[fpt_hash(a.first, o.case_insensitive)].push_back(a);
  for (auto& kv : by_hash) if (kv.second.size() > 1) L.has_collision = true;

  // inode numbers: 0 superroot, 1 fpt, [2 collision], uroot, dirs, files
  u32 next = 2;
  u32 coll_ino = 0;
  if (L.has_collision) coll_ino = next++;
  L.uroot_ino = next++;
  L.tree->id = L.uroot_ino;
  for (size_t i = 1; i < L.dirs.size(); i++) L.dirs[i]->id = next++;
  for (auto* f : L.files) f->id = next++;
  L.inodes.resize(next);

  // fpt + collision resolver
  for (auto& kv : by_hash) {
    u32 val;
    if (kv.second.size() == 1) {
      val = (u32)kv.second[0].second->id | (kv.second[0].second->dir ? 0x20000000u : 0);
    } else {
      val = 0x80000000u | (u32)L.collision.size();
      for (auto& e : kv.second) {
        Bytes d;
        size_t esz = (size_t)align_up(e.first.size() + 17, 8);
        d.resize(esz, 0);
        put32(&d[0], (u32)e.second->id);
        put32(&d[4], e.second->dir ? 3 : 2);
        put32(&d[8], (u32)e.first.size());
        put32(&d[12], (u32)esz);
        memcpy(&d[16], e.first.data(), e.first.size());
        L.collision.insert(L.collision.end(), d.begin(), d.end());
      }
      L.collision.resize(L.collision.size() + 0x18, 0);
    }
    u8 rec8[8];
    put32(rec8, kv.first);
    put32(rec8 + 4, val);
    L.fpt.insert(L.fpt.end(), rec8, rec8 + 8);
  }

  // directory blobs
  for (auto* d : L.dirs) {
    Bytes& b = d->blob;
    u32 self = (u32)d->id;
    u32 parent = d->parent ? (u32)d->parent->id : self;
    add_dirent(b, bs, self, 4, ".");
    add_dirent(b, bs, parent, 5, "..");
    for (auto& k : d->kids)
      if (k->dir) add_dirent(b, bs, (u32)k->id, 3, ascii_name(k->name));
    for (auto& k : d->kids)
      if (!k->dir) add_dirent(b, bs, (u32)k->id, 2, ascii_name(k->name));
  }

  L.inode_blocks = ceil_div(next, bs / kD32);
  u64 blk = 1 + L.inode_blocks;
  Ino& sr = L.inodes[0];
  sr.mode = kModeDir | kRX; sr.flags = kFlagInternal | kFlagReadonly; sr.size = sr.size2 = bs; sr.blocks = 1;
  sr.start = (i64)blk++;
  Ino& fi = L.inodes[1];
  fi.mode = kModeFile | kRX; fi.flags = kFlagInternal | kFlagReadonly;
  fi.size = fi.size2 = (i64)L.fpt.size();
  fi.blocks = (u32)std::max<u64>(1, ceil_div(L.fpt.size(), bs));
  fi.start = (i64)blk; blk += fi.blocks;
  if (L.has_collision) {
    Ino& ci = L.inodes[coll_ino];
    ci.mode = kModeFile | kRX; ci.flags = kFlagInternal | kFlagReadonly;
    ci.size = ci.size2 = (i64)L.collision.size();
    ci.blocks = (u32)std::max<u64>(1, ceil_div(L.collision.size(), bs));
    ci.start = (i64)blk; blk += ci.blocks;
  } else {
    blk += 1;  // reserved empty block
  }
  for (auto* d : L.dirs) {
    Ino& n = L.inodes[d->id];
    n.mode = kModeDir | kRX;
    n.flags = kFlagReadonly;
    u32 subdirs = 0;
    for (auto& k : d->kids) if (k->dir) subdirs++;
    n.nlink = (u16)std::min<u32>(0xFFFF, (d == L.tree.get() ? 3 : 2) + subdirs);
    n.blocks = (u32)std::max<u64>(1, ceil_div(d->blob.size(), bs));
    n.size = n.size2 = (i64)n.blocks * bs;
    n.start = (i64)blk; blk += n.blocks;
  }
  for (auto* f : L.files) {
    Ino& n = L.inodes[f->id];
    u64 sz = f->item ? f->item->size : 0;
    n.mode = kModeFile | kRX;
    n.flags = kFlagReadonly;
    n.size = n.size2 = (i64)sz;
    n.blocks = (u32)std::max<u64>(1, ceil_div(sz, bs));
    n.start = (i64)blk; blk += n.blocks;
  }
  if (blk > 0x7FFFFFFF) throw IoError("image too large for PFS 32-bit block pointers");
  L.ndblock = blk;
  return L;
}

void write_inode_table(Sink& out, const std::vector<Ino>& inodes, u32 bs, u64 inode_blocks, i64 now) {
  Bytes t((size_t)(inode_blocks * bs), 0);
  u64 per = bs / kD32;
  for (size_t i = 0; i < inodes.size(); i++)
    put_inode(&t[(size_t)((i / per) * bs + (i % per) * kD32)], inodes[i], now);
  out.write(t.data(), t.size());
}

void write_padded(Sink& out, const Bytes& b, u64 blocks, u32 bs) {
  out.write(b.data(), b.size());
  out.zeros(blocks * bs - b.size());
}

// Sink that compresses fixed-size blocks into PFSC format (parallel).
class PfscSink : public Sink {
 public:
  PfscSink(Sink& out, u64 raw_size, const PfsWriteOptions& o) : out_(out), o_(o) {
    bs_ = 0x10000;
    nblocks_ = ceil_div(raw_size, bs_);
    u64 table = (nblocks_ + 1) * 8;
    u64 cap = 0x10000 - 0x400;
    hdr_size_ = 0x10000 + (table > cap ? align_up(table - cap, bs_) : 0);
    base_ = out.pos();
    out_.zeros(hdr_size_);  // placeholder for header + offset table
    offs_.reserve((size_t)nblocks_ + 1);
    offs_.push_back(hdr_size_);
    threads_ = o.threads ? o.threads : std::max(1u, std::thread::hardware_concurrency());
    batch_.reserve(kBatch);
  }
  void write(const void* p, size_t n) override {
    const u8* in = (const u8*)p;
    while (n) {
      if (cur_.empty()) cur_.reserve((size_t)bs_);
      size_t k = std::min<size_t>(n, (size_t)bs_ - cur_.size());
      cur_.insert(cur_.end(), in, in + k);
      in += k; n -= k; pos_ += k;
      if (cur_.size() == bs_) {
        batch_.push_back(std::move(cur_));
        cur_.clear();
        if (batch_.size() >= kBatch) flush_batch();
      }
    }
  }
  u64 pos() const override { return pos_; }
  // Completes the stream; returns stored byte count (header + data).
  u64 finish() {
    if (!cur_.empty()) {
      cur_.resize((size_t)bs_, 0);
      batch_.push_back(std::move(cur_));
      cur_.clear();
    }
    flush_batch();
    require(offs_.size() == nblocks_ + 1, "PFSC block count mismatch");
    u64 end = offs_.back();
    // header + offsets
    Bytes h((size_t)hdr_size_, 0);
    put32(&h[0], kPfscMagic);
    put32(&h[8], 6);
    put32(&h[0x0C], (u32)bs_);
    put64(&h[0x10], bs_);
    put64(&h[0x18], 0x400);
    put64(&h[0x20], hdr_size_);
    put64(&h[0x28], nblocks_ * bs_);
    memcpy(&h[0x400], offs_.data(), offs_.size() * 8);
    out_.seek(base_);
    out_.write(h.data(), h.size());
    out_.seek(base_ + end);
    return end;
  }

 private:
  static constexpr size_t kBatch = 256;
  void flush_batch() {
    if (batch_.empty()) return;
    std::vector<Bytes> res(batch_.size());
    unsigned nt = (unsigned)std::min<size_t>(threads_, batch_.size());
    std::vector<std::thread> th;
    for (unsigned t = 0; t < nt; t++)
      th.emplace_back([&, t] {
        for (size_t i = t; i < batch_.size(); i += nt)
          res[i] = zlib_deflate(batch_[i].data(), batch_[i].size(), o_.zlib_level, (size_t)bs_);
      });
    for (auto& x : th) x.join();
    for (size_t i = 0; i < batch_.size(); i++) {
      const Bytes& b = res[i].empty() ? batch_[i] : res[i];
      out_.write(b.data(), b.size());
      offs_.push_back(offs_.back() + b.size());
    }
    batch_.clear();
  }
  Sink& out_;
  PfsWriteOptions o_;
  u64 bs_ = 0, nblocks_ = 0, hdr_size_ = 0, base_ = 0, pos_ = 0;
  unsigned threads_ = 1;
  std::vector<u64> offs_;
  Bytes cur_;
  std::vector<Bytes> batch_;
};

// Counts bytes and forwards to another sink.
class ForwardSink : public Sink {
 public:
  explicit ForwardSink(Sink& o) : o_(o) {}
  void write(const void* p, size_t n) override { o_.write(p, n); pos_ += n; }
  u64 pos() const override { return pos_; }
 private:
  Sink& o_;
  u64 pos_ = 0;
};

}  // namespace

u64 pfs_tree_image_size(const std::vector<WriteItem>& items, const PfsWriteOptions& o) {
  return layout_tree(items, o).ndblock * o.block_size;
}

void pfs_write_tree(const std::vector<WriteItem>& items, const PfsWriteOptions& o, Sink& out, Progress* prog) {
  TreeLayout L = layout_tree(items, o);
  const u32 bs = o.block_size;
  i64 now = (i64)time(nullptr);
  Bytes h = header_block(o, L.inodes.size(), L.inode_blocks, L.ndblock, now);
  out.write(h.data(), h.size());
  write_inode_table(out, L.inodes, bs, L.inode_blocks, now);
  // superroot
  Bytes sr;
  add_dirent(sr, bs, 1, 2, "flat_path_table");
  if (L.has_collision) add_dirent(sr, bs, 2, 2, "collision_resolver");
  add_dirent(sr, bs, L.uroot_ino, 3, "uroot");
  write_padded(out, sr, 1, bs);
  write_padded(out, L.fpt, L.inodes[1].blocks, bs);
  if (L.has_collision) write_padded(out, L.collision, L.inodes[2].blocks, bs);
  else out.zeros(bs);
  for (auto* d : L.dirs) write_padded(out, d->blob, L.inodes[d->id].blocks, bs);
  Bytes buf(1 << 20);
  for (auto* f : L.files) {
    const Ino& n = L.inodes[f->id];
    u64 left = (u64)n.size;
    if (left) {
      auto rd = f->item->open();
      while (left) {
        size_t k = (size_t)std::min<u64>(left, buf.size());
        if (rd->read_full(buf.data(), k) != k)
          throw IoError("source file is shorter than expected: " + wide_to_utf8(f->item->path));
        out.write(buf.data(), k);
        left -= k;
        if (prog) prog->add(k);
      }
    }
    out.zeros((u64)n.blocks * bs - (u64)n.size);
  }
}

void pfs_write_single(const std::wstring& inner_name, u64 raw_size, const std::function<void(Sink&)>& produce,
                      bool compress, const PfsWriteOptions& o, Sink& out, Progress* prog) {
  (void)prog;
  const u32 bs = o.block_size;
  if (compress && !out.can_seek()) throw IoError("compressed PFS output needs a seekable stream");
  std::string name = ascii_name(inner_name);
  i64 now = (i64)time(nullptr);
  // inodes: 0 superroot, 1 fpt, 2 uroot, 3 file
  std::vector<Ino> inodes(4);
  Bytes fpt(8);
  put32(&fpt[0], fpt_hash("/" + name, o.case_insensitive));
  put32(&fpt[4], 3);
  Bytes uroot, sr;
  add_dirent(uroot, bs, 2, 4, ".");
  add_dirent(uroot, bs, 2, 5, "..");
  add_dirent(uroot, bs, 3, 2, name);
  add_dirent(sr, bs, 1, 2, "flat_path_table");
  add_dirent(sr, bs, 2, 3, "uroot");
  u64 inode_blocks = 1;
  u64 blk = 1 + inode_blocks;
  inodes[0] = {kModeDir | kRX, 1, kFlagInternal | kFlagReadonly, (i64)bs, (i64)bs, 1, (i64)blk++};
  inodes[1] = {kModeFile | kRX, 1, kFlagInternal | kFlagReadonly, 8, 8, 1, (i64)blk++};
  blk++;  // reserved empty block
  inodes[2] = {kModeDir | kRX, 3, kFlagReadonly, (i64)bs, (i64)bs, 1, (i64)blk++};
  inodes[3] = {kModeFile | kRX, 1, kFlagReadonly, 0, 0, 1, (i64)blk};
  const u64 base = out.pos();
  const u64 file_off = blk * bs;

  auto write_front = [&](u64 ndblock) {
    Bytes h = header_block(o, 4, inode_blocks, ndblock, now);
    out.write(h.data(), h.size());
    write_inode_table(out, inodes, bs, inode_blocks, now);
    write_padded(out, sr, 1, bs);
    write_padded(out, fpt, 1, bs);
    out.zeros(bs);
    write_padded(out, uroot, 1, bs);
  };

  if (!compress) {
    inodes[3].size = inodes[3].size2 = (i64)raw_size;
    inodes[3].blocks = (u32)std::max<u64>(1, ceil_div(raw_size, bs));
    u64 nd = blk + inodes[3].blocks;
    if (nd > 0x7FFFFFFF) throw IoError("image too large for PFS");
    write_front(nd);
    ForwardSink fs(out);
    produce(fs);
    if (fs.pos() != raw_size) throw IoError("inner image size mismatch");
    out.zeros((u64)inodes[3].blocks * bs - raw_size);
    return;
  }
  // provisional front, compressed payload, then back-patch front
  write_front(0);
  require(out.pos() == base + file_off, "PFS layout mismatch");
  PfscSink ps(out, raw_size, o);
  produce(ps);
  if (ps.pos() != raw_size) throw IoError("inner image size mismatch");
  u64 stored = ps.finish();
  inodes[3].flags = kFlagReadonly | kFlagCompressed;
  inodes[3].size = (i64)stored;
  inodes[3].size2 = (i64)raw_size;
  inodes[3].blocks = (u32)std::max<u64>(1, ceil_div(stored, bs));
  u64 nd = blk + inodes[3].blocks;
  if (nd > 0x7FFFFFFF) throw IoError("image too large for PFS");
  u64 tail = (u64)inodes[3].blocks * bs - stored;
  out.zeros(tail);
  u64 end = out.pos();
  out.seek(base);
  write_front(nd);
  out.seek(end);
}

}  // namespace ps5
