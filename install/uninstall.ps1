# ArcLink uninstaller. Removes everything the installer added. Runs itself from a temporary copy so it can delete its own folder.
param([string]$Dir, [switch]$Stage2, [switch]$Silent, [switch]$NoAdmin, [switch]$KeepSettings)
$ErrorActionPreference = 'Continue'
$ps = Join-Path $env:WINDIR 'System32\WindowsPowerShell\v1.0\powershell.exe'
if (-not $Stage2) {
  $Dir = (Split-Path $PSScriptRoot -Parent).TrimEnd('\')
  $tmp = Join-Path $env:TEMP 'ArcLinkUninstall'; New-Item -ItemType Directory -Force $tmp | Out-Null
  Copy-Item (Join-Path $PSScriptRoot 'uninstall.ps1'), (Join-Path $PSScriptRoot 'admin.ps1') $tmp -Force
  $a = '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "' + (Join-Path $tmp 'uninstall.ps1') + '" -Stage2 -Dir "' + $Dir + '"'
  if ($Silent) { $a += ' -Silent' }; if ($NoAdmin) { $a += ' -NoAdmin' }; if ($KeepSettings) { $a += ' -KeepSettings' }
  Start-Process $ps -ArgumentList $a -WorkingDirectory $env:TEMP -Wait:$Silent
  exit 0
}

Add-Type -AssemblyName System.Windows.Forms
$Dir = $Dir.TrimEnd('\')
# never delete a folder that is not an ArcLink install
if (-not $Dir -or -not (Test-Path (Join-Path $Dir 'server.js')) -or -not (Test-Path (Join-Path $Dir 'install\uninstall.ps1'))) {
  if (-not $Silent) { [void][Windows.Forms.MessageBox]::Show("ArcLink was not found in`n$Dir", 'ArcLink') }; exit 1
}
$cable = $false
if (-not $Silent) {
  if ([Windows.Forms.MessageBox]::Show("Remove ArcLink from this PC?`n`nYour games are not touched.", 'Uninstall ArcLink', 'YesNo', 'Question') -ne 'Yes') { exit 0 }
  $by = (Get-ItemProperty 'HKLM:\SOFTWARE\ArcLink' -ErrorAction SilentlyContinue).CableByArcLink
  if ($by) { $cable = [Windows.Forms.MessageBox]::Show("ArcLink also installed VB-CABLE, the virtual microphone.`n`nRemove that too? Choose No if other apps use it.", 'Uninstall ArcLink', 'YesNo', 'Question') -eq 'Yes' }
}

Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith($Dir + '\', 'OrdinalIgnoreCase') } |
  ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
Start-Sleep 1

if (-not $NoAdmin) {
  $a = '-NoProfile -ExecutionPolicy Bypass -File "' + (Join-Path $PSScriptRoot 'admin.ps1') + '" -Dir "' + $Dir + '" -Remove'
  if ($cable) { $a += ' -RemoveCable' }
  try { Start-Process $ps -ArgumentList $a -Verb RunAs -Wait -WindowStyle Hidden } catch {}
}

$run = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$cur = (Get-ItemProperty $run -ErrorAction SilentlyContinue).ArcLink
if ($cur -and $cur.ToLower().Contains($Dir.ToLower())) { Remove-ItemProperty $run ArcLink -ErrorAction SilentlyContinue }
Remove-Item (Join-Path ([Environment]::GetFolderPath('Programs')) 'ArcLink') -Recurse -Force -ErrorAction SilentlyContinue
$desk = Join-Path ([Environment]::GetFolderPath('Desktop')) 'ArcLink.lnk'
if (Test-Path $desk) { $t = (New-Object -ComObject WScript.Shell).CreateShortcut($desk); if ($t.Arguments.ToLower().Contains($Dir.ToLower())) { Remove-Item $desk -Force } }
Remove-Item 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\ArcLink' -Recurse -Force -ErrorAction SilentlyContinue
Remove-Item $Dir -Recurse -Force -ErrorAction SilentlyContinue
if (-not $KeepSettings) { Remove-Item (Join-Path $env:LOCALAPPDATA 'ArcLink') -Recurse -Force -ErrorAction SilentlyContinue }

if (-not $Silent) {
  $left = Test-Path $Dir
  [void][Windows.Forms.MessageBox]::Show($(if ($left) { "ArcLink was removed, but some files are still in use. Delete this folder after a restart:`n$Dir" } else { 'ArcLink has been removed.' }), 'Uninstall ArcLink')
}
