# ArcLink: the few steps that need Windows admin rights. Run elevated by the installer, the uninstaller and the dashboard.
#   -Firewall     let headsets on your Wi-Fi reach ArcLink
#   -Runtime      make ArcLink the PC's VR (OpenXR) runtime, remembering the old one
#   -Cable        install VB-CABLE (the virtual microphone games listen to), downloaded from vb-audio.com
#   -Remove       undo -Firewall and -Runtime
#   -RemoveCable  uninstall VB-CABLE, only if ArcLink installed it
param([string]$Dir, [string]$Log, [switch]$Firewall, [switch]$Runtime, [switch]$Cable, [switch]$Remove, [switch]$RemoveCable)
$ErrorActionPreference = 'Continue'
function Say($t) { if ($Log) { try { Add-Content -Path $Log -Value ("{0}  {1}" -f (Get-Date -Format 'HH:mm:ss'), $t) -Encoding utf8 } catch {} } }
$XR = 'HKLM:\SOFTWARE\Khronos\OpenXR\1'
$mine = Join-Path $Dir 'runtime\arclink_xr.json'
$prevFile = Join-Path $Dir 'runtime\previous_runtime.txt'
$keep = Join-Path $env:ProgramData 'ArcLink\vbcable'
function CableThere { Test-Path 'HKLM:\SYSTEM\CurrentControlSet\Services\VBAudioVACMME' }

if ($Firewall) {
  & netsh advfirewall firewall delete rule name=ArcLink | Out-Null
  & netsh advfirewall firewall add rule name=ArcLink dir=in action=allow program="$(Join-Path $Dir 'bin\node.exe')" profile=private,public | Out-Null
  Say "firewall: $(if ($LASTEXITCODE -eq 0) {'ok'} else {'FAILED'})"
}

if ($Runtime) {
  try {
    if (-not (Test-Path $XR)) { New-Item -Path $XR -Force | Out-Null }
    $old = (Get-ItemProperty -Path $XR -Name ActiveRuntime -ErrorAction SilentlyContinue).ActiveRuntime
    if ($old -and $old -notmatch 'arclink_xr\.json') { Set-Content -Path $prevFile -Value $old -Encoding ascii }
    Set-ItemProperty -Path $XR -Name ActiveRuntime -Value $mine
    Say 'runtime: ok'
  } catch { Say "runtime: FAILED $_" }
}

if ($Cable) {
  if (CableThere) { Say 'cable: already installed' }
  else {
    try {
      $ProgressPreference = 'SilentlyContinue'; [Net.ServicePointManager]::SecurityProtocol = 'Tls12'
      $tmp = Join-Path $env:TEMP ("arclink_cable_" + [guid]::NewGuid().ToString('N')); New-Item -ItemType Directory -Force $tmp | Out-Null
      Invoke-WebRequest -UseBasicParsing 'https://download.vb-audio.com/Download_CABLE/VBCABLE_Driver_Pack45.zip' -OutFile "$tmp\pack.zip" -ErrorAction Stop
      if (Test-Path $keep) { Remove-Item $keep -Recurse -Force }
      New-Item -ItemType Directory -Force $keep | Out-Null
      Expand-Archive "$tmp\pack.zip" $keep -Force; Remove-Item $tmp -Recurse -Force
      $exe = Join-Path $keep 'VBCABLE_Setup_x64.exe'
      $sig = Get-AuthenticodeSignature $exe
      # only run it if Windows confirms it is the untouched file signed by VB-Audio's author
      if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch 'BUREL VINCENT') { throw "signature check failed ($($sig.Status))" }
      Start-Process $exe -ArgumentList '-i','-h' -Wait
      for ($i = 0; $i -lt 20 -and -not (CableThere); $i++) { Start-Sleep 1 }
      if (CableThere) { New-Item -Path 'HKLM:\SOFTWARE\ArcLink' -Force | Out-Null; Set-ItemProperty 'HKLM:\SOFTWARE\ArcLink' CableByArcLink 1; Say 'cable: ok' }
      else { Say 'cable: FAILED (the driver did not install - it may have been declined)' }
    } catch { Say "cable: FAILED $_" }
  }
}

if ($Remove) {
  & netsh advfirewall firewall delete rule name=ArcLink | Out-Null
  try {
    $cur = (Get-ItemProperty -Path $XR -Name ActiveRuntime -ErrorAction SilentlyContinue).ActiveRuntime
    if ($cur -and $cur -ieq $mine) {
      $old = if (Test-Path $prevFile) { (Get-Content $prevFile -TotalCount 1).Trim() } else { '' }
      if ($old -and (Test-Path $old)) { Set-ItemProperty -Path $XR -Name ActiveRuntime -Value $old } else { Remove-ItemProperty -Path $XR -Name ActiveRuntime -ErrorAction SilentlyContinue }
    }
    Say 'remove: ok'
  } catch { Say "remove: FAILED $_" }
}

if ($RemoveCable) {
  $by = (Get-ItemProperty 'HKLM:\SOFTWARE\ArcLink' -ErrorAction SilentlyContinue).CableByArcLink
  $exe = Join-Path $keep 'VBCABLE_Setup_x64.exe'
  if ($by -and (Test-Path $exe)) { Start-Process $exe -ArgumentList '-u','-h' -Wait; Say 'cable removed' }
  Remove-Item 'HKLM:\SOFTWARE\ArcLink' -Recurse -Force -ErrorAction SilentlyContinue
  Remove-Item (Join-Path $env:ProgramData 'ArcLink') -Recurse -Force -ErrorAction SilentlyContinue
}
