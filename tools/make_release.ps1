# Builds the two things you can hand to friends, into dist\ :
#   ArcLink-Setup.exe      installer (also in Windows' installed apps list, with an uninstaller)
#   ArcLink-Portable.zip   unzip-and-run copy
# Usage: powershell -ExecutionPolicy Bypass -File tools\make_release.ps1 [-Version 1.0]
param([string]$Version = (Get-Content (Join-Path (Split-Path $PSScriptRoot -Parent) 'install\version.txt') -TotalCount 1).Trim())
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$dist = Join-Path $root 'dist'; $stage = Join-Path $dist 'stage\ArcLink'
$zig = Join-Path $env:LOCALAPPDATA 'ArcLinkTools\zig-x86_64-windows-0.14.1\zig.exe'
if (Test-Path (Join-Path $dist 'stage')) { Remove-Item (Join-Path $dist 'stage') -Recurse -Force }
New-Item -ItemType Directory -Force $stage | Out-Null

# --- icon (drawn here so there is no binary to keep in the source) ---
$ico = Join-Path $root 'ArcLink.ico'
if (-not (Test-Path $ico)) {
  Add-Type -AssemblyName System.Drawing
  $pngs = foreach ($n in 256, 64, 48, 32, 16) {
    $b = New-Object Drawing.Bitmap $n, $n; $g = [Drawing.Graphics]::FromImage($b); $g.SmoothingMode = 'AntiAlias'; $g.Clear([Drawing.Color]::Transparent)
    $r = [float]($n * 0.22); $d = $r * 2; $p = New-Object Drawing.Drawing2D.GraphicsPath
    $p.AddArc(0, 0, $d, $d, 180, 90); $p.AddArc($n - $d - 1, 0, $d, $d, 270, 90); $p.AddArc($n - $d - 1, $n - $d - 1, $d, $d, 0, 90); $p.AddArc(0, $n - $d - 1, $d, $d, 90, 90); $p.CloseFigure()
    $br = New-Object Drawing.Drawing2D.LinearGradientBrush ([Drawing.Point]::new(0, 0)), ([Drawing.Point]::new($n, $n)), ([Drawing.Color]::FromArgb(96, 120, 255)), ([Drawing.Color]::FromArgb(170, 80, 240))
    $g.FillPath($br, $p)
    # an arc (the "link") over a dot (the headset)
    $pen = New-Object Drawing.Pen ([Drawing.Color]::White), ([float]($n * 0.095)); $pen.StartCap = 'Round'; $pen.EndCap = 'Round'
    $g.DrawArc($pen, [float]($n * 0.24), [float]($n * 0.27), [float]($n * 0.52), [float]($n * 0.52), 200, 140)
    $g.FillEllipse([Drawing.Brushes]::White, [float]($n * 0.41), [float]($n * 0.56), [float]($n * 0.18), [float]($n * 0.18))
    $g.Dispose(); $ms = New-Object IO.MemoryStream; $b.Save($ms, [Drawing.Imaging.ImageFormat]::Png); $b.Dispose(); , @($n, $ms.ToArray())
  }
  $o = New-Object IO.MemoryStream; $w = New-Object IO.BinaryWriter $o
  $w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$pngs.Count); $off = 6 + 16 * $pngs.Count
  foreach ($e in $pngs) { $n = $e[0]; $w.Write([byte]($n % 256)); $w.Write([byte]($n % 256)); $w.Write([byte]0); $w.Write([byte]0); $w.Write([uint16]1); $w.Write([uint16]32); $w.Write([uint32]$e[1].Length); $w.Write([uint32]$off); $off += $e[1].Length }
  foreach ($e in $pngs) { $w.Write($e[1]) }
  [IO.File]::WriteAllBytes($ico, $o.ToArray())
}

# --- the files ArcLink needs to run, and nothing personal (no cert.json: each PC makes its own) ---
Copy-Item (Join-Path $root 'server.js'), (Join-Path $root 'character.js'), (Join-Path $root 'mods.js'), (Join-Path $root 'mods-catalog.sample.json'), (Join-Path $root 'ArcLink.vbs'), (Join-Path $root 'package.json'), $ico, (Join-Path $root 'install\README.txt'), (Join-Path $root 'install\licenses.txt') $stage
Set-Content (Join-Path $stage 'version.txt') $Version -Encoding ascii
Copy-Item (Join-Path $root 'public') $stage -Recurse
Remove-Item (Join-Path $stage 'public\downloads') -Recurse -Force -ErrorAction SilentlyContinue   # the website's own copies of these packages
New-Item -ItemType Directory -Force "$stage\install", "$stage\bin", "$stage\runtime", "$stage\node_modules" | Out-Null
Copy-Item (Join-Path $root 'install\*.ps1') "$stage\install"
Copy-Item (Get-Command node).Source "$stage\bin\node.exe"
foreach ($m in 'ws', 'selfsigned', 'node-forge') { Copy-Item (Join-Path $root "node_modules\$m") "$stage\node_modules" -Recurse }
foreach ($f in 'arclink_xr.dll', 'arclink_xr.json', 'arclink_desktop.exe', 'arclink_mic.exe', 'Use ArcLink as OpenXR runtime.bat', 'Enable SteamVR-only games (OpenComposite).bat') { Copy-Item (Join-Path $root "runtime\$f") "$stage\runtime" }
Copy-Item (Join-Path $root 'runtime\OpenComposite') "$stage\runtime" -Recurse

