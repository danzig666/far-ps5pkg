# Format notes

Byte-level notes gathered while writing this plugin, together with how each part was verified.
Everything here is about **fake/debug/homebrew** packages and images. Retail packages use per-console
keys, and nothing here opens them.

| File | Contents |
|---|---|
| [pfs.md](pfs.md) | PFS (PlayStation File System) v1/v2: superblock, inodes, dirents, flat path table, PFSC compression, the PPR-PFS variant |
| [images.md](images.md) | PS5 backup image formats: `.exfat`, `.ffpkg` (UFS2), `.ffpfs`, `.ffpfsc`, and the layouts this plugin writes |
| [pkg.md](pkg.md) | PS4 CNT packages, PS5 FIH packages, key derivation, the data-first outer PFS, per-block XTS |
| [naps-kraken.md](naps-kraken.md) | The PS5 "nwonly" inner image: `naps_pkg_layout.dat`, the span plan, and Kraken span decoding |
| [kraken.md](kraken.md) | The Kraken decoder: entropy arrays, LZ chunks, the PS5 long-length substream, how it was verified |
| [far-arclite.md](far-arclite.md) | How Far Manager 3 / ArcLite loads external 7-Zip formats, include masks, update support, install gotchas |
| [testing.md](testing.md) | Reference tools, how each format was cross-checked, and pitfalls found along the way |
| [plan-pkg-layout-writer.md](plan-pkg-layout-writer.md) | Plan (not implemented): a native writer for the unsigned layout of a PS5 package, without any signing or encryption |

## Confidence markers

- **verified**: checked against real files or an independent implementation (details in [testing.md](testing.md)).
- **reference**: taken from a reference implementation's source code and used as is, without independent confirmation.
- **unverified**: believed true but not confirmed. Treat with care.

## Main sources

| Project | Language | License | Used for |
|---|---|---|---|
| [PSBrew/MkPFS](https://github.com/PSBrew/MkPFS) | Python | GPL-3.0 | PFS/PFSC/exFAT writer and verifier for `.ffpfs`/`.ffpfsc`/`.exfat` |
| [SvenGDK/UFS2Tool](https://github.com/SvenGDK/UFS2Tool) | C# | BSD-2 | UFS2 newfs/makefs/fsck for `.ffpkg` |
| [maxton/LibOrbisPkg](https://github.com/maxton/LibOrbisPkg) | C# | LGPL-3.0 | PS4 PKG/PFS/PFSC reader and builder, fake keys |
| [drakmor/LibProsperoPKG](https://github.com/drakmor/LibProsperoPKG), `main` | C# | GPL-3.0 | PS5 PKG builder/reader (FIH, outer PFS) |
| same, branch `feature/full-ppr-pkg-roundtrip` | C# | GPL-3.0 | NAPS planner (the only public code that reads real nwonly packages); its Kraken decoder was the test oracle for `src/kraken.cpp` |
| [knutwurst/ps5-ultrapack](https://github.com/knutwurst/ps5-ultrapack) | Python + C# | GPL-3.0 | How a working tool browses large PS5 packages without unpacking them |
| [drakmor/ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus) | C | GPL-3.0 | Which image types the console-side mounter accepts |
| [FarGroup/FarManager](https://github.com/FarGroup/FarManager) `plugins/arclite` | C++ | BSD-3 | How ArcLite loads, detects and updates formats |
| 7-Zip 26.01 source | C++ | LGPL | `IInArchive` / `IOutArchive` interfaces |
