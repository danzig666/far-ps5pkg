# PS5 "nwonly" inner images: NAPS layout and Kraken spans

Code: `src/naps.cpp` (layout + plan + random access) and `src/kraken.cpp` (decoder). Both are GPL-2.0-or-later.
- **Earlier versions:** C++ translations of LibProsperoPKG's `ProsperoNapsLayout` / `ProsperoNapsImage` /
  `KrakenDecoder` from the public branch `feature/full-ppr-pkg-roundtrip` (GPL-3.0). These notes were written
  from them.
- **`naps.cpp`:** rewritten from these notes.
- **`kraken.cpp`:** written separately; see [kraken.md](kraken.md).
- **Not clean-room:** the author of both had read parts of the earlier code.
- **Checks:** both were checked as black boxes against the earlier versions.
  - On GTA VI and Astro Bot, the span plans are identical in every field.
  - Thousands of random reads (including span boundaries, holes and large parallel reads) match. The new
    image was read from several threads at once.
  - Kraken spans decode byte-identically.

**Which code works:** LibProsperoPKG's `main` branch has an older, *modeled* NAPS parser. On a real 216 GB
package it produced nonsense: uniformly spread "predictor" values and non-aligned file offsets. Its extractor
also decoded the whole image into one in-memory array, capped at 2 GB. The `feature/full-ppr-pkg-roundtrip`
branch's parser and planner are correct. Tools that ship a newer prebuilt LibProsperoPkg 1.2.0 (for example
ps5-ultrapack's `ffpfsc-pkg-tool`) use the same planner.

## `naps_pkg_layout.dat`

Fixed-stride little-endian tables, in this order.

**Header:** 16 bytes, two u64 words:

| Bits | Field |
|---|---|
| w0 bits 0–23 | numFiles − 1 |
| w0 bits 24–25 | compression type |
| w0 bits 26–27 | numKeys − 1 |
| w0 bits 28–31 | numShufflePatterns |
| w0 bits 32–54 | numUBlocks |
| w0 bits 55+ | must be 0 |
| w1 bits 0–23 | numOuterBlocks |
| w1 bits 24–47 | numCblockInfo − 2 |
| w1 bits 48+ | must be 0 |

**Tables:**

| Section | Count | Record size |
|---|---|---|
| outer block digests | numOuterBlocks | 8 |
| shuffle patterns | numShufflePatterns | 8 |
| fidx (file offsets) | numFiles | 6 |
| u2c | `(numUBlocks + 8) >> 3` | 10 |
| (align to 8) | | |
| CblockInfo | numCblockInfo | 9 |

**Record formats:**
- **fidx:** 40-bit logical start offset + a type byte (type bit 0x40 = continuation). Logical file *i* spans
  `[off[i], off[i+1])`, and the last entry's offset is the total logical size.
- **u2c:** a 24-bit base CblockInfo index + 7 one-byte deltas. These give the first CblockInfo of each 256 KiB
  logical "ublock": `ublock & 7 == 0` uses the base, otherwise base + delta.
- **CblockInfo:** a 72-bit little-endian record. Bit 18 = run-base.

| Normal entry | Run-base entry |
|---|---|
| bits 0–17 `coffsetStartMod256K` | bits 0–17 `coffsetEndMod256K` |
| bit 19 terminal | bits 20–47 `tweakIdxStart` |
| bits 20–37 `uoffsetStart` | bits 48–49 key table index |
| bits 38–54 `clenEvenMinus1` | bits 50–71 `coffsetStart256K` |
| bits 55–57 even mode | |
| bits 58–60 odd mode | |
| bits 61–66 KDE predictor | |
| bits 68–71 shuffle index | |

On the real 216 GB package: 189 fidx entries (188 files), 2,214,710 ublocks, 2,362,470 CblockInfos,
0 shuffle patterns.

## Building the span plan

For each non-continuation logical file:
1. Find its first CblockInfo through u2c: the entry in that ublock's range whose `ublockBase + uoffsetStart`
   equals the file offset.
2. Walk entries, skipping run-bases. For a normal entry *c*:
   - `next` is the next entry. `logicalNext` is the one after it if `next` is a run-base.
   - **Compressed length:** `delta18(next.coffset, c.coffset)`. **Logical length:**
     `delta18(logicalNext.uoffsetStart, c.uoffsetStart)`. `delta18` adds 0x40000 when the difference is ≤ 0;
     the logical length is ≤ 256 KiB.
   - **Compressed offset:** `(run.coffsetStart256K << 18) | c.coffset` with `tweak = run.tweakIdxStart` if the
     previous entry is a run-base. Otherwise it is `previous.offset + previous.length`, with tweak advanced by
     the number of 64 KiB blocks crossed.
   - **Stored position** in `pfs_image.dat`: the compressed offset itself. The tweak index only numbers the
     64 KiB XTS units. In a freshly built package it equals `compressedOffset >> 16`, but after a delta
     remaster it does not, so `tweak × 0x10000 + (compressedOffset & 0xFFFF)` reads the wrong bytes.
     Verified: a remastered update package extracted wrongly with the tweak formula, and byte-identical to its
     source with the compressed offset.
   - **First-half length** (two-half spans): `clenEvenMinus1 + 1`.

