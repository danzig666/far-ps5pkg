# Far Manager 3 / ArcLite integration

Facts about Far 3.0.6699 x64 and its bundled ArcLite, from ArcLite's source (`plugins/arclite`: `archive.cpp`,
`open.cpp`, `plugin.cpp`, `options.cpp`, `update.cpp`) and from testing.

## Why a 7-Zip format DLL instead of a Far plugin

ArcLite already implements browsing, extract, add, delete, mkdir, the create-archive dialog and progress, for
any 7-Zip format. A format DLL gets all of that by implementing `IInArchive` (+ `IOutArchive`), and the same DLL
works in 7-Zip File Manager. A standalone Far panel plugin would have had to reimplement all of it.

MultiArc, the old Far 1/2 archive plugin, is not shipped with Far 3.0.6699.

## How ArcLite finds formats

1. It loads every `*.dll` in ArcLite's own folder that exports `CreateObject` and either
   `GetNumberOfFormats` + `GetHandlerProperty2` or the old `GetHandlerProperty`.
2. If none load, it uses `7z.dll` from `HKCU/HKLM\Software\7-Zip\Path`, then from the search path. Far 3.0.6699
   x64 **ships its own** `Plugins\ArcLite\7z.dll` (7-Zip 26.01).
3. From the folder of the 7z.dll in use it loads `Formats\*.format` and `Codecs\*.codec`.
   **External formats must be named `*.format`.** Far also tries `*.dll` files as Far plugins, so the different
   extension keeps it from treating ours as one.
4. **Handler properties** read for each format:
   - `kClassID` (required; formats without one are skipped) and `kName`;
   - `kUpdate`, which enables add/delete/mkdir;
   - `kExtension` and `kAddExtension`;
   - `kFlags`;
   - `kSignature`, or `kMultiSignature` (length-prefixed signatures);
   - `kSignatureOffset`, and optionally `GetIsArc`.
5. If two formats share a ClassID, the DLL with the higher file version wins. Use your own GUIDs. This plugin
   uses `{5D2A6C10-4E31-4B7A-9C58-7F0E3B5A11xx}`, where `xx` is the format index.
6. Formats are loaded once per Far session, so **restart Far after installing**, and a loaded `.format` file is
   locked.

## Detection

`Archive::detect` searches the first `max_check_size` bytes (1 MiB by default; Far's
`arclite-extra.farconfig` raises it to 8 MiB) for every format's signatures.
- A match at position *p* means an archive starting at `p − SignatureOffset`.
- Formats whose extension matches the file name are tried next.
- **Every other format is tried after that**, unless it sets `kByExtOnlyOpen`. So `Open()` must reject
  foreign files quickly and cheaply (return `S_FALSE`).

The signatures this plugin uses:
- UFS2: `19 01 54 19` at 0x1055C.
- exFAT: `EXFAT   ` at 3.
- PFS: the u64 magic at 8, shared by `.ffpfsc` and `.ffpfs`. The `.ffpfs` handler rejects images that are
  single-image containers, so the `.ffpfsc` handler wins those.
- PKG: multi-signature `\x7FCNT` / `\x7FFIH`.

## Include masks (Enter vs Ctrl+PgDn)

- **Enter** only hands a file to ArcLite if it matches the **include masks**:
  `use_include_masks = true` by default, with a fixed list (`*.zip,*.rar,…,*.[ah]pk,…,*.zst`) that does not
  contain any of these extensions.
- **Ctrl+PgDn** ignores the masks by default.
- The settings live in `<profile>\PluginsData\65642111-AA69-4B84-B4B8-9249579EC4FA.db` (SQLite):
  - table `table_values(key_id, name, value)`;
  - ArcLite's key is `key_id = 1`;
  - values that were never changed are absent, meaning the default.
  - `include_masks` is stored as TEXT and `use_include_masks` as an integer.
- `Far.exe -import file.farconfig` imports plugin settings, **but needs the same elevation as Far itself**: on
  a Far that is set to run as administrator, an unelevated `-import` fails with "requires elevation".
  `install.ps1` therefore writes the two rows into the database directly, after backing it up.
- ArcLite reads its options when it loads, so a restart is needed.
- On an elevated Far, an unelevated process cannot read its executable path, even through WMI. That is why
  `install.ps1` asks for `-FarDir` in that case.

## Update path

- Add, delete and mkdir are refused unless the format reports `kUpdate` and the archive is not nested.
- To update an existing archive, ArcLite asks the **already opened `IInArchive` object** for `IOutArchive` and
  calls `UpdateItems`, so both interfaces must be on the same object. A new archive comes from
  `CreateObject(clsid, IID_IOutArchive)`.
- ArcLite passes an `IOutStream` (seekable) to `UpdateItems` and writes to a temporary file that replaces the
  archive.
- In `UpdateItems`, `GetUpdateItemInfo` says per item whether data and properties are new. Old items are read
  back through the handler's own volume. Delete = the item is not passed. `kpidIsAnti` items are skipped.
- `ISetProperties` receives the options typed in ArcLite's create/update dialog. This plugin accepts `label`,
  `free`, `inner`, `x`, `mt`, `store` and `bs`.
- The 7-Zip update model rewrites the whole image on every change. That fits these formats, whose layout is
  computed up front.

## Interface notes (7-Zip 26.01 headers)

- Interface IDs are `{23170F69-40C1-278A-0000-000600xx0000}`, for example `IInArchive` 0x60 and `IOutArchive`
  0xA0.
- `Extract(indices, -1, …)` means "all items".
- `IInArchiveGetStream::GetStream` lets 7-Zip and ArcLite open nested archives without extracting them.
- **Building:** only the 7-Zip *headers* are needed: `CPP/Common`, `CPP/7zip/*.h`, `CPP/7zip/Archive/IArchive.h`
  and `C/*.h`. Do not define `WIN32_LEAN_AND_MEAN`, because `MyWindows.h` needs the OLE declarations
  (`LPUNKNOWN`, `BSTR`).
