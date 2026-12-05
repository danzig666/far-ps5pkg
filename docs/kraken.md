# Kraken span decoding (`src/kraken.cpp`)

`src/kraken.cpp` is a new Kraken (Oodle "newLZ") decoder for PS5 NAPS spans, licensed GPL-2.0-or-later so
it can also be used in GPL-2.0 projects. It replaced a line-by-line translation of LibProsperoPKG's
`KrakenDecoder` (GPL-3.0, itself derived from ooz).

**How it was written:**
- Kraken has no public specification. The overall structure comes from general knowledge of the format,
  which in public sources traces back to ooz, so this is not a clean-room implementation.
- The code was written fresh around simple forward/backward bit readers, without copying from the earlier
  decoder or ooz.
- Details that differ in PS5 data (the "excess" substream below) were found by black-box testing: real
  spans were decoded and compared byte for byte with the old decoder's output, without reading its source.

## Bit readers

All bitstreams are read through two small classes. Past the end of their byte range, both return zeros.
Each stream checks afterwards how many bytes it actually used (bits rounded up to whole bytes).

- **`MsbBits`:** most significant bit of each byte first.
- **`LsbBits`:** least significant bit first.

Both read bytes either upwards from the start of a range (forward) or downwards from its end (backward).
Paired streams share one range, one from each end, and must together use exactly all of its bytes.

## NAPS framing

- **Span split:** a span of up to 256 KiB decodes as one or two halves. Spans over 128 KiB have a first half
  of exactly 128 KiB, made from the first `first` compressed bytes; the second half decodes from the rest.
- **Flags:** come from the NAPS half modes ([naps-kraken.md](naps-kraken.md)). A half is newLZ or not, and
  for newLZ uses "sub" (delta) or raw literals.
- **Non-LZ half:** stored if its compressed length equals its size, otherwise one entropy array.
- **Back-references:** the second half may reference the first. Matches are bounded by the span start.

## Entropy arrays

**Header:**
- The type is bits 4–6 of the first byte.
- **Type 0 (stored):** 12-bit size in two bytes if bit 7 is set, otherwise 18-bit size in three bytes,
  big-endian.
- **Other types, bit 7 set:** three bytes hold a 10-bit compressed size and a 10-bit (decoded − compressed
  − 1).
- **Other types, bit 7 clear:** five bytes hold an 18-bit compressed size and an 18-bit (decoded − 1).

| Type | Content | Status |
|---|---|---|
| 0 | stored bytes | seen, verified |
| 2 | Huffman, one block of three streams | seen, verified |
| 4 | Huffman, two blocks, output split at (n + 1) / 2 | seen, verified |
| 1 | tANS, 5 states, forward + backward streams | implemented, not seen; refused by default |
| 3 | RLE commands from the back, literals from the front | implemented, not seen; refused by default |
| 5 | concatenated or interleaved sub-arrays | implemented, not seen; refused by default |

The refused paths can be switched on with `KRAKEN_UNTESTED_PATHS`. They are written to the same
description but have never been checked against real data.

### Huffman code lengths

Code lengths are read MSB-first. The first bit selects the scheme:
- **`0`, original scheme:** another bit selects between two forms.
  - **Sparse list:** a count, a length width, then (symbol, length) pairs. A single symbol means the
    array is that byte repeated.
  - **Run form:** alternating gaps of unused byte values and runs of coded ones, with Exp-Golomb counts.
    Each length is coded as a zigzag delta from a running average, in Exp-Golomb with 0–3 extra bits.
- **`10`, newer scheme:**
  1. Symbol count.
  2. A truncated-binary number of "range" values.
  3. Unary-coded per-symbol values, with optional extra low bits. Each length is a zigzag delta from a
     running sum.
  4. The range values describe which byte values are coded: an optional leading gap, then (run, gap)
     pairs.

**Codes:** canonical, maximum length 11. Shorter codes come first; equal lengths keep transmission order.
Data is decoded with an 11-bit lookup on LSB-first bits.

**Streams:** each Huffman block has three streams:
- **A:** forward from the block start, its length a 16-bit LE prefix.
- **B:** backward from the block end.
- **C:** forward from the end of A.

Symbols are emitted A, B, C, A, B, C, …. A must end exactly at its stated length, and B and C must meet.
Two-block arrays put a 24-bit LE length of the first block (including its 2-byte prefix) before both
blocks.

## LZ chunks

Each LZ half, in order:

1. **Raw start:** 8 bytes copied raw, only at span offset 0.
2. **Excess byte:** present when bit 7 of the next byte is set (in every PS5 chunk seen). Bit 6 must be
   clear.
   - The low 5 bits give the length of a trailing long-length substream.
   - If bit 5 is set, a second byte follows and the length is `32 + (low5 | next << 5)`. This form was
     found by testing against real chunks.
3. **Literals:** an entropy array, at most the half's size.
4. **Commands:** an entropy array, one byte per command.
5. **Offset codes:** an entropy array. If its first byte has bit 7 set, it uses the scaled two-array form
   instead (not seen).