On the real package this produced 2,214,813 spans. The total logical size, 580,572,872,704 bytes, equals the
`size2` of `pfs_image.dat`'s inode.

Every span there used KDE predictor 0 and the identity shuffle. Spans with a non-zero predictor, or a shuffle
index other than `numShufflePatterns` (the "none" sentinel), are rejected.

## Decoding a span

| Condition | Meaning |
|---|---|
| `clen == 0x10`, odd == 1, `first == 8`, even == 1, logical > 0x10 | deduplicated zero/hole span (the stored bytes are a token): output zeros |
| even-half-only hole (`clen == 8`, odd == 0, logical ≤ 128 KiB, same token) | output zeros |
| `clen == ulen` | stored raw |
| otherwise | Kraken; flags from the half modes (below) |

**Kraken flags:**
- **Even half:** mode bit 4 → 0x02 (newLZ), mode bit 2 → 0x01 (sub/delta literals).
- **Odd half:** mode bit 4 → 0x20, mode bit 2 → 0x10.
- Spans over 128 KiB are two independent halves: the first `first` compressed bytes decode to `[0, 128K)`, the
  rest to `[128K, end)`. The second half is seedless and may back-reference the first.
- A half without the newLZ bit is either stored (when its compressed length equals its size) or a bare entropy
  array.

**Kraken chunk:**
- An 8-byte raw seed (seeded half only).
- An optional "excess" byte with bit 0x80, giving a trailing substream length; values over 0x1F take a
  continuation byte.
- Then the literal, command, offset (optionally a two-table scaled form) and literal-length arrays.
- Then a dual forward/backward bitstream for offsets and long lengths.
- Entropy arrays of type 0 (raw) and 2/4 (Huffman: one or two cores, three streams each, old or new
  code-length transmission) are supported. Types 1 (TANS), 3 (RLE) and 5 (recursive) are refused by default;
  none were seen. Details in [kraken.md](kraken.md).

On the real package, 64 spans decoded, including the whole 3.6 MB metadata file. Extracted files were also
checked: `sce_sys/param.json` from the inner image is byte-identical to the separately stored CNT entry, and
`eboot.bin` starts with the PS5 SELF magic `54 14 F5 EE`. Single-threaded and parallel decoding give
identical output.

## Findings reported by ProsperoPkgTool

[pearlxcore/ProsperoPkgTool](https://github.com/pearlxcore/ProsperoPkgTool) (MIT, C#) documents these in its
`ProsperoPkgTool.CompatibilityTests/README.md`. We took them from that document only, not from its code.
Each line says whether far-ps5pkg already agrees with it.

| Finding | far-ps5pkg |
|---|---|
| A run-base's offset is `coffsetStart256K << 18` plus the next normal entry's low 18 bits, not `tweakIdxStart << 15` | same rule (`naps.cpp`, compressed-offset pass) |
| A stored 256 KiB span has even = odd = 1 and `clenEvenMinus1` = 131071. Its 18-bit compressed delta wraps to 0 | `delta18` turns a delta ≤ 0 into 0x40000, so the span is 256 KiB long and stored raw |
| Zero spans use the 8- and 16-byte token forms and still advance the compressed position by that length | the compressed-offset pass adds every normal entry's `delta18`, tokens included |
| Repeated compressed blocks can point back to the same stored bytes through a run-base | run-bases set the position directly, so a run-base pointing backwards works |
| `numUBlocks` is a rounded page count; the exact image size is the last fidx entry. On one package the image ends 128 KiB before `numUBlocks × 256 KiB` | the image size is taken from the last fidx entry |
| **Hidden gaps between files.** On one package, 26 gaps of exactly 256 KiB lay between files. They don't show in the 18-bit logical offsets, so summing span lengths across files puts every later file too early. Only fidx and u2c reveal them | not affected, by reading of the code: every file is placed at its own fidx offset and its first entry is found through u2c, so a gap is just a range no span covers, and it reads as zeros. **Not tested:** none of our packages has such a gap |

They also report that every KDE predictor in their LibProsperoPkg 1.2.0 sample is 0, as in ours.

## Finding the inner superblock

The inner image is data-first too: its metadata (superblock, inodes, dirents) is the **last** NAPS logical file.
Probe the start of the last few logical files for a PFS superblock (one span decode each), then offset 0. On
the real package the superblock was at 0x872CA00000:
- version 2, mode 0x18 (PPR direct offsets + case-insensitive), 238 inodes;
- block 64 KiB, one inode block right after the superblock;
- inode 0 = root, with no `uroot` (see the PPR-PFS notes in [pfs.md](pfs.md)).

## Random access

- Spans are sorted by logical offset. A read binary-searches the spans it touches, decodes the uncached ones
  (in parallel across all cores when the read covers two or more spans), and keeps an LRU cache of decoded
  256 KiB spans.
- Extraction reads in 16 MiB chunks so each read decodes about 64 spans in parallel.
- Measured from a network/VM-mapped drive with 56 MB/s raw reads: about 33 MB/s of logical output, I/O-bound.
- Opening the 216 GB package and listing its tree takes 2–4 s. That covers parsing the 50 MB layout and building
  the 2.2-million-span plan; the plan takes about 90 MB of memory.
