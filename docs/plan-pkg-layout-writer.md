# Plan: native PS5 package layout writer (unsigned)

This plan is for an implementer, human or LLM, adding a writer to far-ps5pkg. The writer builds the **layout** of a
PS5 "nwonly" fake package (FIH + CNT + outer PFS + NAPS + inner PPR-PFS) from a game folder, without
Sony's Publishing Tools.

## 1. Scope

**In scope:** everything about the file format that needs no key:
- the inner PPR-PFS image (superblock, inodes, dirents, flat path tables);
- NAPS spans, Kraken/stored encoding and `naps_pkg_layout.dat`;
- the data-first outer PFS holding `pfs_image.dat` and `naps_pkg_layout.dat`;
- the CNT header and entry table with the metadata entries taken from `sce_sys`;
- the FIH header;
- the project rules already in ps5img's `pkgmake.cpp`: which files are left out, `param.json` handling and
  SELF repair.

**Out of scope. Do not implement any of these, in any form:**
- deriving package, image or entry keys (`ComputeKeys`, EKPFS, passcode handling);
- creating or changing a keystone, licence, image key or any other key-wrapping entry;
- AES-XTS or any other encryption of the outer image or entries;
- RSA signatures, keyed HMACs (the HMAC slots in signed inodes, keyed digests), and any header digest or
  signature that needs a key;
- reading key files, `right.sprx`, `keys.bin` or similar, even if a user points to them.

Fields that need a key are written as **zeros**. The output is a structurally valid package that far-ps5pkg,
`pkgdump.py` and `krakencheck` can read. It is **not** expected to install or run on a console, and the tool
must say so. The supported way to build installable packages stays `ps5img c pkg` with the user's own
`prospero-pub-cmd.exe`.

A `sce_sys/keystone` found in the source folder is copied byte for byte as an ordinary opaque file, the
same as any other game file. It is never generated, parsed or changed.

## 2. Why this is worth building

- **Writer round trips:** far-ps5pkg's PS5 reader can only be tested on packages someone else built. A
  writer allows create → read → compare tests on any tree, including edge cases (holes, 0-byte files,
  thousands of files, spans across file boundaries).
- **Encoder check for the Kraken decoder:** every encoded span must decode byte-identically through
  `kraken.cpp`.
- **Small test packages** for development with no Sony tool and no real game data, matching the rule
  "small dummy test packages for testing".
- **Layout study:** comparing our output with Sony-built packages field by field shows which fields we
  still don't understand.

## 3. Ground truth and tools

