# far-ps5pkg — PS5 fake packages and images: Far Manager plugin + command-line tool

Two ways to use it:

- **`ps5pkg.format`** — a 7-Zip format plugin. Far Manager 3's bundled ArcLite loads it, so PS5 images open
  like ZIP/RAR: Enter / Ctrl+PgDn to browse, F5 to extract, F5/F6 into the panel to add, F8 to delete,
  Shift+F1 "other formats" to create new images. It also works in 7-Zip File Manager.
- **`ps5img.exe`** — a standalone command-line tool (no Far needed) to list, test, extract, create and
  modify the same images and packages, e.g. `ps5img c game.ffpfsc PPSA01234-app\` or
  `ps5img x game.pkg out\`. See [Command line](#command-line-ps5imgexe).

Format notes (byte layouts, key derivation, the PS5 NAPS/Kraken layer, ArcLite internals, how everything was
verified) are in [docs/](docs/README.md).

| Format | Extensions | Read | Write |
|---|---|---|---|
| UFS2 image (ShadowMountPlus `.ffpkg`, PS4 download0) | `.ffpkg` | yes | yes (newfs-style, 64 KiB blocks) |
| exFAT image | `.exfat` | yes | yes (64 KiB clusters) |
| PFS holding one image (MkPFS/ShadowMountPlus `.ffpfsc`) — shows the files of the inner exFAT/UFS2/PFS | `.ffpfsc` | yes | yes (PFSC zlib compressed, multithreaded) |
| plain PFS image | `.ffpfs`, `.pfs` | yes (incl. per-file PFSC) | yes (uncompressed) |
| PS4 fake PKG | `.pkg` | yes: metadata entries + game files | no |
| PS5 debug/fake PKG | `.pkg` | yes: metadata entries + game files (NAPS/Kraken "nwonly", PFSC or plain inner image) | command line only, through Sony's Publishing Tools (see [Creating a PS5 package](#creating-a-ps5-package-ps5img-c-pkg)) |

PS5 packages are read in place: only the NAPS spans a read touches are Kraken-decoded (in parallel for large
reads), so a 200 GB package opens in seconds. Spans that use a KDE predictor or byte shuffling are rejected
(none seen so far). The package metadata (param.json, icons, trophies, …) is listed under `pkg_metadata/`.

## Install

Requirements: Windows x64 and Far Manager 3 x64 with its bundled ArcLite plugin (tested with 3.0.6699).

### From a release (recommended)

1. Download `far-ps5pkg-<version>-x64.zip` from the [Releases](../../releases) page and unpack it anywhere.
2. Close Far Manager.
3. In PowerShell, in the unpacked folder:

   ```powershell
   powershell -ExecutionPolicy Bypass -File .\install.ps1 -FarDir "C:\Program Files\Far Manager"
   ```

   Use your own Far folder (the one that contains `Far.exe`). `-FarDir` can be left out when Far is in
   `Program Files\Far Manager` or `%FARHOME%` is set.
4. Start Far. Enter on a `.pkg` / `.ffpkg` / `.exfat` / `.ffpfs` / `.ffpfsc` file now opens it.

What `install.ps1` does:
- copies `ps5pkg.format` to `<Far>\Plugins\ArcLite\Formats\` (ArcLite loads every `*.format` file there at startup);
- adds `*.ffpkg,*.exfat,*.ffpfsc,*.ffpfs,*.pkg` to ArcLite's **include masks** — Enter only hands files matching
  these masks to ArcLite. It writes them into ArcLite's settings database (needs Python; a backup
  `*.db.bak-ps5pkg` is kept). Without Python it writes `arclite-ps5-masks.farconfig`, which you can import
  with `Far.exe -import arclite-ps5-masks.farconfig` (from an elevated prompt if Far runs as administrator);
- `-SevenZip` (elevated PowerShell) also copies the plugin into 7-Zip's `Formats` folder for 7-Zip File Manager;
- `-SkipMasks` only copies the plugin.

### Manual install

1. Copy `ps5pkg.format` into `<Far>\Plugins\ArcLite\Formats\` (create the folder).
2. Restart Far. Ctrl+PgDn on a file now opens it.
3. For Enter: F9 → Options → Plugins configuration → ArcLite, and append
   `,*.ffpkg,*.exfat,*.ffpfsc,*.ffpfs,*.pkg` to the include masks.

To uninstall, delete `ps5pkg.format` from the `Formats` folder.

### Build from source

Needs Visual Studio 2022 (or Build Tools) with the C++ workload:

```powershell
.\build.cmd        # -> build\ps5pkg.format, build\ps5img.exe, build\krakencheck.exe
.\install.ps1
```

**Package-reading core:** `CMakeLists.txt` builds just the core as a static library (`ps5pkg_core`) for use
in other programs. It needs no 7-Zip or Far interfaces and builds with MSVC or MinGW GCC.
- **Formats:** reads PKGs and `.ffpfsc`, `.ffpfs`, `.ffpkg` (UFS2) and exFAT images. `open_image()`
  (`src/image.h`) tells them apart by their contents.
- **Licence:** with `-DPS5PKG_GPL2_ONLY=ON` the library is GPL-2.0-or-later throughout.
- **`ps5pkgx`:** a small command-line tool on top of the core.
  - `ps5pkgx l <pkg>` lists the package or image; the first line names the detected format.
  - `ps5pkgx x <pkg> <outdir> <path>...` extracts files and directories, with `#progress` lines.
