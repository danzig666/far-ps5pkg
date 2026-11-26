# PFS (PlayStation File System)

All values are little-endian. The same structures are used by PS4 (version 1) and PS5 (version 2).
Code: `src/pfs.cpp` (reader) and `src/pfs_write.cpp` (writer).

## Superblock (block 0, or a relocated block, see "data-first" below)

| Offset | Type | Field |
|---|---|---|
| 0x00 | u64 | version: 1 = PS4, 2 = PS5 |
| 0x08 | u64 | magic `20130315` (bytes `0B 2A 33 01 00 00 00 00`) |
| 0x10 | u64 | id |
| 0x18 | u8×4 | fmode, clean, readonly, rsv |
| 0x1C | u16 | mode flags (table below) |
| 0x20 | u32 | block size (normally 0x10000) |
| 0x24 | u32 | nbackup |
| 0x28 | i64 | nblock (always 1 in practice) |
| 0x30 | i64 | inode count |
| 0x38 | i64 | ndblock: total blocks in the image |
| 0x40 | i64 | inode block count |
| 0x50 | 0x310 | "InodeBlockSig": an S64 inode describing the inode table. Its `db[0]` (at 0x50+0x68+32 = **0xD8**) is the first inode-table block |
| 0x368 / 0x36C | u32 | 1 (unsigned images write it at 0x368; signed/encrypted images at 0x36C) |
| 0x370 | 16 B | seed (key derivation) |

**Mode flags:**

