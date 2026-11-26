// exFAT image writer: contiguous files, metadata first, single sequential pass.
#include "exfat.h"

#include <windows.h>
#include <algorithm>

namespace ps5 {

namespace {

// Upcase table (compressed form) generated from the OS invariant uppercase mapping.
struct Upcase {
  std::vector<u16> map;  // full 64K mapping
  Bytes table;           // compressed on-disk form
  u32 checksum = 0;
  Upcase() {
    map.resize(65536);
    for (u32 c = 0; c < 65536; c++) map[c] = (u16)c;
    std::vector<wchar_t> src(65536), dst(65536);
    for (u32 c = 0; c < 65536; c++) src[c] = (wchar_t)c;
    // map in chunks, skipping surrogates
    for (u32 c = 0; c < 65536; c++) {
      if (c >= 0xD800 && c <= 0xDFFF) continue;
      wchar_t in = (wchar_t)c, out = 0;
      if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, &in, 1, &out, 1, nullptr, nullptr, 0) == 1)
        map[c] = (u16)out;
    }
    // find last non-identity entry
    u32 last = 0;
    for (u32 c = 0; c < 65536; c++)
      if (map[c] != c) last = c;
    std::vector<u16> t;
    for (u32 c = 0; c <= last;) {
      if (map[c] == c) {
        u32 run = 0;
        while (c + run <= last && map[c + run] == c + run) run++;
        if (run >= 3) {
          t.push_back(0xFFFF);
          t.push_back((u16)run);
          c += run;
          continue;
        }
      }
      t.push_back(map[c]);
      c++;
    }
    table.resize(t.size() * 2);
    memcpy(table.data(), t.data(), table.size());
    for (u8 b : table) checksum = ((checksum & 1) ? 0x80000000u : 0) + (checksum >> 1) + b;
  }
};
const Upcase& upcase() { static Upcase u; return u; }

u16 name_hash(const std::wstring& name) {
  u16 h = 0;
  for (wchar_t c : name) {
    u16 u = upcase().map[(u16)c];
    h = (u16)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (u & 0xFF));
    h = (u16)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (u >> 8));
  }
  return h;
}

void dos_time(u64 ft, u32& ts, u8& ms10) {
  ts = 0;
  ms10 = 0;
  if (!ft) ft = 0x01D9000000000000ULL;  // fallback ~2023
  FILETIME f{(DWORD)ft, (DWORD)(ft >> 32)};
  SYSTEMTIME st;
  if (!FileTimeToSystemTime(&f, &st) || st.wYear < 1980 || st.wYear > 2107) {
    st = {};
    st.wYear = 1980; st.wMonth = 1; st.wDay = 1;
  }
  ts = ((u32)(st.wYear - 1980) << 25) | ((u32)st.wMonth << 21) | ((u32)st.wDay << 16) | ((u32)st.wHour << 11) |
       ((u32)st.wMinute << 5) | (st.wSecond / 2);
  ms10 = (u8)((st.wSecond % 2) * 100 + st.wMilliseconds / 10);
}

struct Layout {
  u32 ss = 512, cs = 65536, spc_shift = 7;
  u64 fat_off = 0, fat_len = 0, heap_off = 0;  // sectors
  u32 nclusters = 0;
  u32 bitmap_first = 2, bitmap_clusters = 0;
  u32 upcase_first = 0, upcase_clusters = 0;
  u32 root_first = 0, root_clusters = 0;
  u64 vol_sectors = 0;
  u32 used = 0;  // allocated clusters
  std::unique_ptr<TreeNode> tree;
  std::vector<TreeNode*> dirs;   // pre-order, root first (a=first cluster, b=clusters)
  std::vector<TreeNode*> files;  // in write order (a=first cluster, b=clusters)
};

size_t dir_entry_bytes(const TreeNode* d) {
  size_t n = 0;
  for (auto& k : d->kids) n += 32 * (2 + ceil_div(k->name.size(), 15));
  return n;
}

