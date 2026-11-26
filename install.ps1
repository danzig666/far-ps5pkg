<#
.SYNOPSIS
  Installs ps5pkg.format into Far Manager's ArcLite (and optionally 7-Zip) and adds the
  PS5 image extensions to ArcLite's "include masks" so Enter opens them.

.PARAMETER FarDir
  Far Manager folder. Default: the running Far, %FARHOME%, or Program Files\Far Manager.
.PARAMETER SevenZip
  Also copy the plugin to "<7-Zip>\Formats" (needs an elevated PowerShell).
.PARAMETER SkipMasks
  Only copy the DLL; leave ArcLite's masks alone.
#>
param(
  [string]$FarDir = "",
  [switch]$SevenZip,
  [switch]$SkipMasks
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
# release zip: ps5pkg.format next to this script; source tree: build\ps5pkg.format
$dll = Join-Path $here "ps5pkg.format"
if (-not (Test-Path $dll)) { $dll = Join-Path $here "build\ps5pkg.format" }
if (-not (Test-Path $dll)) { throw "ps5pkg.format not found - run build.cmd first" }
$outDir = Split-Path -Parent $dll

if (-not $FarDir) {
  $cands = @()
  $cands += Get-Process Far -ErrorAction SilentlyContinue | ForEach-Object { try { Split-Path -Parent $_.Path } catch {} }
  if ($env:FARHOME) { $cands += $env:FARHOME }
  $cands += "$env:ProgramFiles\Far Manager", "${env:ProgramFiles(x86)}\Far Manager"
  $FarDir = $cands | Where-Object { $_ -and (Test-Path (Join-Path $_ "Plugins\ArcLite")) } | Select-Object -First 1
  if (-not $FarDir) { throw "Far Manager not found - pass -FarDir <folder containing Far.exe>" }
}
Write-Host "Far Manager: $FarDir"

$farExe = Join-Path $FarDir "Far.exe"
$running = Get-Process Far -ErrorAction SilentlyContinue | Where-Object {
  try { $_.Path -eq $farExe } catch { $true }
}

# 1. copy the format plugin next to ArcLite's 7z.dll
$fmtDir = Join-Path $FarDir "Plugins\ArcLite\Formats"
New-Item -ItemType Directory -Force $fmtDir | Out-Null
$installed = Join-Path $fmtDir "ps5pkg.format"
if ((Test-Path $installed) -and (Get-FileHash $installed).Hash -eq (Get-FileHash $dll).Hash) {
  Write-Host "ps5pkg.format is already up to date in $fmtDir"
} else {
  try {
    Copy-Item $dll $fmtDir -Force
    Write-Host "copied ps5pkg.format -> $fmtDir"
  } catch {
    throw "cannot replace $installed (Far is using it - close Far first)"
  }
}

if ($SevenZip) {
  $sz = (Get-ItemProperty "HKLM:\SOFTWARE\7-Zip" -ErrorAction SilentlyContinue).Path
  if (-not $sz) { $sz = "C:\Program Files\7-Zip" }
  $szFmt = Join-Path $sz "Formats"
  New-Item -ItemType Directory -Force $szFmt | Out-Null
  Copy-Item $dll $szFmt -Force
  Write-Host "copied ps5pkg.format -> $szFmt"
}

# 2. include masks (ArcLite only auto-opens files on Enter that match them; Ctrl+PgDn always works)
if (-not $SkipMasks) {
  $default = "*.zip,*.rar,*.[7bgxl]z,*.[bg]zip,*.tar,*.t[agbxl]z,*.z,*.ar[cj],*.r[0-9][0-9],*.a[0-9][0-9],*.bz2,*.cab,*.jar,*.lha,*.lzh,*.ha,*.ac[bei],*.pa[ck],*.rk,*.cpio,*.rpm,*.zoo,*.hqx,*.sit,*.ice,*.uc2,*.ain,*.imp,*.777,*.ufa,*.boa,*.bs[2a],*.sea,*.[ah]pk,*.ddi,*.x2,*.rkv,*.[lw]sz,*.h[ay]p,*.lim,*.sqz,*.chz,*.aa[br],*.zst"
  $ours = "*.ffpkg,*.exfat,*.ffpfsc,*.ffpfs,*.pkg"
  $cfg = Join-Path $outDir "arclite-ps5-masks.farconfig"
  # keep a user-modified mask list if there is one
  $current = $null
  try {
    $db0 = @((Join-Path $FarDir "Profile\PluginsData\65642111-AA69-4B84-B4B8-9249579EC4FA.db"), (Join-Path $env:APPDATA "Far Manager\Profile\PluginsData\65642111-AA69-4B84-B4B8-9249579EC4FA.db")) | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($db0) { $db = $db0
      $py = Get-Command python -ErrorAction SilentlyContinue
      if ($py) {
        $current = & python -I -c "import sqlite3,sys;c=sqlite3.connect('file:'+sys.argv[1]+'?mode=ro',uri=True);r=c.execute(""select value from table_values where name='include_masks'"").fetchone();print(r[0] if r else '')" $db
      }
    }
  } catch {}
  $masks = if ($current) { $current } else { $default }
  foreach ($m in $ours.Split(",")) { if (($masks.Split(",")) -notcontains $m) { $masks += ",$m" } }
  @"
<?xml version="1.0" encoding="UTF-8"?>
<farconfig version="3.0.6699">
  <pluginsconfig>
    <plugin guid="65642111-AA69-4B84-B4B8-9249579EC4FA">
      <hierarchicalconfig>
        <key name="65642111-AA69-4B84-B4B8-9249579EC4FA" description="ArcLite">
          <value name="use_include_masks" type="qword" value="0000000000000001" />
          <value name="include_masks" type="text" value="$masks" />
        </key>
      </hierarchicalconfig>
    </plugin>
  </pluginsconfig>
</farconfig>
"@ | Set-Content -Encoding utf8 $cfg
  # Write the two values straight into ArcLite's settings database (what "Far.exe -import $cfg" does;
  # that needs elevation when Far is set to run as administrator). ArcLite reads them when Far starts.
  $dbName = "PluginsData\65642111-AA69-4B84-B4B8-9249579EC4FA.db"
  $db = @((Join-Path $FarDir "Profile\$dbName"), (Join-Path $env:APPDATA "Far Manager\Profile\$dbName")) |
    Where-Object { Test-Path $_ } | Select-Object -First 1
  $py = Get-Command python -ErrorAction SilentlyContinue
  if ($db -and $py) {
    Copy-Item $db "$db.bak-ps5pkg" -Force
    $script = "import sqlite3,sys`nc=sqlite3.connect(sys.argv[1])`nc.execute(""insert or replace into table_values(key_id,name,value) values(1,'use_include_masks',1)"")`nc.execute(""insert or replace into table_values(key_id,name,value) values(1,'include_masks',?)"",(sys.argv[2],))`nc.commit()"
    & python -I -c $script $db $masks
    Write-Host "ArcLite include masks updated ($ours); backup: $db.bak-ps5pkg"
  } else {
    Write-Host "Import $cfg with:  & '$farExe' -import '$cfg'   (or add $ours to ArcLite's include masks)"
  }
}
Write-Host "Restart Far to load the new format."