- **Windows only for now:** `crypto.cpp` uses Windows CNG.

Options in ArcLite's create/update "parameters" field (or `ps5img -name=value`): `label=`, `free=<MiB spare>`,
`inner=exfat|ufs2|pfs` (ffpfsc), `x=<zlib level>`, `mt=<threads>`, `store` (ffpfsc without compression),
`bs=<UFS2 block size>`.

## Command line: `ps5img.exe`

```
ps5img l|t <image>                  list / test
ps5img x <image> <outdir> [path...] extract (optionally only some paths)
ps5img c [ffpkg|exfat|ffpfsc|ffpfs] <image> <srcdir> [-label=X] [-free=MiB] [-inner=..] [-x=N] [-store]   (format from the extension if omitted)
ps5img a <image> <srcdir> [destdir] add / replace
ps5img d <image> <path>...          delete
ps5img c pkg <out.pkg> <srcdir> [-pubcmd=<prospero-pub-cmd.exe>] [-passcode=X] [-level=0-9] [-chunks=N] [-keystone=keep|new] [-verify] [-keep] [-force]
ps5img conv <image or .pkg> <new .ffpfsc|.ffpfs|.ffpkg|.exfat> [-dry] [options of c]
```
Set `PS5IMG_DLL=<path>\ps5pkg.format` to run it through the DLL exports, as ArcLite does.

### Converting: `ps5img conv`

`ps5img conv game.pkg game.ffpfsc` copies every file of a package or image into a new image, reading
straight from the source: no temporary folder, so it needs only the new image's space. The new image's
extension sets the format; the options of `ps5img c` apply (e.g. `-inner=ufs2` for `.ffpfsc`).