6. **Length codes:** an entropy array, at most a quarter of the half's size.
7. **Offset extra bits:** an MSB-first forward stream (A) and backward stream (B) over the rest of the
   chunk, excluding the trailing substream. Offsets alternate A, B, A, ….
   - For code `c` < 0xF0: `n = (c >> 4) + 4` bits `x`, then distance =
     `(((1 << n) | x) << 4) + (c & 15) - 248`.
   - Larger codes add 12 more bits (only relevant beyond 8 MB).
8. **Long lengths:** every length code 255 takes one long length, added to 255. A long length is coded as
   `z` zero bits, then `z + 7` bits starting with the terminating one, minus 64.
   - With the excess byte, they sit in the trailing substream: a forward and a backward MSB-first stream,
     alternating, which must use exactly all its bytes.
   - Without it, a gamma-coded count at the start of B is followed by the values in A and B.
   - Every length code becomes the stored value + 3.

**Commands:** each command byte has three fields:
- **Bits 0–1:** literal count. 3 means "take the next length".
- **Bits 2–5:** match length − 2. 15 means 14 + the next length.
- **Bits 6–7:** offset selector. 0–2 reuse a recent offset (moved to the front), 3 takes the next new
  offset.

Recent offsets start at 8. Each command copies its literals, then the match. Literals are added
bytewise to the bytes at the last offset in "sub" mode, or copied in raw mode. Leftover literals fill the
end of the half. All counts, offsets and lengths are bounds-checked, and every array and stream must be
fully used.

## Verification

`tools/krakencheck.cpp` decodes every Kraken span of a package (`-every=N` samples). Built with
`KRAKEN_ORACLE` and an older decoder linked as `kraken_oracle_decode_block`, it also compares the output
byte for byte. For example, the GPL-3 translation from commit `3f7f634`:
`git show 3f7f634:src/kraken.cpp`, compiled with `/Dkraken_decode_block=kraken_oracle_decode_block`.

**Results:**
- **Astro Bot fpkg (38.7 GB):** all 714,461 Kraken spans (33.6 GB compressed, 155 GB decoded) are
  byte-identical to the old decoder's output.
  - Every LZ chunk carries the excess byte.
  - No span used tANS, RLE, multi-part arrays or scaled offsets.
- **GTA VI fpkg (216 GB):** a sample of every 20th Kraken span was stopped after more than 60,000 spans.
  All of them were byte-identical, with no failures.
- **File level:** files read through the package reader with each decoder have identical SHA-256 hashes.
  Checked: `eboot.bin`, `param.sfx`, `sce_sys/disc_info.dat`, `ampr_emu.index` and the largest data file,
  a 583 MB video.
- **Speed:** measured with `krakencheck -every=70 -bench=3`: every 70th span (10,207 spans, 2.2 GB out),
  decoded from memory on one thread.

  | Build | This decoder | Old decoder |
  |---|---|---|
  | MSVC `/O2` | 978 MB/s | 464 MB/s |
  | GCC 15 `-O3` | 1128 MB/s | 503 MB/s |

  **December 2026 rework:** same benchmark, 10,214 spans:
  - MSVC `/O2`: 995 → 1254 MB/s, about 26 % faster;
  - GCC 15.2 `-O3` (WinLibs, as AnyPS5 builds it): 1152 → 1255 MB/s, about 9 % faster. Some ideas came from reading the Rust decoder of
  [kraken-mount](https://github.com/quer3q/kraken-mount) (GPL-3); none of its code was copied. The
  changes:
  - **No allocation per half:** the arrays of an LZ half go into a scratch area that is never cleared,
    instead of about eight zero-filled `std::vector`s per half. Scratch areas are lent from a small
    shared pool. A `thread_local` with a destructor was tried first: GCC/MinGW builds linked with the
    static runtime then corrupted the heap when a decoding thread exited.
  - **Stored arrays stay in place:** a stored (type 0) array is read where it lies in the chunk, not
    copied first.
  - **Whole-chunk copies:** literal runs up to 16 or 64 bytes and matches up to 16 or 32 bytes are copied
    in whole 8- or 16-byte chunks after one room check, with no loop over the length. The recent
    offsets update without a loop.
  - **Huffman streams:** the loop counts ahead how many unchecked refills each stream allows, and
    reuses the code list.
  - **Checks:**
    - all 714,965 Astro Bot spans are byte-identical to the previous decoder (commit `58ae728`);
    - a GTA VI sample of 30,000 spans (every 20th) is byte-identical;
    - `-fuzz` under AddressSanitizer reported nothing for 3,000 spans and 24,000 corrupted copies;
    - a GCC build checked every 20th Astro Bot span (35,749) on 4 threads: byte-identical.

  - **Bit readers:** refill from one 8-byte load while 8 bytes of their range remain.
  - **Huffman streams:** decode five symbols per stream per refill, from 16-bit table entries.
  - **Copies:** matches and literals are copied (or, for "sub" literals, added with SSE2) in 8- or
    16-byte chunks. The literal buffer keeps 16 spare bytes. Chunks may write past a run, but never
    past the output buffer.
- **Memory safety:** `krakencheck -fuzz` under MSVC AddressSanitizer reported nothing.
  - **Default build:** 3,000 spans and 24,000 corrupted copies.
  - **With `KRAKEN_UNTESTED_PATHS`:** 2,000 spans and 32,000 corrupted copies.
  - **Outcome:** corrupted copies either failed cleanly or decoded to some output. There is no checksum,
    so corruption in literal data can't be detected.