1. **Reference packages:** build small Sony packages with `ps5img c pkg` from dummy folders (a few files; one
   file > 256 KiB; one all-zero file; a 0-byte file; nested folders; 300+ small files). Keep them under
   `C:\Claude\far-ps5pkg\testdata\ref\` (git-ignored). Never use or copy real game packages as test data.
2. **`tools/pkgdump.py`** dumps FIH, CNT, outer PFS, NAPS and, with `--inner`, the inner inodes and dirents.
   Extend it as needed. The comparison tests rely on its output.
3. **`krakencheck -stats` / `-inner=<file>`** decodes every span and writes the decoded inner image.
4. **far-ps5pkg's reader** (`pkg.cpp`, `naps.cpp`, `pfs.cpp`) is the main consumer and must open
   everything the writer produces.
5. **Format notes:** [pkg.md](pkg.md), [naps-kraken.md](naps-kraken.md), [kraken.md](kraken.md),
   [pfs.md](pfs.md). Update them whenever the writer settles a field.

6. **Related work: [ps5-ultrapack](https://github.com/knutwurst/ps5-ultrapack)** (GPL-3) builds PS5 packages
   with a prebuilt, IL-patched copy of drakmor's LibProsperoPkg 1.2.0, whose source for that build isn't
   public. Its docs report that the library's inner image, NAPS and CNT output match a Sony-built package
   byte for byte once the outer image is forced to PlaintextNoAuth. They also report the launch
   requirements in §8 (plain outer image, DRM type 16 for standard titles, `icon0.dds` in the CNT). Use
   its docs as hints to check against our own references. Its code and the library's are GPL-3, so
   none of it goes into the GPL-2+ core.
7. **Related work: [ProsperoPkgTool](https://github.com/pearlxcore/ProsperoPkgTool)** (MIT, C#) is a fully native
   builder, including its own Kraken encoder, NAPS layout builder and DDS encoder. It also does the signing
   and encryption, with key files committed in its repo; ignore that part completely. Its class names
   match LibProsperoPkg's (GPL-3) one for one, so where its code came from is unclear: use its documented
   findings as hints, not its code. Those findings are listed in [naps-kraken.md](naps-kraken.md). Its
   packages have not been tested on a console.

**Rule for every field:** take a value only from the notes or from a measured reference package. If a field
is unknown, compare at least three reference packages to find out whether it is constant, derived (size,
count, offset, unkeyed hash) or keyed. Keyed and unexplained fields stay zero, with a `TODO(keyed)` or
`TODO(unknown)` comment and an entry in the doc.

## 4. Architecture

New files in `src/` (GPL-2.0-or-later, like the rest of the core):

| File | Contents |
|---|---|
| `pkg_write.h/.cpp` | `PkgLayoutWriter`: the driver; FIH and CNT; ties the stages together |
| `ppr_write.cpp` | inner PPR-PFS builder |
| `naps_write.h/.cpp` | span cutting, encoding, CblockInfo/u2c/fidx tables, `naps_pkg_layout.dat` |
| `kraken_enc.h/.cpp` | Kraken encoder (stored, entropy-only, then LZ) |
| `pfs_write.cpp` (extend) | data-first outer PFS (superblock near the end, S32 inodes with zero HMACs) |

Test tool: `tools/pkglayout.cpp` → `pkglayout.exe <srcdir> <out.pkg> [options]`, built by `build.cmd`
next to `krakencheck.exe`. Add a ps5img command later, once the writer is stable, with a name and a
warning that make clear the result is unsigned, e.g. `ps5img c pkg-unsigned`.

**Pipeline:** each stage is a pure function from a plan to bytes, with streaming for file data.

```
srcdir ──► A. project plan ──► B. inner PPR-PFS plan ──► C. NAPS encode ──► D. outer PFS ──► E. CNT ──► F. FIH
              (files, sce_sys)     (logical files,          (spans +           (pfs_image.dat,    (entries)   (header,
                                    offsets, metadata)       layout table)      layout.dat)                    offsets)
