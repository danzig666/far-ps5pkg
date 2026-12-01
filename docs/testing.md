# How the formats were verified

## Round trips (all formats)

[`ps5img`](https://github.com/danzig666/ps5img) drives the handlers through the same COM interfaces ArcLite uses. With `PS5IMG_DLL` set, it loads
`ps5pkg.format` and goes through its exports exactly as ArcLite does.

The test tree had:
- nested folders, an empty folder and an empty file;
- a name over 120 characters;
- a 5 MB random file and a 3,000-file folder, so directories span several blocks or 512-byte chunks.

Checks run for `.ffpkg`, `.exfat`, `.ffpfs` and `.ffpfsc`:
- create, list, test, extract, compare;
- add a folder, replace a file, delete folders, compare again.

## Independent checks

| Format | Check |
|---|---|
| `.ffpfs` | MkPFS `verify --source-dir`: 0 errors, 0 warnings, every file hash-checked |
| `.exfat` | MkPFS `verify --format exfat`; it also flags a deliberately corrupted copy |
| `.ffpfsc` | MkPFS `unpack --deep` extracts identical files |
| MkPFS images (`pack folder`, `--raw`, `--raw` with per-file PFSC, `pack exfat`) | read back identical by this plugin |
| `.ffpkg` | UFS2Tool `fsck_ufs -f -n`: all 5 phases clean, including multi-cylinder-group images with 4 KiB blocks and double-indirect files |
| UFS2Tool `makefs` images (64K/64K and 32K/4K) | read back identical |
| PS4 fake PKG (LibOrbisPkg `PkgBuilder`, 28 and 3,308 files) | game files extract byte-identical. The builder's own additions: `sce_sys/keystone` is added and `param.sfo` is moved to the CNT |
| PS5 debug PKG (LibProsperoPKG `ProsperoPackageBuilder`) | encrypted data-first outer PFS opens with the SHA3 / new-crypt key. Its inner image could not be cross-checked: LibProsperoPKG's own extractor fails on it |
| real 216 GB PS5 fake PKG (nwonly, plain outer) | 188 game files listed. `param.json` matches the CNT copy, `eboot.bin` is a valid SELF, and parallel and serial decoding agree |

Nothing was tested on a console.

## Running the reference tools on Windows

- **.NET:** a local .NET 10 SDK (from `dotnet-install.ps1 -InstallDir …`) is enough. Older targets run with
  `DOTNET_ROLL_FORWARD=Major`, or with `-p:TargetFramework=net10.0`.
- **UFS2Tool:** `UFS2Tool.exe` has a manifest that **requests administrator rights** (it is meant for raw disks).
  For image files, run `dotnet UFS2Tool.dll …` instead; it needs no elevation.
- **MkPFS:** needs `cryptography`, `zlib-ng` and `isal` (pip). Run it as `python -m mkpfs` with `PYTHONPATH`
  pointing at the clone.
- **LibProsperoPKG's builder:**
  - Refuses trees with more than about 255 small files (`NAPS u2c delta value … exceeds the single-byte
    field`).
  - Can crash with `IndexOutOfRangeException` when `param.json` lacks a content ID.

## Pitfalls hit during development

- **Compressed PFS sizes:** `size` is the stored length and `size2` is the logical length, despite the name
  "size_compressed".
- **UFS2 directory chunks:** see [images.md](images.md). An entry ending 4 bytes before a chunk boundary broke a
  naive chunk-finishing scan.
- **PS5 PKG headers:** the PS5 FIH field at 0xA0 is not the CNT size.
- **Flagged-but-plain files:** PS5 outer images flag `naps_pkg_layout.dat` as compressed, but it is stored as
  is. Read it raw, not through PFSC.
- **Encrypted but plain:** PS5 outer images marked encrypted may be plain (`PPRPLAIN-NOAUTH!` seed). Try plain
  first.
- **Long paths:** Windows' 260-character limit hits deep game trees. The CLI writes with `\\?\` paths.