$tar = Join-Path $env:WINDIR 'System32\tar.exe'
# --- installer: stub exe + zip + [u64 zip size]["ARCLINK1"] ---
$payload = Join-Path $dist 'payload.zip'; Remove-Item $payload -ErrorAction SilentlyContinue
& $tar -a -cf $payload -C $stage .
if ($LASTEXITCODE) { throw 'zip failed' }
# built in a temp folder with a plain name: the resource compiler refuses paths with spaces or brackets
$bt = Join-Path $env:TEMP 'arclink_stub_build'; New-Item -ItemType Directory -Force $bt | Out-Null
Copy-Item $ico, (Join-Path $root 'install\setup_stub.cpp') $bt -Force
$rc = Join-Path $bt 'setup.rc'; Set-Content $rc '1 ICON "ArcLink.ico"' -Encoding ascii
$stub = Join-Path $dist 'stub.exe'
Push-Location $bt
& $zig c++ -target x86_64-windows-gnu -O2 -std=c++17 -static -municode '-Wl,--subsystem,windows' setup_stub.cpp setup.rc -o stub.exe -luser32 -lgdi32
$bad = $LASTEXITCODE; Pop-Location
if ($bad) { throw 'stub build failed' }
Copy-Item (Join-Path $bt 'stub.exe') $stub -Force; Remove-Item $bt -Recurse -Force
$setup = Join-Path $dist 'ArcLink-Setup.exe'
$out = [IO.File]::Create($setup)
foreach ($p in $stub, $payload) { $in = [IO.File]::OpenRead($p); $in.CopyTo($out); $in.Dispose() }
$out.Write([BitConverter]::GetBytes([uint64](Get-Item $payload).Length), 0, 8); $out.Write([Text.Encoding]::ASCII.GetBytes('ARCLINK1'), 0, 8); $out.Dispose()

# --- portable: the same folder plus a marker and a double-click starter ---
Set-Content "$stage\portable.txt" 'Portable copy of ArcLink. Delete this folder to remove it.' -Encoding ascii
Set-Content "$stage\Start ArcLink.bat" "@echo off`r`nstart `"`" wscript.exe `"%~dp0ArcLink.vbs`"" -Encoding ascii
$zip = Join-Path $dist 'ArcLink-Portable.zip'; Remove-Item $zip -ErrorAction SilentlyContinue
& $tar -a -cf $zip -C (Join-Path $dist 'stage') ArcLink
if ($LASTEXITCODE) { throw 'zip failed' }
Copy-Item (Join-Path $root 'install\README.txt') (Join-Path $dist 'README.txt') -Force
Remove-Item $payload, $stub, $rc, (Join-Path $dist 'stub.pdb') -ErrorAction SilentlyContinue
Remove-Item (Join-Path $dist 'stage') -Recurse -Force
# --- put the newest builds on ArcLink's web page (https://<this PC>:8443), which shows download buttons ---
$web = Join-Path $root 'public\downloads'; New-Item -ItemType Directory -Force $web | Out-Null
Copy-Item (Join-Path $dist 'ArcLink-Setup.exe'), (Join-Path $dist 'ArcLink-Portable.zip'), (Join-Path $dist 'README.txt') $web -Force
$apkVer = ([regex]'versionName="([^"]+)"').Match((Get-Content (Join-Path $root 'android\quest\AndroidManifest.xml') -Raw)).Groups[1].Value
@{ app = $Version; apk = $apkVer; built = (Get-Date).ToString('o') } | ConvertTo-Json | Set-Content (Join-Path $web 'info.json') -Encoding ascii
"Website updated: ArcLink $Version, Quest app $apkVer"
Get-ChildItem $dist | ForEach-Object { '{0,8:N1} MB  {1}' -f ($_.Length / 1MB), $_.Name }