```

The output is written front to back into `<out>.tmp`, with headers patched at the end, then renamed. Nothing
holds a whole file in memory; peak memory should stay under ~1 GB for a 100 GB tree.

## 5. Stage A: project plan

Reuse ps5img's `pkgmake.cpp` rules. Move the shared parts into a small, licence-compatible module, or
duplicate them with a note, because ps5img is GPL-3 and the core is GPL-2+. The project rules came from
fpkg-builder (no stated licence), so keep that credit.

- Walk the tree with `\\?\` paths. Reject names Sony refuses (`pkg_name_ok`) so both builders accept the
  same input.
- Split `sce_sys` into:
  - **files kept in the inner image:** everything Sony keeps, including `param.json`, the PNG icons,
    `keystone` (copied as is) and trophies;
  - **files that become CNT entries:** decided from the reference packages, e.g. `param.json` → 0x2000
    (also kept inside), `icon0.dds` → 0x1280, `pic0.dds` → 0x12A0, playgo tables → 0x2010/0x2011;
  - **files Sony generates that we can't:** licence files, `right.sprx`, keyed digests. Leave them out and
    list them in the summary.
- Read `param.json` for the content ID, title ID, version and the `kernel` / attribute fields already handled
  in `pkgmake.cpp`. Apply the same `applicationDrmType` and attribute rules so the metadata matches what
  Sony's tool would produce.
- SELF repair (legacy magic → `54 14 F5 EE`, `.sceversion` alignment) as in `pkgmake.cpp`, applied as a
  streaming filter rather than by rewriting source files.
- **Output:** an ordered list of `{inner path, source path or generator, size, flags}`. The order follows
  the reference packages; see stage B.

## 6. Stage B: inner PPR-PFS

**Format:** PFS v2, mode **0x18** (PPR direct offsets + case-insensitive), 64 KiB blocks, D32-sized
(0xA8) inodes whose tail starts with an **i64 absolute byte offset** at 0x60. There is no `uroot`:
inode 0 is the root.

**Data-first layout:** the file data comes first, and the metadata (superblock, inode block, dirents,
`inode_flat_path_table`, `apr_flat_path_table`, `afid_to_ino_table`) is the **last** NAPS logical file.
The real package starts with the `keystone` bytes, so measure the file order from references:
1. Dump the inner inode order and data offsets of every reference package (`pkgdump.py --inner`).
2. Work out the ordering rule (sce_sys first? sorted? by size? PlayGo chunk?) and the alignment between
   files (none, 16 B, 64 KiB?). Write the rule into [pfs.md](pfs.md).
3. Implement that rule, and an option to take the order from a reference package for tests.

**Steps:**
1. Assign inode numbers: root 0, then directories and files in the order the references use. Check
   whether the metadata tables have inodes of their own.
2. Lay out file data offsets. Files are contiguous from their i64 offset for `size` bytes.
3. Build the dirents (`align8(namelen + 17)` entries, `.`/`..`, entries never crossing a block) with the
   packing the references show.
4. Build the flat path tables. `inode_flat_path_table` uses the known hash
   (`h = toupper(c) + 31*h`, full path, case-folded) plus collision handling. `apr_flat_path_table` and
   `afid_to_ino_table` are not documented yet: reverse them from references with many files and a forced
   hash collision, document them, then implement them. Keep them out of milestone 2 if they are still
   unclear by then. The reader doesn't need them.
5. Write the superblock (version 2, magic, mode 0x18, inode count, `ndblock`, InodeBlockSig `db[0]` →
   inode block) into the metadata logical file. Copy every unknown superblock field from the references
   if it is constant; otherwise zero it and add a `TODO(unknown)`.
6. Inode times, uid/gid and permission bits as in the references (likely fixed values).

**Output:** a list of **logical files** for NAPS: each game file in order, then the metadata blob. Each one
has a logical start offset (fidx) and a byte source.

## 7. Stage C: NAPS encoding

### 7.1 Cutting spans
- The logical space is cut into **ublocks** of 256 KiB. Each logical file starts on a span boundary
  (fidx gives its start); find out from references whether files start ublock-aligned or can share a
  ublock, and how "continuation" fidx entries (type bit 0x40) arise. A likely candidate is files larger
  than some limit, or files split across PlayGo chunks.
- A span covers at most 256 KiB of logical data. Spans over 128 KiB are **two independent halves**: the
  first half is seeded, the second is seedless and may back-reference the first.
- **All-zero spans** are written as the 16-byte zero/hole token (`clen 0x10`, `first 8`, odd mode 1,
  even mode 1). An even-half-only hole uses the 8-byte token. Take the exact token bytes from a reference
  package that holds a zero file.

### 7.2 Encoding a span (milestones in §9)
1. **Stored:** `clen == ulen`, both halves stored. This is always valid, so it is the fallback.
2. **Entropy-only:** a half without the newLZ bit is a bare entropy array. Use type 0 (raw) or type 2
   (Huffman, one core, three streams, new code-length transmission) for the literal bytes.
3. **LZ (newLZ):** a greedy or lazy match finder (hash chains, 128 KiB window per half, the second half may
   reference the first), producing the literal, command, offset and literal-length arrays plus the
   dual forward/backward bitstream described in [kraken.md](kraken.md). Start with sub/delta literals off
   (mode bit 2 clear), one offset table, and Huffman type 2 for every array.
- Pick the smallest of the candidates; a half whose encoding isn't strictly smaller than its size is stored.
- KDE predictor 0 and the identity shuffle (shuffle index = `numShufflePatterns` = 0) for every span,
  because the reader rejects anything else and no reference uses them.
- **Self-check:** every encoded half is decoded at once by `kraken.cpp` and compared. A mismatch is a hard
  error, never silently stored instead, so encoder bugs surface during testing. A `-paranoid=0` option can
  turn this off later for speed.
- Encode spans in parallel (batches of e.g. 256 spans per worker pool round, as `pfs_write.cpp` does for
  PFSC), then write them out in order.

### 7.3 Compressed placement
- Spans are stored back to back in `pfs_image.dat`. Check in references whether spans are padded or
  aligned (16 B? never crossing 64 KiB?) and copy that rule.
- **Run-bases:** a run-base CblockInfo starts a run with `coffsetStart256K`, `tweakIdxStart` and a key
  table index. Find out from references when a new run starts (each file? each 256 KiB of compressed
  data? each 64 KiB block crossed?). For a fresh build set `tweakIdxStart = compressedOffset >> 16`, as
  measured. This is block numbering only; nothing is encrypted. Use key table index 0 and `numKeys = 1`.
- The terminal bit and the final entries follow the references (what follows the last span: a terminal
  entry? a sentinel run-base?).
- **Already known** (ProsperoPkgTool's notes, summarized in [naps-kraken.md](naps-kraken.md)):
  - a run-base's position is `coffsetStart256K << 18` plus the next entry's low 18 bits;
  - a stored 256 KiB span is written with even = odd = 1 and `clenEvenMinus1` = 131071, and its 18-bit
    deltas wrap to 0;
  - zero tokens take up their 8 or 16 bytes in `pfs_image.dat`;
  - a run-base can point back to bytes already stored, so identical spans can be **deduplicated**. That's
    optional; build it after milestone 5, with a hash of each encoded span;
  - `numUBlocks` is rounded up; the exact size is the last fidx entry;
  - files can be separated by whole 256 KiB gaps that hold no span. Find out from the references whether
    Sony's tool leaves such gaps (alignment? PlayGo chunks?); our writer doesn't have to.

### 7.4 `naps_pkg_layout.dat`
Write the header and tables exactly as in [naps-kraken.md](naps-kraken.md):
- header words (`numFiles − 1`, compression type, `numKeys − 1`, `numShufflePatterns` = 0, `numUBlocks`,
  `numOuterBlocks`, `numCblockInfo − 2`);
- **outer block digests** (8 bytes × outer blocks): check whether they can be recomputed from the block
  bytes with an unkeyed hash (try truncated SHA-256 / SHA3-256 / CRC64 over the 64 KiB outer block, plain).
  If one matches, implement it. If none matches, they're probably keyed: write zeros and document that.
- fidx (40-bit offset + type byte), u2c (24-bit base + 7 deltas; **deltas must fit in one byte**, the
  LibProsperoPKG limit; see 7.5), align to 8, CblockInfo (72-bit records).

### 7.5 The u2c delta limit
LibProsperoPKG's builder fails on trees with many small files because a u2c delta exceeds 255. Look at
how Sony avoids that in the 300+ file reference: extra run-bases, padding ublocks, or a different
assignment of spans to ublocks. Implement that, and add a test tree that would overflow the naive layout.

## 8. Stages D–F: outer PFS, CNT, FIH

### Stage D: outer PFS (data-first)
- PFS v2, mode 0xD (signed, encrypted flag, case-insensitive) with the `PPRPLAIN-NOAUTH!` seed, stored in
  the clear: the form of the real package, which far-ps5pkg reads plain first. If a reference shows a
  different plain form, use that. Never write encrypted blocks.
- **Launch requirement (reported by ps5-ultrapack, see §3):** Sony's Publishing Tools always write this
  plain "PlaintextNoAuth" form. LibProsperoPkg's default random-seed AES-XTS outer wrap installed but was
  refused at launch with CE-100096-6 (FW 11.60). So the plain form is also the one that matches Sony's
  output, not just the simpler choice.
- File data first: `pfs_image.dat` from block 0 (flags: compressed, as in the references), then
  `naps_pkg_layout.dat` (flagged compressed but stored raw: a known quirk, copy it).
- Then the superblock near the end. The inode table follows it (InodeBlockSig `db[0]` = superblock block +
  1): **S32 inodes**, 5 inodes, superroot entries `inode_flat_path_table` and `uroot`, `uroot` holding the
  two files.
- The HMAC slots of the signed inodes are keyed: zeros. The block pointers, sizes and indirect blocks are
  written normally.
- Measure every other outer superblock and inode field from the references (size2, flags 0x4|0x8,
  times, nbackup, `ndblock`, the u32 at 0x368 vs 0x36C).

### Stage E: CNT
- Big-endian header, same layout as PS4 ([pkg.md](pkg.md)); 32-byte entry records; entry 0x200 holds the
  names of named entries.
- Entries written: the unkeyed metadata entries found in the source (param.json 0x2000, DDS icons, playgo
  tables, trophy and UDS archives), stored plain, `flags1` without the encrypted bit.
- Entries **not** written, or written as zero placeholders only if the reader needs the slot: digest tables,
  the image key, licence and keystone-related entries, `imagedigs.dat` if it turns out to be keyed. Note
  the decision for each entry id in [pkg.md](pkg.md).
- Header: entry count, table offset, body offset/size, content ID (from `param.json`), DRM type, content
  type 0x1A, PFS image offset/size. Digest and signature fields stay zero.
- **DRM type:** 0xF is the PS4 fake value. For PS5, ps5-ultrapack reports that Sony's tool writes **16**
  for a `"standard"` (`applicationDrmType`) Application and 0 for a free one. With 0 on a standard title
  the home screen shows a padlock and launch fails with CE-100022-5. Take the value from
  `param.json`'s `applicationDrmType` with that rule, and confirm it on the reference packages.
- **`icon0.dds` is required:** ps5-ultrapack reports that a package without the `icon0.dds` CNT entry
  installs but never starts (CE-100096-6 / CE-100022-5). Localized `icon0_NN.dds` / `pic1_NN.dds`
  variants belong in the CNT too. So DDS generation from `sce_sys/icon0.png` (and `pic0/pic1/pic2`) is
  part of the CNT stage, not an extra. Until it exists, a DDS is written only when the source has one
  (e.g. after `conv` from a package), and the tool warns when `icon0.dds` is missing. Measure the DDS
  format Sony writes (size, BC format, mipmaps) from the references, and use a permissively licensed
  BC encoder or write one.

### Stage F: FIH
- `\x7FFIH`, byte 5 = 0x00 (debug/fake), outer PFS offset 0x10000, outer PFS size, absolute offset of the
  outer superblock (0x20), CNT offset (0x58).
- Everything else from references: constant fields are copied, size/offset fields are computed, and
  everything keyed or unexplained is zero. Remember that 0xA0 is **not** a size.
- The optional "SI" ZIP after the CNT is left out unless a reference shows the reader or tools need it.

## 9. Milestones

Each milestone ends with its tests passing and the docs updated. The steps are small enough for an
LLM agent to finish one per session.

| # | Milestone | Done when |
|---|---|---|
| 0 | Reference set and field census | 5+ Sony-built dummy packages, `pkgdump.py` dumps saved, a field table (constant / derived / keyed / unknown) committed as `docs/pkg-write-fields.md` |
| 1 | Inner PPR-PFS writer, standalone | a tree round-trips through a raw PPR-PFS image read by `pfs.cpp`; inode/dirent layout matches the reference dump for the same tree |
| 2 | NAPS with stored spans + zero tokens | `naps.cpp` builds the same span plan shape as Sony's for the same tree (span count, fidx, u2c, run-bases, offsets); a hand-built `pfs_image.dat` + layout decodes to the inner image byte-identically |
| 3 | Outer PFS, CNT, FIH: whole package | `pkglayout` output opens in far-ps5pkg and ps5img: `l`, `t`, `x` give the source files byte-identically; `pkgdump.py` shows the same structure as the reference |
| 4 | Kraken entropy-only encoding | every encoded half decodes through `kraken.cpp`; output smaller than stored on text-like data |
| 5 | Kraken LZ encoding | random + text + binary corpora round-trip; compression within a reasonable factor of Sony's on the reference trees (measure, don't promise) |
| 6 | Scale and edge cases | 300+ small files (u2c limit), a 10 GB dummy tree in bounded memory, 0-byte files, deep paths, multi-threaded encode deterministic (same output for any thread count) |
| 7 | Optional: ps5img command | `ps5img c pkg-unsigned` with clear "not installable" wording in help, README and manual |

## 10. Testing

- **Unit tests** (a small C++ test exe built by `build.cmd`, or a `krakencheck` option): bit packers for fidx, u2c and
  CblockInfo against hand-computed values; flat-path hash; dirent packing; Kraken encoder → decoder on
  fuzzed buffers (all zero, all one byte, random, repeating, 1 byte, exactly 128 KiB, 128 KiB + 1, 256 KiB).
- **Structural diff:** `pkgdump.py` on our package and on Sony's for the same tree, with a script that
  compares every field except a list of known differences (keyed fields, timestamps, compressed sizes),
  each with a reason.
- **Round trip:** `pkglayout src out.pkg` → `ps5img x out.pkg dst` → compare trees, for every test tree.
- **Determinism:** two builds of the same tree give identical files (fixed timestamps option).
- **No console tests.** The output is not meant to install. Don't try it on a PS5.
- Small dummy trees only. Keep any big-tree test (milestone 6) to synthetic data and a couple of minutes.

## 11. Rules for an implementing agent

- Read [pkg.md](pkg.md), [naps-kraken.md](naps-kraken.md), [kraken.md](kraken.md) and [pfs.md](pfs.md) before
  writing code; read `src/naps.cpp`, `src/kraken.cpp` and `src/pfs_write.cpp` for conventions.
- **Stop and ask** if a task seems to need a key, a signature, an encryption step, or reading key files.
  Zero the field, write `TODO(keyed)`, and move on. Never search for, download or copy key material.
- Don't copy code from LibProsperoPKG, LibOrbisPkg or other GPL-3 sources into the GPL-2+ core. Work from
  the notes and from measurements, as was done for `naps.cpp` and `kraken.cpp`.
- Never write to a reference package or a real game file; open them read-only.
- Build with `build.cmd` (MSVC). Commit per milestone with a message describing what was verified.
- Keep `docs/` in step: every field you settle goes into the format notes with how it was verified.

## 12. Open questions to settle in milestone 0

1. Inner file order and alignment rule; whether metadata tables have inodes of their own.
2. `apr_flat_path_table` and `afid_to_ino_table` formats.
3. When run-bases start; span padding/alignment in `pfs_image.dat`; the end-of-table entries; whether Sony
   leaves 256 KiB gaps between files. (How run-bases, stored spans and zero tokens are encoded is already
   known; see §7.3.)
4. How Sony keeps u2c deltas ≤ 255 with many small files.
5. When fidx continuation entries (type 0x40) appear; meaning of the other type bits.
6. Whether the outer block digests and `imagedigs.dat` are unkeyed hashes.
7. Which CNT entries the reader and `pkgdump.py` require, and which can simply be left out.
8. Constant vs derived fields in the FIH, the outer superblock and the outer inodes.
9. The DDS format Sony writes for `icon0`/`pic0`/`pic1`/`pic2` (dimensions, BC format, mipmaps), and the CNT
   DRM type value for standard and free titles.
