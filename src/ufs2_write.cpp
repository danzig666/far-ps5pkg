// UFS2 image writer (newfs-compatible layout, block size == fragment size).
//
// The whole layout (geometry, inode numbers, block addresses, directory blobs) is computed
// up front; the image is then emitted strictly sequentially, cylinder group by cylinder group.
#include "ufs2.h"

#include <windows.h>
#include <algorithm>
#include <random>

namespace ps5 {

namespace {

constexpr u32 kMagic = 0x19540119, kCgMagic = 0x090255;
constexpr u64 kSbLoc = 65536, kSbSize = 8192;
constexpr u32 kCgBase = 168;  // sizeof(struct cg)
constexpr u32 kDirBlk = 512;
constexpr u16 kModeDir = 0x4000 | 0555, kModeFile = 0x8000 | 0555;

struct Geo {
  u32 bsize = 0, fsize = 0, inopb = 0, nindir = 0, contigsum = 1;
  u32 ipg = 0, fpg = 0, ncg = 0;
  u32 sblkno = 0, cblkno = 0, iblkno = 0, dblkno = 0;
  u32 cssize = 0, csfrags = 0;
  u64 total = 0;  // frags
  // cg header offsets
  u32 iusedoff = 0, freeoff = 0, clustersumoff = 0, clusteroff = 0, nextfreeoff = 0;
  u64 data_start(u32 c) const { return (u64)c * fpg + dblkno + (c == 0 ? csfrags : 0); }
  u64 data_end(u32 c) const { return (u64)(c + 1) * fpg; }
};

void cg_offsets(Geo& g) {
  g.iusedoff = kCgBase;
  g.freeoff = g.iusedoff + (u32)ceil_div(g.ipg, 8);
  u32 next = g.freeoff + (u32)ceil_div(g.fpg, 8);
  g.clustersumoff = (u32)align_up(next, 4) - 4;
  g.clusteroff = g.clustersumoff + (g.contigsum + 1) * 4;
  g.nextfreeoff = g.clusteroff + (u32)ceil_div(g.fpg, 8);  // frag == 1: blocks == frags
}

// Fills ipg/dblkno etc. for a given fpg; returns false if the cg header would not fit.
bool geo_for(Geo& g, u32 fpg, u64 bpi, u64 min_ipg) {
  g.fpg = fpg;
  u64 ipg = std::max<u64>((u64)fpg * g.fsize / bpi, min_ipg);
  ipg = align_up(std::max<u64>(ipg, g.inopb), g.inopb);
  if (ipg > 0x7FFFFFFF) return false;
  g.ipg = (u32)ipg;
  g.dblkno = g.iblkno + g.ipg / g.inopb;
  cg_offsets(g);
  return g.nextfreeoff <= g.bsize && g.dblkno + 8 < fpg;
}

struct Node {
  TreeNode* t = nullptr;
  u32 ino = 0;
  bool dir = false;
  u64 size = 0;                 // di_size
  Bytes blob;                   // directory contents
  std::vector<u64> data;        // block addresses (frags), in file order
  std::vector<u64> meta;        // indirect block addresses: ib0, ib1, L1...
  u32 nlink = 1;
  i64 mtime = 0;
  u32 mnsec = 0;
};

u64 meta_blocks(u64 n, u64 nindir) {
  if (n <= 12) return 0;
  u64 m = 1;
  if (n > 12 + nindir) {
    u64 rem = n - 12 - nindir;
    if (rem > nindir * nindir) throw IoError("file too large for UFS2 writer (needs triple indirect blocks)");
    m += 1 + ceil_div(rem, nindir);
  }
  return m;
}

void add_dirent(Bytes& b, u32 ino, u8 type, const std::string& name) {
  size_t len = 8 + (size_t)align_up(name.size() + 1, 4);
  size_t in = b.size() % kDirBlk;
  if (b.empty() || in == 0 || in + len > kDirBlk) {
    // start a new 512-byte chunk: extend previous last entry to the chunk end
    b.resize(align_up(b.size(), kDirBlk), 0);
  }
  size_t at = b.size();
  b.resize(at + len, 0);
  put32(&b[at], ino);
  put16(&b[at + 4], (u16)len);
  b[at + 6] = type;
  b[at + 7] = (u8)name.size();
  memcpy(&b[at + 8], name.data(), name.size());
}

// Make the last entry of every chunk span to the chunk end and pad to a chunk multiple.
void finish_dir(Bytes& b) {
  size_t end = (size_t)align_up(b.size(), kDirBlk);
  for (size_t chunk = 0; chunk < end; chunk += kDirBlk) {
    size_t p = chunk, last = SIZE_MAX;
    // an entry header needs 8 bytes; anything shorter at the chunk end is padding
    while (p + 8 <= std::min(b.size(), chunk + kDirBlk)) {
      u16 rl = le16(&b[p + 4]);
      if (!rl) break;
      last = p;
      p += rl;
    }
    if (last != SIZE_MAX) put16(&b[last + 4], (u16)(chunk + kDirBlk - last));
  }
  b.resize(end, 0);
}

std::string name_utf8(const std::wstring& w) {
  std::string s = wide_to_utf8(w);
  if (s.size() > 255) throw IoError("name too long for UFS2: " + s);
  return s;
}

struct Plan {
  Geo g;
  std::unique_ptr<TreeNode> tree;
  std::vector<Node> nodes;  // index by order; nodes[0] = root
  struct Chunk { u32 node; bool meta; u64 nblocks; };
  std::vector<Chunk> chunks;  // allocation order
  std::vector<u32> used_inodes, used_dirs;  // per cg
  std::vector<u64> used_data;               // per cg data blocks allocated
  i64 now = 0;
};

Plan make_plan(const std::vector<WriteItem>& items, const Ufs2Options& o) {
  Plan P;
  Geo& g = P.g;
  require(o.block_size == o.frag_size, "UFS2 writer needs block size == fragment size");
  require(o.block_size >= 4096 && o.block_size <= 65536 && (o.block_size & (o.block_size - 1)) == 0,
          "bad UFS2 block size");
  g.bsize = g.fsize = o.block_size;
  g.inopb = g.bsize / 256;
  g.nindir = g.bsize / 8;
  g.contigsum = std::min<u32>(16, std::max<u32>(1, 65536 / g.bsize));
  g.sblkno = (u32)ceil_div(kSbLoc + kSbSize, g.fsize);
  g.cblkno = g.sblkno + (u32)ceil_div(kSbSize, g.fsize);
  g.iblkno = g.cblkno + 1;
  P.now = (i64)time(nullptr);

  // tree -> nodes (pre-order, root first)
  P.tree = build_tree(items, false);
  std::function<void(TreeNode*)> rec = [&](TreeNode* t) {
    Node n;
    n.t = t;
    n.dir = t->dir;
    n.ino = (u32)P.nodes.size() + 2;
    u64 ft = t->item ? t->item->mtime : 0;
    n.mtime = ft ? filetime_to_unix(ft) : P.now;
    n.mnsec = ft ? filetime_nsec(ft) : 0;
    if (!t->dir) n.size = t->item ? t->item->size : 0;
    t->id = P.nodes.size();
    P.nodes.push_back(std::move(n));
    for (auto& k : t->kids) rec(k.get());
  };
  rec(P.tree.get());
  // directory blobs
  for (auto& n : P.nodes) {
    if (!n.dir) continue;
    u32 parent = n.t->parent ? P.nodes[n.t->parent->id].ino : n.ino;
    add_dirent(n.blob, n.ino, 4, ".");
    add_dirent(n.blob, parent, 4, "..");
    u32 subdirs = 0;
    for (auto& k : n.t->kids) {
      add_dirent(n.blob, P.nodes[k->id].ino, k->dir ? 4 : 8, name_utf8(k->name));
      if (k->dir) subdirs++;
    }
    finish_dir(n.blob);
    n.size = n.blob.size();
    n.nlink = 2 + subdirs;
  }
  // block demand
  u64 need = 0;
  for (auto& n : P.nodes) {
    u64 nb = ceil_div(n.size, g.bsize);
    need += nb + meta_blocks(nb, g.nindir);
  }
  u64 ninodes = P.nodes.size() + 2;  // + reserved inodes 0 and 1
  u64 spare = o.extra_free;
  u64 extra = ceil_div(spare, g.fsize);
  u64 bpi = std::max<u64>(o.bytes_per_inode, g.fsize);

  // geometry: largest cg whose header fits in one block
  u32 fmax = 0;
  for (u32 f = (u32)std::min<u64>(((u64)g.bsize * 8 / 2) & ~1023ull, 0x7FFFFC00u); f >= 1024; f -= 1024) {
    Geo t = g;
    if (geo_for(t, f, bpi, 0)) { fmax = f; break; }
  }
  require(fmax > 0, "cannot fit UFS2 cylinder group");
  u32 ncg = 1;
  for (int iter = 0; iter < 64; iter++) {
    u64 min_ipg = ceil_div(ninodes, ncg);
    g.ncg = ncg;
    g.cssize = (u32)align_up((u64)ncg * 16, g.fsize);
    g.csfrags = (u32)ceil_div(g.cssize, g.fsize);
    // smallest fpg (multiple of 1024) giving enough data space per cg
    u64 per_cg = ceil_div(need + extra + g.csfrags, ncg);
    u64 fpg = align_up(per_cg + g.iblkno + 64, 1024);
    bool ok = false;
    for (int k = 0; k < 64 && fpg <= fmax; k++) {
      Geo t = g;
      if (geo_for(t, (u32)fpg, bpi, min_ipg)) {
        u64 cap = (u64)ncg * (fpg - t.dblkno) - t.csfrags;
        if (cap >= need + extra) { g = t; ok = true; break; }
      }
      fpg += 1024;
    }
    if (ok) break;
    ncg++;
    require(ncg < 1000000, "UFS2 geometry failed");
  }
  g.ncg = ncg;
  g.total = (u64)g.ncg * g.fpg;

  // allocation: dirs first, then files (meta blocks before data), sequential over data areas
  P.used_data.assign(g.ncg, 0);
  u32 cg = 0;
  u64 cur = g.data_start(0);
  auto alloc = [&]() -> u64 {
    while (cur >= g.data_end(cg)) {
      cg++;
      require(cg < g.ncg, "UFS2 allocation overflow");
      cur = g.data_start(cg);
    }
    P.used_data[cg]++;
    return cur++;
  };
  for (u32 pass = 0; pass < 2; pass++) {
    for (u32 i = 0; i < P.nodes.size(); i++) {
      Node& n = P.nodes[i];
      if ((pass == 0) != n.dir) continue;
      u64 nb = ceil_div(n.size, g.bsize);
      u64 nm = meta_blocks(nb, g.nindir);
      for (u64 k = 0; k < nm; k++) n.meta.push_back(alloc());
      for (u64 k = 0; k < nb; k++) n.data.push_back(alloc());
      if (nm) P.chunks.push_back({i, true, nm});
      if (nb) P.chunks.push_back({i, false, nb});
    }
  }
  P.used_inodes.assign(g.ncg, 0);
  P.used_dirs.assign(g.ncg, 0);
  P.used_inodes[0] = 2;  // inodes 0, 1
  for (auto& n : P.nodes) {
    u32 c = n.ino / g.ipg;
    require(c < g.ncg, "UFS2 inode overflow");
    P.used_inodes[c]++;
    if (n.dir) P.used_dirs[c]++;
  }
  return P;
}

void put_dinode(u8* p, const Node& n, const Geo& g, u32 gen) {
  memset(p, 0, 256);
  put16(p, n.dir ? kModeDir : kModeFile);
  put16(p + 2, (u16)std::min<u32>(n.nlink, 32767));
  put32(p + 12, g.bsize);
  put64(p + 16, n.size);
  put64(p + 24, (u64)(n.data.size() + n.meta.size()) * (g.bsize / 512));
  for (int k = 0; k < 4; k++) put64(p + 32 + 8 * k, (u64)n.mtime);
  for (int k = 0; k < 4; k++) put32(p + 64 + 4 * k, n.mnsec);
  put32(p + 80, gen);
  for (size_t k = 0; k < 12 && k < n.data.size(); k++) put64(p + 112 + 8 * k, n.data[k]);
  if (!n.meta.empty()) put64(p + 208, n.meta[0]);
  if (n.meta.size() > 1) put64(p + 216, n.meta[1]);
}

// Builds indirect block k (in n.meta order) contents.
Bytes meta_block(const Node& n, size_t k, const Geo& g) {
  Bytes b(g.bsize, 0);
  const u64 ni = g.nindir;
  if (k == 0) {  // single indirect: data[12 .. 12+ni)
    for (u64 i = 0; i < ni && 12 + i < n.data.size(); i++) put64(&b[i * 8], n.data[12 + i]);
  } else if (k == 1) {  // double indirect: pointers to L1 blocks meta[2..]
    for (size_t i = 2; i < n.meta.size(); i++) put64(&b[(i - 2) * 8], n.meta[i]);
  } else {  // L1 block j covers data[12+ni + j*ni ...]
    u64 base = 12 + ni + (u64)(k - 2) * ni;
    for (u64 i = 0; i < ni && base + i < n.data.size(); i++) put64(&b[i * 8], n.data[base + i]);
  }
  return b;
}

Bytes superblock(const Plan& P, const Ufs2Options& o, u64 actual_loc, u32 fsid0, u32 fsid1) {
  const Geo& g = P.g;
  Bytes s(kSbSize, 0);
  u8* p = s.data();
  u64 nbfree = 0, nifree = 0, ndir = 0;
  for (u32 c = 0; c < g.ncg; c++) {
    u64 cg_frags = g.fpg;
    u64 meta = c == 0 ? g.dblkno + g.csfrags : (g.dblkno - g.sblkno);
    nbfree += cg_frags - meta - P.used_data[c];
    nifree += g.ipg - P.used_inodes[c];
    ndir += P.used_dirs[c];
  }
  put32(p + 0x08, g.sblkno);
  put32(p + 0x0C, g.cblkno);
  put32(p + 0x10, g.iblkno);
  put32(p + 0x14, g.dblkno);
  put32(p + 0x20, (u32)P.now);
  put32(p + 0x24, (u32)g.total);
  u64 dsize = g.total - g.sblkno - (u64)g.ncg * (g.dblkno - g.sblkno) - g.csfrags;
  put32(p + 0x28, (u32)dsize);
  put32(p + 0x2C, g.ncg);
  put32(p + 0x30, g.bsize);
  put32(p + 0x34, g.fsize);
  put32(p + 0x38, 1);              // frag
  put32(p + 0x3C, 0);              // minfree
  put32(p + 0x48, ~(g.bsize - 1));  // bmask
  put32(p + 0x4C, ~(g.fsize - 1));  // fmask
  u32 bshift = 0;
  while ((1u << bshift) < g.bsize) bshift++;
  put32(p + 0x50, bshift);
  put32(p + 0x54, bshift);
  put32(p + 0x58, std::max<u32>(1, 65536 / g.bsize));  // maxcontig
  put32(p + 0x5C, g.nindir);                           // maxbpg
  put32(p + 0x60, 0);                                  // fragshift
  u32 fsbtodb = 0;
  while ((512u << fsbtodb) < g.fsize) fsbtodb++;
  put32(p + 0x64, fsbtodb);
  put32(p + 0x68, (u32)kSbSize);
  put32(p + 0x74, g.nindir);
  put32(p + 0x78, g.inopb);
  put32(p + 0x7C, g.fsize / 512);  // old_nspf
  put32(p + 0x80, 1);              // optim = space
  put32(p + 0x90, fsid0);
  put32(p + 0x94, fsid1);
  put32(p + 0x98, g.dblkno);       // old_csaddr
  put32(p + 0x9C, g.cssize);
  put32(p + 0xA0, g.bsize);        // cgsize (fragroundup of CGSIZE)
  put32(p + 0xB0, g.ncg);          // old_ncyl
  put32(p + 0xB4, 1);              // old_cpg
  put32(p + 0xB8, g.ipg);
  put32(p + 0xBC, g.fpg);
  put32(p + 0xC0, (u32)ndir);
  put32(p + 0xC4, (u32)nbfree);
  put32(p + 0xC8, (u32)nifree);
  put32(p + 0xCC, 0);
  p[0xD1] = 1;     // clean
  p[0xD3] = 0x80;  // FS_FLAGS_UPDATED
  std::string vol = o.label.substr(0, 31);
  memcpy(p + 0x2A8, vol.data(), vol.size());
  put32(p + 0x35C, g.bsize);  // maxbsize
  put64(p + 0x368, g.total);  // providersize
  put64(p + 0x3E0, actual_loc);
  put64(p + 0x3E8, kSbLoc);
  put64(p + 0x3F0, ndir);
  put64(p + 0x3F8, nbfree);
  put64(p + 0x400, nifree);
  put64(p + 0x408, 0);
  put64(p + 0x430, (u64)P.now);
  put64(p + 0x438, g.total);
  put64(p + 0x440, dsize);
  put64(p + 0x448, g.dblkno);  // csaddr
  put32(p + 0x4AC, 16384);     // avgfilesize
  put32(p + 0x4B0, 64);        // avgfpdir
  put64(p + 0x4B8, (u64)P.now);
  put32(p + 0x524, g.contigsum);
  put32(p + 0x528, 120);  // maxsymlinklen
  put32(p + 0x52C, 2);    // FS_44INODEFMT
  u64 maxfile = (u64)g.bsize * 12 - 1, sz = g.bsize;
  for (int i = 0; i < 3; i++) {
    sz *= g.nindir;
    maxfile += sz;
    if (sz > (1ull << 62)) { maxfile = ~0ull >> 1; break; }
  }
  put64(p + 0x530, maxfile);
  put64(p + 0x538, (u64)(g.bsize - 1));
  put64(p + 0x540, (u64)(g.fsize - 1));
  put32(p + 0x54C, 0xFFFFFFFF);  // FS_DYNAMICPOSTBLFMT
  put32(p + 0x550, 1);           // old_nrpos
  put32(p + 0x55C, kMagic);
  return s;
}

Bytes cg_header(const Plan& P, u32 c) {
  const Geo& g = P.g;
  Bytes b(g.bsize, 0);
  u8* p = b.data();
  put32(p + 0x04, kCgMagic);
  put32(p + 0x0C, c);
  put32(p + 0x14, g.fpg);  // cg_ndblk
  u64 ds = g.data_start(c) - (u64)c * g.fpg;  // relative
  u64 used_end = ds + P.used_data[c];
  // free map: [0,sblkno) free for c>0; metadata used; allocated prefix used; rest free
  u8* freemap = p + g.freeoff;
  u8* clmap = p + g.clusteroff;
  u64 nfree = 0;
  auto set_free = [&](u64 f) {
    freemap[f >> 3] |= (u8)(1u << (f & 7));
    clmap[f >> 3] |= (u8)(1u << (f & 7));
    nfree++;
  };
  if (c > 0)
    for (u64 f = 0; f < g.sblkno; f++) set_free(f);
  for (u64 f = used_end; f < g.fpg; f++) set_free(f);
  // cluster summary: count runs of free blocks
  u32* sum = (u32*)(p + g.clustersumoff);
  u64 run = 0;
  for (u64 f = 0; f < g.fpg; f++) {
    bool fr = (clmap[f >> 3] >> (f & 7)) & 1;
    if (fr) run++;
    else if (run) { sum[std::min<u64>(run, g.contigsum)]++; run = 0; }
  }
  if (run) sum[std::min<u64>(run, g.contigsum)]++;
  // csum
  put32(p + 0x18, P.used_dirs[c]);
  put32(p + 0x1C, (u32)nfree);
  put32(p + 0x20, g.ipg - P.used_inodes[c]);
  put32(p + 0x24, 0);
  put32(p + 0x5C, g.iusedoff);
  put32(p + 0x60, g.freeoff);
  put32(p + 0x64, g.nextfreeoff);
  put32(p + 0x68, g.clustersumoff);
  put32(p + 0x6C, g.clusteroff);
  put32(p + 0x70, g.fpg);  // nclusterblks (frag == 1)
  put32(p + 0x74, g.ipg);  // niblk
  put32(p + 0x78, g.ipg);  // initediblk: whole table written
  put64(p + 0x88, (u64)P.now);
  // inode used map
  u8* imap = p + g.iusedoff;
  u64 base = (u64)c * g.ipg;
  auto mark = [&](u64 ino) {
    if (ino >= base && ino < base + g.ipg) imap[(ino - base) >> 3] |= (u8)(1u << ((ino - base) & 7));
  };
  if (c == 0) { mark(0); mark(1); }
  for (auto& n : P.nodes) mark(n.ino);
  return b;
}

}  // namespace

u64 ufs2_image_size(const std::vector<WriteItem>& items, const Ufs2Options& o) {
  Plan P = make_plan(items, o);
  return P.g.total * P.g.fsize;
}

void ufs2_write(const std::vector<WriteItem>& items, const Ufs2Options& o, Sink& out, Progress* prog) {
  Plan P = make_plan(items, o);
  const Geo& g = P.g;
  const u64 start = out.pos();
  std::mt19937 rng((u32)P.now ^ (u32)g.total);
  u32 fsid0 = (u32)P.now, fsid1 = rng();
  auto at = [&](u64 frag) { return start + frag * g.fsize; };
  auto pad_to = [&](u64 pos) {
    if (out.pos() > pos) throw IoError("UFS2 writer layout error");
    out.zeros(pos - out.pos());
  };
  // inode numbers are sequential: node i has inode i + 2
  auto node_of = [&](u64 ino) -> const Node* {
    return ino >= 2 && ino - 2 < P.nodes.size() ? &P.nodes[(size_t)(ino - 2)] : nullptr;
  };

  // data stream state
  size_t ci = 0;  // chunk index
  u64 cb = 0;     // block within chunk
  std::unique_ptr<SeqReader> reader;
  u64 file_left = 0;
  Bytes blk(g.bsize);
  auto emit_blocks = [&](u64 count) {
    while (count) {
      require(ci < P.chunks.size(), "UFS2 data stream underrun");
      const auto& ch = P.chunks[ci];
      const Node& n = P.nodes[ch.node];
      if (ch.meta) {
        Bytes m = meta_block(n, (size_t)cb, g);
        out.write(m.data(), m.size());
      } else if (n.dir) {
        size_t off = (size_t)(cb * g.bsize);
        size_t k = std::min<size_t>(g.bsize, n.blob.size() - off);
        out.write(n.blob.data() + off, k);
        out.zeros(g.bsize - k);
      } else {
        if (cb == 0) {
          reader = n.t->item->open();
          file_left = n.size;
        }
        size_t k = (size_t)std::min<u64>(g.bsize, file_left);
        if (reader->read_full(blk.data(), k) != k)
          throw IoError("source file is shorter than expected: " + wide_to_utf8(n.t->item->path));
        if (k < g.bsize) memset(blk.data() + k, 0, g.bsize - k);
        out.write(blk.data(), g.bsize);
        file_left -= k;
        if (prog) prog->add(k);
      }
      count--;
      if (++cb == ch.nblocks) {
        cb = 0;
        ci++;
        if (!ch.meta && !n.dir) reader.reset();
      }
    }
  };

  // cg summary area (cg 0)
  Bytes csum(g.csfrags * (size_t)g.fsize, 0);
  for (u32 c = 0; c < g.ncg; c++) {
    u64 nfree = (u64)g.fpg - (c == 0 ? g.dblkno + g.csfrags : g.dblkno - g.sblkno) - P.used_data[c];
    put32(&csum[c * 16], P.used_dirs[c]);
    put32(&csum[c * 16 + 4], (u32)nfree);
    put32(&csum[c * 16 + 8], g.ipg - P.used_inodes[c]);
  }

  for (u32 c = 0; c < g.ncg; c++) {
    u64 base = (u64)c * g.fpg;
    if (c == 0) {
      // boot area with recovery info, primary superblock
      pad_to(at(0) + kSbLoc - 20);
      u8 fsr[20];
      put32(fsr, kMagic);
      u32 fsbtodb = 0;
      while ((512u << fsbtodb) < g.fsize) fsbtodb++;
      put32(fsr + 4, fsbtodb);
      put32(fsr + 8, g.sblkno);
      put32(fsr + 12, g.fpg);
      put32(fsr + 16, g.ncg);
      out.write(fsr, 20);
      Bytes sb = superblock(P, o, kSbLoc, fsid0, fsid1);
      out.write(sb.data(), sb.size());
    }
    // backup superblock at cgsblock
    pad_to(at(base + g.sblkno));
    Bytes sb = superblock(P, o, (base + g.sblkno) * g.fsize, fsid0, fsid1);
    out.write(sb.data(), sb.size());
    // cylinder group header
    pad_to(at(base + g.cblkno));
    Bytes h = cg_header(P, c);
    out.write(h.data(), h.size());
    // inode table
    pad_to(at(base + g.iblkno));
    {
      Bytes t((size_t)g.ipg * 256, 0);
      for (u32 i = 0; i < g.ipg; i++) {
        u64 ino = (u64)c * g.ipg + i;
        if (const Node* n = node_of(ino)) put_dinode(&t[(size_t)i * 256], *n, g, rng() | 1);
      }
      out.write(t.data(), t.size());
    }
    pad_to(at(base + g.dblkno));
    if (c == 0) out.write(csum.data(), csum.size());
    pad_to(at(g.data_start(c)));
    emit_blocks(P.used_data[c]);
    pad_to(at(g.data_end(c)));
  }
  require(ci == P.chunks.size(), "UFS2 data stream overrun");
}

}  // namespace ps5
