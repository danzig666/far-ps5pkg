# PS4 and PS5 package files

Code: `src/pkg.cpp`. Read-only.

## PS4 PKG (`\x7FCNT`, big-endian)

**Header** (0x5A0 bytes; fields used here):

| Offset | Field |
|---|---|
| 0x10 | u32 entry count |
| 0x18 | u32 entry table offset |
| 0x20 / 0x28 | u64 body offset / size |
| 0x40 | content ID (36 chars in a 0x30 field) |
| 0x70 | u32 DRM type (0xF = fake) |
| 0x74 | u32 content type: 0x1A game, 0x1B AC with data, 0x1C AC without data, 0x1E theme, 0x1F system |
| 0x408 | u64 PFS flags (0x2000000000000000 = "new crypt" key schedule) |
| 0x410 / 0x418 | u64 PFS image offset / size |
| 0x420 / 0x428 | mount image offset / size |
| 0xFE0 / 0x1000 | header digest / 256-byte RSA signature (zeros in fake packages) |

**Entry table:** 32-byte records:

| Offset | Field |
|---|---|
| +0 | u32 id |
| +4 | u32 name offset (into the 0x200 entry) |
| +8 | u32 flags1 (0x80000000 = encrypted) |
| +12 | u32 flags2 (key index `(flags2 >> 12) & 0xF`) |
| +16 | u32 data offset |
| +20 | u32 data size |
| +24 | 8 bytes padding |

**Entry names:**
- Entry 0x200 holds NUL-terminated names for entries with a non-zero name offset.
- Other entries have fixed names (`src/pkg_names.inc`, generated from LibOrbisPkg's `EntryNames` and
  LibProsperoPKG's table), for example 0x1000 `param.sfo` and 0x040A `imagedigs.dat`.
- Unnamed ones are shown as `entry_XXXX.bin`.

**Game files:**
- The PFS at `pfs_image_offset` is the **outer** image: signed (S32 inodes), AES-XTS encrypted, mode 0xD.
- It holds one file, `pfs_image.dat`, which is PFSC-wrapped. Inside is the **inner** unsigned PFS with the
  game tree.
- LibOrbisPkg's builder always writes the PFSC container but stores every block raw. It also adds
  `sce_sys/keystone` (96 bytes) and keeps `param.sfo` as a CNT entry, not in the image.

### Fake-package keys (verified)

- `ComputeKeys(cid, passcode, index) = H( H(BE32(index)) || H(cid padded with NUL to 48) || passcode )`,
  with H = SHA-256 and the passcode as 32 ASCII characters.
- For fake packages the passcode is almost always `00000000000000000000000000000000` (ASCII zeros, not
  NUL bytes).
- **EKPFS** = `ComputeKeys(cid, passcode, 1)`. This matched the RSA-decrypted image key (entry 0x20 decrypted
  with LibOrbisPkg's public "FakeKeyset") on a LibOrbisPkg-built package.
- LibOrbisPkg checks a passcode by comparing `SHA256(dk0) XOR dk0` (with `dk0 = ComputeKeys(cid, passcode, 0)`)
  against entry 0x10's first digest.
- If the passcode is not zeros, LibOrbisPkg recovers the EKPFS by RSA-decrypting entry key 3 with
  `PkgDerivedKey3Keyset`, AES-CBC-decrypting the image key with `SHA256(meta || dk3)`, then RSA-decrypting with
  `FakeKeyset`. That path is **not implemented here** (it needs the published fake RSA keys).
- The outer PFS is then decrypted with the XTS schedule in [pfs.md](pfs.md).

## PS5 PKG (`\x7FFIH`, little-endian)

**FIH header** (fields used here, verified on a LibProsperoPKG-built package and a real 216 GB package):

| Offset | Field |
|---|---|
| 0x00 | `\x7FFIH` |
| 0x05 | 0x00 = debug/fake, 0x80 = retail |
| 0x10 | u64 outer PFS offset (0x10000) |
| 0x18 | u64 outer PFS size |
| 0x20 | u64 **absolute offset of the outer PFS superblock** (near the end for data-first images) |
| 0x58 | u64 offset of the embedded `\x7FCNT` header (big-endian, same layout as PS4) |

- The field at 0xA0 is **not** a size: on the real package it was larger than the file.
- After the CNT there may be an "SI" ZIP segment with install metadata (reference).
- **CNT entries** seen in PS5 packages include: 0x2000 `param.json`, 0x2010 `playgo-hash-table.dat`,
  0x2011 `playgo-ficm.dat`, 0x040A `imagedigs.dat`, 0x1280 `icon0.dds`, 0x12A0 `pic0.dds`, and the trophy and
  UDS UCP archives.
- The plugin lists all of them under `pkg_metadata/`, together with the FIH and CNT headers.

### Outer PFS: the "data-first" layout

**Layout** (verified on a real package):
- The superblock sits near the **end** of the image, at the FIH 0x20 offset, not at block 0.
- File data occupies the leading blocks: `pfs_image.dat` starts at block 0.
- The inode table is right after the superblock (InodeBlockSig `db[0]` = superblock block + 1).
- Block numbers in inodes stay relative to the image start.
- On the real package: mode 0xD (S32 inodes), 5 inodes, superroot entries `inode_flat_path_table` and `uroot`,
  and `uroot` containing `pfs_image.dat` (flags compressed) and `naps_pkg_layout.dat`.

**Two encryption variants:**
1. **Plain / "PPRPLAIN-NOAUTH!" seed** (real 216 GB package): mode says encrypted, but every block is stored in
   the clear. The plugin first tries opening the image without decryption.
2. **Encrypted** (LibProsperoPKG-built debug package): each whole **64 KiB block is one AES-XTS unit**.
   - Blocks of `pfs_image.dat`'s data range use the XTS sector number = block index.
   - All other blocks use `0x800000000000 | block index` (bit 47 = "signed block").
   - The superblock block is plaintext.
   - To find the data range: decrypt once treating every block as signed, read `pfs_image.dat`'s first block
     and the next file's (or the superblock's) block, then decrypt again with the right kinds.

**PS5 key candidates:**
- EKPFS = `ComputeKeys(cid, "0"×32, 1)` with **SHA3-256** as H. SHA-256 is tried as a fallback.
- The XTS key uses new crypt: `HMAC(HMAC(EKPFS, seed), LE32(1) || seed)`.
- On the LibProsperoPKG-built package, SHA3 with new crypt worked (verified). SHA-256 and the old schedule did
  not.
- Retail packages use a per-console image key and cannot be opened.

### Inner image (`pfs_image.dat`)

Checked by its first bytes:
- **`PFSC` with version 0:** zlib PFSC wrapping a classic PFS (same as PS4).
- **`PFSC` with version 2/3:** Kraken PFSC container (LibProsperoPKG's `ProsperoCompressedPfsFile`).
  **Not supported**; not seen.
- **PFS superblock:** a plain inner PFS.
- **Anything else, with `naps_pkg_layout.dat` present:** the **nwonly data-first** image, made of NAPS spans.
  See [naps-kraken.md](naps-kraken.md). The real package starts with the `keystone` file's bytes.
