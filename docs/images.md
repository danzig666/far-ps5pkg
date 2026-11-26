# PS5 backup image formats

These are the formats the PS5 homebrew mounters (ShadowMountPlus, MicroMount) mount. ShadowMountPlus decides
the format **from the file extension only** (`detect_image_fs_type` in `src/sm_image.c`), so the plugin
detects by magic instead.

| Extension | What it is | Magic |
|---|---|---|
| `.exfat` | raw exFAT volume, no partition table, 64 KiB clusters | `EXFAT   ` at offset 3 |
| `.ffpkg` | raw UFS2 volume (FreeBSD FFS v2), no partition table | 0x19540119 at 0x10000 + 0x55C |
| `.ffpfs` | standalone PFS v2 image | PFS superblock at 0 |
| `.ffpfsc` | PFS v2 whose `uroot` holds one PFSC-compressed image (`.exfat`, `.ffpkg` or `.ffpfs`) | PFS superblock at 0 |

ShadowMountPlus's notes (`include/sm_mount_defs.h`) list the profiles it uses:
- `.exfat`, `.ffpkg` and standalone `.ffpfs`: image type 5, direct, with batching from internal storage;
- outer `.ffpfsc`: type 9 (layered package outer);
- the inner `.ffpfs`/`pfs_image.dat`: type 8.

## exFAT (`src/exfat.cpp`, `src/exfat_write.cpp`)

Standard exFAT. The reader follows FAT chains or the NoFatChain flag, and reads past ValidDataLength as zeros.

**What the writer produces** (verified with MkPFS's exFAT verifier, which also catches deliberate corruption):
- 512-byte sectors, 64 KiB clusters by default.
- FAT at sector 2048 (1 MiB); cluster heap aligned to the cluster size.
- Cluster order: allocation bitmap, up-case table, all directories (root first, pre-order), then file data.
  Every file is contiguous.
- FAT chains are written for everything **and** NoFatChain is set on every stream entry (both valid by spec).
- Up-case table: generated from Windows' invariant upper-casing, compressed with identity runs (`FFFF n`).
  Name hashes use the same table.
- Main and backup boot regions with the boot checksum. Timestamps in UTC (offset byte 0x80).
- The volume label comes from the opened image, or the `label=` option.

## UFS2 (`src/ufs2.cpp`, `src/ufs2_write.cpp`)

The **reader** handles any FreeBSD UFS2 with 256-byte inodes: superblock at 64 KiB, fragments smaller than
blocks, single/double/triple indirect blocks, holes, and inline short symlinks. Verified against UFS2Tool
`makefs` images with 64K/64K and 32K/4K block/fragment sizes.

The **writer** follows ShadowMountPlus's `mkufs2.sh` parameters: `newfs -O 2 -b 65536 -f 65536 -m 0 -S 4096
-i 262144`. It supports block size == fragment size only (4–64 KiB).

### Layout produced

Mirrors FreeBSD `mkfs.c` with frag = 1:
- `sblkno = ceil((65536 + 8192) / fsize)` (2 for 64 KiB). `cblkno = sblkno + ceil(8192 / fsize)`.
  `iblkno = cblkno + 1`. `dblkno = iblkno + ipg / INOPB`.
- **Cylinder-group size:** the largest `fpg` (a multiple of 1024 fragments) whose cg header still fits in one
  block. For 64 KiB blocks that is about 231424 fragments, roughly 14 GB per cg. Small images get one cg sized
  to fit. All cgs have the same size (`fs_size = ncg × fpg`).
- **ipg:** `max(fpg × fsize / bytes_per_inode, files needed / ncg)`, rounded to `INOPB` (256 per 64 KiB block).
- **cg header offsets (UFS2):** `iusedoff = 168`, `freeoff = iusedoff + ipg/8`,
  `clustersumoff = roundup(freeoff + fpg/8, 4) - 4`, `clusteroff = clustersumoff + (contigsumsize + 1) × 4`,
  `nextfreeoff = clusteroff + fpg/8`. With `contigsumsize = min(16, max(1, 65536 / bsize))` = 1 for 64 KiB.
- **Allocation:** directories first, then files. Each file gets its indirect blocks (single, double, then the
  L1 blocks under it) immediately before its data. Allocation is sequential across cg data areas; the free
  fragments `[0, sblkno)` of cgs other than 0 are left unused.
- **Inodes** are numbered sequentially in pre-order (root = 2; 0 and 1 are marked used). Mode 0555 for dirs and
  files, as UFS2Tool does. `di_blocks` is in 512-byte units, counting data and indirect blocks.
- **Directories:** standard `struct direct`. Entries never cross a 512-byte (DIRBLKSIZ) boundary, and the last
  entry of each 512-byte chunk is extended to the chunk end. Directory size is a multiple of 512.
- **Superblock:** `fs_sbsize = 8192`; `fs_fsbtodb = log2(fsize / 512)` (newfs normalizes the sector size to 512
  for this; the 4096 sector size only places the recovery block); `fs_cgsize = bsize`; `fs_maxbpg = bsize / 8`;
  `fs_optim = space`; `fs_flags = 0` (no soft updates, no metadata check hashes); FS_FLAGS_UPDATED in the old
  flags; `fs_old_postblformat = -1`; `fs_old_nrpos = 1`; `fs_maxsymlinklen = 120`.
- **Other writes:** the recovery record (`fsrecovery`: magic, fsbtodb, sblkno, fpg, ncg) in the 20 bytes before
  64 KiB; backup superblocks at `cgsblock` of every cg (including cg 0), each with its own
  `fs_sblockactualloc`; `cg_initediblk = ipg` (the whole inode table is written).
- **Spare space:** 64 MiB by default (`free=` option), like mkufs2.sh's minimum headroom.

Verified: UFS2Tool `fsck_ufs -f -n` passes all five phases on generated images, including 6-cg images with
4 KiB blocks and double-indirect files.

**Pitfall found:** when finishing a 512-byte directory chunk, an entry ending exactly 4 bytes before the chunk
end makes a naive scan read the next chunk's inode field as a record length. Only treat a position as an entry
if 8 header bytes fit before the chunk end.

## `.ffpfsc` inner names

MkPFS names the inner file `<TitleID>.exfat`, taking the title ID from the folder or file name. This plugin
takes it from `sce_sys/param.json` → `titleId`, keeps the existing inner name when updating, and falls back to
`image.exfat`.

## Other formats seen in the scene (not implemented)

- **AMPR** (`exfat2ampr`, `ampr_emu`): a folder-level LZ4 asset-pack format (`ampr_assets-NNN.pak`, magics
  `AMPRIDX3`/`AMPRPAK4`), only for games that import libSceAmpr.
- **ps5-ultrapack** also produces LZ4/zstd asset packs inside exFAT images.