From a `.pkg`, the files a game dump keeps in `sce_sys` but a package stores as metadata entries
(`param.json`, `icon0`/`pic*` PNG and DDS, `snd0.at9`, `nptitle.dat`, `license.dat`/`.info`, the `playgo-*`
tables, `trophy2\`, `uds\`, …) go back into `sce_sys`, as in a dumped game. The package-only entries are
left out and listed: `fih_header.bin`, `cnt_header.bin`, `imagedigs.dat` and the `.digests`-style files.
`-dry` lists what the new image would hold without writing it.

### Creating a PS5 package: `ps5img c pkg`

`ps5img c pkg game.pkg PPSA01234-app\` builds a PS5 fake package (the "nwonly" layout) from
a game folder. ps5img does not sign or encrypt anything itself: it
prepares a Publishing Tools project from the folder and runs **Sony's `prospero-pub-cmd.exe`**, which you
need to have (the fpkg builder toolchains ship it). ps5img finds it from `-pubcmd=<exe or folder>`, the
`PS5IMG_PUBCMD` environment variable, the folder of `ps5img.exe`, or `PATH`.

What it does with the folder (which is never changed):
- every file goes into PlayGo chunk 0, except files Publishing Tools generates itself or refuses
  (`sce_sys/` `pfs-version.dat`, `playgo-*.dat`, `imagedigs.dat`, `license.*`, `about/`, `*.dds`, …, and
  `sce_suppl/`, `sce_sc/`, `playgo-languages/`); it lists what it left out;
- the folder's own 96-byte `sce_sys/keystone` is used; without one, or with `-keystone=new`, a keystone is
  made for the passcode (`ks_create`); the default passcode is 32 zeros;
- `sce_sys/param.json` goes in with `applicationDrmType` `standard` and an `attributePub` (size class)
  chosen from the folder size, as the SDK 2.79 tools expect;
- `sce_sys/playgo-scenario.json` is used when present, otherwise one default scenario; each chunk
  language gets a 1 MiB placeholder under `playgo-languages/`;
- SELF files with the old magic or a misaligned `.sceversion` trailer go in as repaired copies;
- the project and Publishing Tools' temporary files go to `<out.pkg>.work` beside the package and are
  deleted afterwards (`-keep` keeps them). Publishing Tools also writes `<out.pkg>.naps_metric.json`.

`-level` is the Kraken compression level (Publishing Tools' default is 7), `-chunks` the PlayGo chunk
count (default 100), `-verify` runs `img_verify` with format and integrity checks afterwards (its
result is printed; ps5img still exits 0, since homebrew normally fails some content checks), and
`-force` replaces an existing package.

Limits: application packages only (no patches or add-ons). Icons must already be PNG: `icon0`, `pic0` and
`pic1` 8-bit RGB, `pic2` 8-bit RGBA (no DDS conversion). Publishing Tools accepts only ASCII file names
without `< > ; %` or `..`, and source paths under 260 characters; ps5img checks this first and lists the
offending files. Non-ASCII folder names on the way to the game folder are passed as short (8.3) paths.

Tested with the `prospero-pub-cmd.exe` 2.79 of the fpkg-builder toolchain on small dummy folders: the
packages pass `img_verify`'s integrity checks and read back byte-identical. A stock (unpatched) SDK tool has
not been tried. The project rules follow `create-gp5-from-folder.py` of
[tsuramatsu1/fpkg-builder](https://github.com/tsuramatsu1/fpkg-builder).

## How it was checked
- every writable format round-trips (create, add/replace, delete) through the DLL exports;
- MkPFS (`verify`, `unpack --deep`) accepts the exFAT, `.ffpfs` and `.ffpfsc` images; MkPFS-built images read back;
- UFS2Tool `fsck_ufs -f` passes on generated UFS2 images (single and multi cylinder group, double-indirect
  files); UFS2Tool `makefs` images (64K/64K and 32K/4K) read back;
- LibOrbisPkg-built PS4 fake PKGs extract byte-identical; a LibProsperoPKG debug PKG and a real 216 GB PS5
  fpkg open; its game files extract (param.json matches the package copy, eboot.bin is a valid SELF);
- `ps5img conv` from a dummy package to `.ffpfsc`, `.ffpfs`, `.ffpkg` and `.exfat` (and `.ffpfsc` to `.exfat`)
  gives exactly the package's files, metadata in `sce_sys`; on a 38 GB PS5 fpkg `-dry` lays `sce_sys` out
  as in a dumped game's `.ffpfsc`;
- `ps5img c pkg` packages of small dummy folders pass Publishing Tools' `img_verify` integrity checks and
  read back byte-identical; their contents match a package built by fpkg-builder's own script.

Not tested on a console. The plugin as a whole is GPL-3.0-or-later. The package reading core is
GPL-2.0-or-later, so it can also be built into GPL-2.0 projects:
- `src/common.*`, `src/crypto.*`, `src/source.h`, `src/fs.h`, `src/pfs.*`, `src/pkg.*`, `src/exfat.*`, `src/ufs2.*`,
  `src/image.*`, `src/filesource.*`
- `src/naps.*` and `src/kraken.*`, rewritten from the format notes; see [docs/kraken.md](docs/kraken.md) and
  [docs/naps-kraken.md](docs/naps-kraken.md)

Define `PS5PKG_NO_ENTRY_NAMES` in such builds to leave out `src/pkg_names.inc`. That metadata name table is
generated from LGPL-3 LibOrbisPkg. Reference implementations (MkPFS GPL-3, UFS2Tool BSD-2, LibOrbisPkg LGPL-3,
LibProsperoPKG GPL-3) were used as format documentation; `third_party/` holds 7-Zip interface headers (LGPL)
and miniz (MIT).

`ps5img c pkg` (`tools/pkgmake.*`) is GPL-3.0-or-later. Its project rules (which files to leave out, the
param.json and PlayGo handling, SELF repair, size classes) are adapted from `create-gp5-from-folder.py` of
[tsuramatsu1/fpkg-builder](https://github.com/tsuramatsu1/fpkg-builder), which states no licence.