| Bit | Meaning |
|---|---|
| 0x1 | signed |
| 0x2 | 64-bit inodes |
| 0x4 | encrypted |
| 0x8 | case-insensitive (MkPFS's name; LibOrbisPkg calls it "always set") |
| 0x10 | **PPR direct offsets**, PS5 publisher images (see below) |

- **The inode table** usually starts at block 1, right after the superblock. Read its real position from the
  InodeBlockSig's `db[0]` (verified): PS5 data-first images place the superblock near the end of the image,
  and LibProsperoPKG notes that publisher images may put the inode table at block 2.
- **PS5 package outer images** use mode `0x000D` (signed, encrypted, case-insensitive).
  The seed `PPRPLAIN-NOAUTH!` (ASCII) marks an image that has the encrypted bit set but is stored in the clear
  (verified on a real package; ps5-ultrapack calls the marker "PlaintextNoAuth").

## Inodes

**Layouts** (all verified):

| Name | Size | Layout |
|---|---|---|
| D32 (unsigned) | 0xA8 | header 0x64; `db[12]` i32 at 0x64; `ib[5]` i32 at 0x94 |
| S32 (signed) | 0x2C8 | header 0x64; 17 × (32-byte HMAC + i32) |
| S64 (signed, 64-bit) | 0x310 | header 0x64 + 4 padding bytes; 17 × (32-byte HMAC + i64) |

**Common header:**

| Offset | Type | Field |
|---|---|---|
| 0x00 | u16 | mode: 0x4000 dir, 0x8000 file, low 9 bits rwx |
| 0x02 | u16 | nlink |
| 0x04 | u32 | flags: 0x1 compressed (PFSC), 0x10 readonly, 0x20000 internal, 0x4\|0x8 extra flags on signed images |
| 0x08 | i64 | size |
| 0x10 | i64 | size2 |
| 0x18 | 4 × i64 | times (seconds) |
| 0x38 | 4 × u32 | times (nanoseconds) |
| 0x48 | u32 | uid |
| 0x4C | u32 | gid |
| 0x50 | 2 × u64 | unknown |
| 0x60 | u32 | blocks |

**Packing:** inodes are packed `floor(blocksize / inodesize)` per block. When the next inode would cross a block
boundary, the writer skips to the next block.

**Sizes of compressed files** (verified in both MkPFS and LibOrbisPkg): for a file with the compressed flag,
`size` is the **stored** length (the PFSC blob) and `size2` ("size_compressed") is the **logical**
(decompressed) length. The field names are counter-intuitive.

**Block mapping:**
- **Unsigned images** are contiguous: data starts at `db[0]` and runs for `blocks` blocks. Writers set
  `db[1..11] = -1`.
- **Signed images** can be fragmented. If `blocks > 1` and `db[1] != -1`, the file uses 12 direct
  pointers, then `ib[0]` (a block of 36-byte entries `{32-byte HMAC, i32 block}`; per block:
  `floor(bs/36)`), then `ib[1]` (double indirect). S64 entries are 40 bytes with an i64 block.

### PPR-PFS inodes (mode bit 0x10)

Used by the PS5 "nwonly" inner image (verified on a real package). Inodes are D32-sized (0xA8), but the tail
after the common 0x60-byte prefix starts with an **i64 absolute byte offset** of the data, in place of
`blocks + db[] + ib[]`. The file data is contiguous from that offset for `size` bytes, and the offset is not
block-aligned in general. There is no `uroot` entry: **inode 0 is the user root directly**.

## Directory entries

Each entry: `u32 ino, i32 type, i32 namelen, i32 entsize`, then the name. `entsize = align8(namelen + 17)`.

**Types:** 2 = file, 3 = dir, 4 = `.`, 5 = `..`.

**Reading** (verified): stop at `entsize == 0`, then continue at the next block boundary.
- LibOrbisPkg never lets an entry cross a block boundary: when less than 280 bytes are left, it pads to the next block.
- MkPFS packs entries continuously.

A reader that treats `entsize == 0` as "jump to the next block" handles both.

**Tree:**
- Inode 0 is the **superroot**. It holds `flat_path_table` (on PS5 publisher outer images:
  `inode_flat_path_table`), optionally `collision_resolver`, and `uroot`. The user tree starts at `uroot`.
- Inode numbering (MkPFS and this writer): 0 superroot, 1 fpt, [2 collision_resolver], uroot, then
  directories, then files, in sorted pre-order.

## Flat path table

`(u32 hash, u32 value)` pairs sorted by hash.
- The hash is `h = toupper(c) + 31*h` over the full path (`/dir/file`, case-folded when bit 0x8 is set).
- The value is the inode number, `| 0x20000000` for directories, or `0x80000000 | offset` for a hash
  collision. On a collision, the offset points into `collision_resolver`: dirent-like records with full paths,
  each group ending with 0x18 zero bytes.
- Only needed when writing; readers walk the dirents.

## PFSC (compressed file container)

| Offset | Type | Field |
|---|---|---|
| 0x00 | u32 | `PFSC` (0x43534650) |
| 0x04 | u32 | 0. LibProsperoPKG: 0 = zlib, 2/3 = Kraken PFSv2/PFSv3 container (never seen here) |
| 0x08 | u32 | 6 |
| 0x0C | u32 | block size (0x10000) |
| 0x10 | u64 | block size again |
| 0x18 | u64 | offset table position (0x400) |
| 0x20 | u64 | data start (0x10000, larger if the table does not fit) |
| 0x28 | u64 | padded logical length (multiple of the block size) |

- **Offset table:** `nblocks + 1` u64 values at 0x400. Block *i* is stored at `off[i] .. off[i+1]`.
- **Block length rule:**
  - length == block size: stored raw;
  - length < block size: a zlib stream (with header; raw deflate also seen in other tools);
  - length > block size: an all-zero block (reference; never produced here).
- **Logical file size:** the inode's `size2`. The PFSC length field is padded.
- **Writing** (this plugin): every 64 KiB block is compressed with zlib and stored compressed only if strictly
  smaller. Blocks are compressed in parallel batches of 256.

## Encryption (PS4 PFS, LibOrbisPkg schedule)

**XTS key:**
- `enc = HMAC-SHA256(key, LE32(1) || seed)`, with tweak key `enc[0:16]` and data key `enc[16:32]`.
- `key = EKPFS`, or `HMAC-SHA256(EKPFS, seed)` when "new crypt" is used: PS4 pkg `pfs_flags` bit
  0x2000000000000000, and always on PS5.

**XTS layout:** AES-128-XTS over 0x1000-byte sectors.
- The sector number is the absolute 0x1000-byte sector index.
- Encryption starts at sector `blocksize / 0x1000`, so the superblock block stays plaintext.

The PS5 outer image uses a different, per-block scheme; see [pkg.md](pkg.md).

## What this plugin writes

**`.ffpfs`:** an unsigned, unencrypted PFS v2, mode 0x8, block size 64 KiB (MkPFS-compatible layout).
- Blocks in order: header; inode table; superroot dirents; fpt; collision block or an empty reserved block;
  directories; files.
- Files are stored uncompressed: MkPFS reports that the console reads per-file PFSC in raw images incorrectly.

**`.ffpfsc`:** the same, with exactly one file in `uroot`.
- That file is a PFSC-compressed exFAT, UFS2 or PFS image named `<titleId>.exfat|.ffpkg|.ffpfs`. The title ID
  comes from `sce_sys/param.json`; the extension matters to ShadowMountPlus.
- The PFSC stream is written first, then the header and inode table are patched in place, so this needs a
  seekable output. ArcLite provides one.