Layout make_layout(const std::vector<WriteItem>& items, const ExfatOptions& o) {
  Layout L;
  L.ss = o.sector_size;
  L.cs = o.cluster_size;
  require(L.ss >= 512 && L.ss <= 4096 && (L.ss & (L.ss - 1)) == 0, "bad exFAT sector size");
  require(L.cs >= L.ss && L.cs <= (32u << 20) && (L.cs & (L.cs - 1)) == 0, "bad exFAT cluster size");
  u32 bps_shift = 0;
  while ((1u << bps_shift) < L.ss) bps_shift++;
  L.spc_shift = 0;
  while ((1u << (bps_shift + L.spc_shift)) < L.cs) L.spc_shift++;
  L.tree = build_tree(items, true);
  for (const auto& it : items)
    for (auto& part : split_path(it.path))
      if (part.size() > 255) throw IoError("name too long for exFAT: " + wide_to_utf8(part));

  // collect dirs (pre-order) and files (pre-order)
  std::function<void(TreeNode*)> rec = [&](TreeNode* n) {
    L.dirs.push_back(n);
    for (auto& k : n->kids)
      if (!k->dir) L.files.push_back(k.get());
    for (auto& k : n->kids)
      if (k->dir) rec(k.get());
  };
  rec(L.tree.get());

  u64 data_clusters = 0;
  for (auto* d : L.dirs) {
    size_t bytes = dir_entry_bytes(d) + (d == L.tree.get() ? 32 * 3 : 0);
    d->b = std::max<u64>(1, ceil_div(bytes, L.cs));
    data_clusters += d->b;
  }
  for (auto* f : L.files) {
    u64 sz = f->item ? f->item->size : 0;
    f->b = ceil_div(sz, L.cs);
    data_clusters += f->b;
  }
  L.upcase_clusters = (u32)ceil_div(upcase().table.size(), L.cs);
  u64 extra = ceil_div(o.extra_free, L.cs);
  // bitmap size depends on cluster count; iterate to a fixed point
  u64 bm = 1;
  for (int i = 0; i < 8; i++) {
    u64 n = bm + L.upcase_clusters + data_clusters + extra;
    u64 need = ceil_div(ceil_div(n, 8), L.cs);
    if (need == bm) break;
    bm = need;
  }
  u64 n = bm + L.upcase_clusters + data_clusters + extra;
  require(n <= 0xFFFFFFF5ULL, "volume too large for exFAT cluster size");
  L.nclusters = (u32)n;
  L.bitmap_clusters = (u32)bm;
  u64 spc = 1ull << L.spc_shift;
  L.fat_off = std::max<u64>(24, align_up(24, spc));
  if (L.fat_off < (1u << 20) / L.ss) L.fat_off = (1u << 20) / L.ss;  // 1 MiB like mkfs
  L.fat_len = align_up(ceil_div((u64)(L.nclusters + 2) * 4, L.ss), spc);
  L.heap_off = align_up(L.fat_off + L.fat_len, spc);
  L.vol_sectors = L.heap_off + (u64)L.nclusters * spc;

  u32 c = 2;
  L.bitmap_first = c; c += L.bitmap_clusters;
  L.upcase_first = c; c += L.upcase_clusters;
  for (auto* d : L.dirs) { d->a = c; c += (u32)d->b; }
  L.root_first = (u32)L.tree->a;
  L.root_clusters = (u32)L.tree->b;
  for (auto* f : L.files) {
    if (f->b) { f->a = c; c += (u32)f->b; }
    else f->a = 0;
  }
  L.used = c - 2;
  return L;
}

void put_entry_set(Bytes& out, const TreeNode* k, const Layout& L) {
  size_t nname = ceil_div(k->name.size(), 15);
  size_t base = out.size();
  out.resize(base + 32 * (2 + nname));
  u8* e = &out[base];
  e[0] = 0x85;
  e[1] = (u8)(1 + nname);
  put16(e + 4, k->dir ? 0x10 : 0x20);
  u32 ts; u8 ms;
  dos_time(k->item ? k->item->mtime : 0, ts, ms);
  put32(e + 8, ts); put32(e + 12, ts); put32(e + 16, ts);
  e[20] = ms; e[21] = ms;
  e[22] = e[23] = e[24] = 0x80;  // UTC
  u8* s = e + 32;
  s[0] = 0xC0;
  u64 len = k->dir ? k->b * L.cs : (k->item ? k->item->size : 0);
  s[1] = (u8)(len ? 0x03 : 0x01);  // AllocationPossible | NoFatChain
  s[3] = (u8)k->name.size();
  put16(s + 4, name_hash(k->name));
  put64(s + 8, len);
  put32(s + 20, (u32)k->a);
  put64(s + 24, len);
  for (size_t i = 0; i < nname; i++) {
    u8* nm = e + 64 + 32 * i;
    nm[0] = 0xC1;
    for (size_t j = 0; j < 15; j++) {
      size_t ci = i * 15 + j;
      put16(nm + 2 + 2 * j, ci < k->name.size() ? (u16)k->name[ci] : 0);
    }
  }
  // entry set checksum (skips bytes 2,3 of the primary entry)
  u16 sum = 0;
  for (size_t i = 0; i < 32 * (2 + nname); i++) {
    if (i == 2 || i == 3) continue;
    sum = (u16)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + e[i]);
  }
  put16(e + 2, sum);
}

