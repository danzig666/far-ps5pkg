# Changelog

## Unreleased

- **Fixed: GCC/MinGW builds crashed** with heap corruption (0xC0000374) when a thread that had decoded
  Kraken data exited. 1.4.0's per-thread scratch memory is replaced by a small shared pool. The MSVC
  builds in the 1.4.0 release (and ps5img 1.1.1) were not affected. With GCC 15.2, decoding is about
  9 % faster than 1.3.0 (1152 → 1255 MB/s per thread).

## 1.4.0 (2026-12-05)

- **Kraken decoding about 26 % faster** (995 → 1254 MB/s per thread, MSVC, from memory):
  - per-thread scratch memory instead of zero-filled buffers per half;
  - stored arrays read in place;
  - whole-chunk copies for short literal runs and matches;
  - an unchecked fast path in the Huffman loop.
  All 714,965 spans of a 38 GB package and a GTA VI sample decode byte-identically to the previous
  decoder; AddressSanitizer runs with corrupted spans are clean. See [docs/kraken.md](docs/kraken.md).
- **Docs:**
  - [plan-pkg-layout-writer.md](docs/plan-pkg-layout-writer.md): a plan, not implemented, for writing the
    unsigned layout of a PS5 package, without any signing or encryption;
  - [naps-kraken.md](docs/naps-kraken.md): NAPS findings reported by ProsperoPkgTool, each compared with
    this reader.
- **Moved out:** the `ps5img` command-line tool now lives in its own repository,
  [danzig666/ps5img](https://github.com/danzig666/ps5img), with this repository as a submodule. The
  release zip no longer contains `ps5img.exe`; get it from ps5img's releases.
- **Changelog:** this file, also included in the release zip.

## 1.3.0 (2026-12-01)

- **`ps5img c pkg`:** builds PS5 fake packages from a game folder by running your own Sony
  `prospero-pub-cmd.exe`. ps5img signs and encrypts nothing itself. This part is GPL-3.0-or-later,
  with project rules adapted from fpkg-builder.
- **`open_image()`:** the package core opens a `.pkg`, `.ffpfsc`, `.ffpfs`, `.ffpkg` or `.exfat` and
  tells them apart by their contents; `ps5pkgx` uses it.
- **Analysis tools:** `tools/pkgdump.py`, and `krakencheck -stats` and `-inner=<file>`.

## 1.2.0 (2026-12-01)

- **New Kraken decoder:** more than twice as fast, about 1 GB/s per thread. Byte-identical to the
  previous decoder on every span of a 38 GB package and a GTA VI sample.
- **Rewritten NAPS reader:** several threads can read large packages at once.
- **Licence:** the package-reading core is GPL-2.0-or-later; the plugin as a whole stays GPL-3.0.
- **`CMakeLists.txt`:** builds the core as a library (`ps5pkg_core`) and the `ps5pkgx` list/extract
  tool, with MSVC or MinGW GCC.
- **`krakencheck`:** checks, benchmarks (`-bench`) and fuzzes (`-fuzz`) the decoder on a package.

## 1.1.1 (2026-11-26)

- **Fixed:** delta-remastered PS5 packages extract correctly. NAPS spans are now located by their
  compressed offset, not by their tweak index.

## 1.1.0 (2026-11-26)

- **`ps5img c`** takes the format from the image's extension (`ps5img c game.ffpfsc folder\`).
- **README:** says that `ps5img.exe` works on its own, without Far.

## 1.0.0 (2026-11-26)

- **First release** of `ps5pkg.format`, a 7-Zip format plugin that Far Manager 3's ArcLite loads.
- **Read and write:** `.ffpkg` (UFS2), `.exfat`, `.ffpfsc` and `.ffpfs`.
- **Read only:** PS4 fake `.pkg` and PS5 debug/fake `.pkg`, including NAPS/Kraken "nwonly" images.
- **`ps5img.exe`** command-line tool and `install.ps1`.