Bytes boot_region(const Layout& L, const ExfatOptions& o) {
  Bytes r(12 * (size_t)L.ss, 0);
  u8* b = r.data();
  b[0] = 0xEB; b[1] = 0x76; b[2] = 0x90;
  memcpy(b + 3, "EXFAT   ", 8);
  put64(b + 72, L.vol_sectors);
  put32(b + 80, (u32)L.fat_off);
  put32(b + 84, (u32)L.fat_len);
  put32(b + 88, (u32)L.heap_off);
  put32(b + 92, L.nclusters);
  put32(b + 96, L.root_first);
  put32(b + 100, (u32)GetTickCount64() ^ (u32)L.nclusters * 2654435761u);
  put16(b + 104, 0x0100);
  u32 bps_shift = 0;
  while ((1u << bps_shift) < L.ss) bps_shift++;
  b[108] = (u8)bps_shift;
  b[109] = (u8)L.spc_shift;
  b[110] = 1;
  b[111] = 0x80;
  b[112] = (u8)std::min<u64>(100, L.nclusters ? (u64)L.used * 100 / L.nclusters : 0);
  memset(b + 120, 0xF4, 390);
  b[510] = 0x55; b[511] = 0xAA;
  for (int s = 1; s <= 8; s++) {
    u8* x = b + (size_t)s * L.ss;
    x[L.ss - 2] = 0x55; x[L.ss - 1] = 0xAA;
  }
  u32 sum = 0;
  for (size_t i = 0; i < 11 * (size_t)L.ss; i++) {
    if (i == 106 || i == 107 || i == 112) continue;
    sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + b[i];
  }
  for (size_t i = 0; i < L.ss; i += 4) put32(b + 11 * (size_t)L.ss + i, sum);
  (void)o;
  return r;
}

}  // namespace

u64 exfat_image_size(const std::vector<WriteItem>& items, const ExfatOptions& o) {
  Layout L = make_layout(items, o);
  return L.vol_sectors * L.ss;
}

void exfat_write(const std::vector<WriteItem>& items, const ExfatOptions& o, Sink& out, Progress* prog) {
  Layout L = make_layout(items, o);
  const u64 start = out.pos();
  auto at = [&](u64 sector) { return start + sector * L.ss; };

  Bytes boot = boot_region(L, o);
  out.write(boot.data(), boot.size());
  out.write(boot.data(), boot.size());  // backup boot region
  out.zeros(at(L.fat_off) - out.pos());

  // FAT: media + EOC, then contiguous chains
  {
    std::vector<u32> fat;
    fat.reserve(1 << 16);
    u64 written = 0;
    auto flush = [&] {
      out.write(fat.data(), fat.size() * 4);
      written += fat.size();
      fat.clear();
    };
    fat.push_back(0xFFFFFFF8);
    fat.push_back(0xFFFFFFFF);
    auto run = [&](u32 first, u64 n) {
      for (u64 i = 0; i < n; i++) {
        fat.push_back(i + 1 == n ? 0xFFFFFFFF : (u32)(first + i + 1));
        if (fat.size() >= (1 << 16)) flush();
      }
    };
    run(L.bitmap_first, L.bitmap_clusters);
    run(L.upcase_first, L.upcase_clusters);
    for (auto* d : L.dirs) run((u32)d->a, d->b);
    for (auto* f : L.files) if (f->b) run((u32)f->a, f->b);
    flush();
    u64 fat_bytes = L.fat_len * L.ss;
    out.zeros(fat_bytes - written * 4);
  }
  out.zeros(at(L.heap_off) - out.pos());

  // allocation bitmap
  {
    Bytes bm((size_t)L.bitmap_clusters * L.cs, 0);
    for (u32 i = 0; i < L.used; i++) bm[i >> 3] |= (u8)(1u << (i & 7));
    out.write(bm.data(), bm.size());
  }
  // upcase table
  {
    Bytes t = upcase().table;
    t.resize((size_t)L.upcase_clusters * L.cs, 0);
    out.write(t.data(), t.size());
  }
  // directories
  for (auto* d : L.dirs) {
    Bytes blob;
    if (d == L.tree.get()) {
      blob.resize(32 * 3, 0);
      u8* e = blob.data();
      // volume label
      e[0] = 0x83;
      size_t nl = std::min<size_t>(o.label.size(), 11);
      e[1] = (u8)nl;
      for (size_t i = 0; i < nl; i++) put16(e + 2 + 2 * i, (u16)o.label[i]);
      if (!nl) e[0] = 0x03;  // unused label entry
      // bitmap
      e += 32;
      e[0] = 0x81;
      put32(e + 20, L.bitmap_first);
      put64(e + 24, ceil_div(L.nclusters, 8));
      // upcase
      e += 32;
      e[0] = 0x82;
      put32(e + 4, upcase().checksum);
      put32(e + 20, L.upcase_first);
      put64(e + 24, upcase().table.size());
    }
    for (auto& k : d->kids) put_entry_set(blob, k.get(), L);
    blob.resize((size_t)d->b * L.cs, 0);
    out.write(blob.data(), blob.size());
  }
  // file data
  Bytes buf(std::max<u32>(L.cs, 1u << 20));
  for (auto* f : L.files) {
    if (!f->b) continue;
    u64 left = f->item->size;
    auto rd = f->item->open();
    while (left) {
      size_t k = (size_t)std::min<u64>(left, buf.size());
      size_t got = rd->read_full(buf.data(), k);
      if (got != k) throw IoError("source file is shorter than expected: " + wide_to_utf8(f->item->path));
      out.write(buf.data(), k);
      left -= k;
      if (prog) prog->add(k);
    }
    u64 pad = f->b * L.cs - f->item->size;
    out.zeros(pad);
  }
  // free clusters
  u64 end = at(L.vol_sectors);
  if (out.pos() < end) out.zeros(end - out.pos());
}

}  // namespace ps5
