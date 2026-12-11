# ArcLink installer. Started by ArcLink-Setup.exe after it unpacks itself; -Source is the unpacked folder.
# Switches (-Silent and the -No... ones) exist so the install can be tested without clicking.
param([string]$Source = (Split-Path $PSScriptRoot -Parent), [string]$Dir = (Join-Path $env:LOCALAPPDATA 'Programs\ArcLink'),
      [switch]$Silent, [switch]$NoAdmin, [switch]$NoCable, [switch]$NoAutostart, [switch]$NoDesktop, [switch]$NoLaunch, [switch]$NoRegister)
$ErrorActionPreference = 'Stop'
$Dir = $Dir.TrimEnd('\'); $Source = $Source.TrimEnd('\')
$ver = (Get-Content (Join-Path $Source 'version.txt') -TotalCount 1).Trim()
$cfg = Join-Path $env:LOCALAPPDATA 'ArcLink'; New-Item -ItemType Directory -Force $cfg | Out-Null
$log = Join-Path $cfg 'install.log'; Set-Content $log "ArcLink $ver install $(Get-Date)" -Encoding utf8
$UN = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\ArcLink'
$menu = Join-Path ([Environment]::GetFolderPath('Programs')) 'ArcLink'

function Shortcut($path, $target, $arguments, $desc) {
  $s = (New-Object -ComObject WScript.Shell).CreateShortcut($path)
  $s.TargetPath = $target; $s.Arguments = $arguments; $s.WorkingDirectory = $Dir; $s.Description = $desc
  $s.IconLocation = (Join-Path $Dir 'ArcLink.ico'); $s.Save()
}

function Install($o, $step) {
  & $step 5 'Closing ArcLink if it is open...'
  Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith($Dir + '\', 'OrdinalIgnoreCase') } |
    ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
  Start-Sleep -Milliseconds 600

  & $step 15 'Copying files...'
  New-Item -ItemType Directory -Force $Dir | Out-Null
  & robocopy $Source $Dir /E /R:2 /W:1 /NFL /NDL /NJH /NJS /NP /XF portable.txt | Out-Null
  if ($LASTEXITCODE -ge 8) { throw "Could not copy the files to $Dir" }

  & $step 55 'Adding shortcuts...'
  $ws = Join-Path $env:WINDIR 'System32\wscript.exe'; $ps = Join-Path $env:WINDIR 'System32\WindowsPowerShell\v1.0\powershell.exe'
  $vbs = '"' + (Join-Path $Dir 'ArcLink.vbs') + '"'
  $unArgs = '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "' + (Join-Path $Dir 'install\uninstall.ps1') + '"'
  if (-not $o.NoRegister) {
    New-Item -ItemType Directory -Force $menu | Out-Null
    Shortcut (Join-Path $menu 'ArcLink.lnk') $ws $vbs 'Play PC VR games on your headset'
    Shortcut (Join-Path $menu 'Uninstall ArcLink.lnk') $ps $unArgs 'Remove ArcLink from this PC'
    if ($o.Desktop) { Shortcut (Join-Path ([Environment]::GetFolderPath('Desktop')) 'ArcLink.lnk') $ws $vbs 'Play PC VR games on your headset' }
    # the entry in Windows Settings > Apps > Installed apps
    New-Item -Path $UN -Force | Out-Null
    $kb = [int]((Get-ChildItem $Dir -Recurse -File | Measure-Object Length -Sum).Sum / 1KB)
    Set-ItemProperty $UN DisplayName 'ArcLink'; Set-ItemProperty $UN DisplayVersion $ver; Set-ItemProperty $UN Publisher 'ArcLink'
    Set-ItemProperty $UN InstallLocation $Dir; Set-ItemProperty $UN DisplayIcon (Join-Path $Dir 'ArcLink.ico')
    Set-ItemProperty $UN UninstallString ('"' + $ps + '" ' + $unArgs)
    Set-ItemProperty $UN EstimatedSize $kb -Type DWord; Set-ItemProperty $UN NoModify 1 -Type DWord; Set-ItemProperty $UN NoRepair 1 -Type DWord
    if ($o.Autostart) { Set-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' ArcLink ('wscript.exe ' + $vbs) }
  }

  $notes = @()
  if ($o.Admin) {
    & $step 65 'Waiting for you to choose Yes on the Windows permission box...'
    $a = '-NoProfile -ExecutionPolicy Bypass -File "' + (Join-Path $Dir 'install\admin.ps1') + '" -Dir "' + $Dir + '" -Log "' + $log + '" -Firewall -Runtime'
    if ($o.Cable) { $a += ' -Cable' }
    try { Start-Process $ps -ArgumentList $a -Verb RunAs -Wait -WindowStyle Hidden }
    catch { $notes += 'Windows permission was not given, so VR games and the microphone are not set up yet. Open ArcLink and use the Setup checklist to finish.' }
    $l = Get-Content $log -Raw
    if ($l -match 'cable: FAILED') { $notes += 'The virtual microphone (VB-CABLE) did not install. You can retry from ArcLink, in the Headset microphone box.' }
    if ($l -match 'runtime: FAILED') { $notes += 'Could not make ArcLink the VR runtime. Use the Fix button in ArcLink.' }
  }
  & $step 100 'Done'
  return $notes
}

$opts = @{ Admin = -not $NoAdmin; Cable = -not $NoCable; Autostart = -not $NoAutostart; Desktop = -not $NoDesktop; NoRegister = [bool]$NoRegister }
function Launch { Start-Process (Join-Path $env:WINDIR 'System32\wscript.exe') -ArgumentList ('"' + (Join-Path $Dir 'ArcLink.vbs') + '"') -WorkingDirectory $Dir }

if ($Silent) {
  $n = Install $opts { param($p, $t) Write-Host "[$p] $t" }
  $n | ForEach-Object { Write-Host "NOTE: $_" }
  if (-not $NoLaunch) { Launch }
  exit 0
}

Add-Type -AssemblyName System.Windows.Forms, System.Drawing
[Windows.Forms.Application]::EnableVisualStyles()
$bg = [Drawing.Color]::FromArgb(18, 20, 30); $fg = [Drawing.Color]::FromArgb(236, 238, 246); $dim = [Drawing.Color]::FromArgb(150, 156, 178); $acc = [Drawing.Color]::FromArgb(110, 140, 255)
$f = New-Object Windows.Forms.Form
$f.Text = 'ArcLink Setup'; $f.ClientSize = '540,440'; $f.StartPosition = 'CenterScreen'; $f.FormBorderStyle = 'FixedDialog'; $f.MaximizeBox = $false
$f.BackColor = $bg; $f.ForeColor = $fg; $f.Font = New-Object Drawing.Font('Segoe UI', 10)
try { $f.Icon = New-Object Drawing.Icon (Join-Path $Source 'ArcLink.ico') } catch {}
function Lbl($t, $x, $y, $w, $h, $size, $color, $bold) {
  $l = New-Object Windows.Forms.Label; $l.Text = $t; $l.Location = "$x,$y"; $l.Size = "$w,$h"; $l.ForeColor = $color
  $l.Font = New-Object Drawing.Font('Segoe UI', $size, $(if ($bold) { [Drawing.FontStyle]::Bold } else { [Drawing.FontStyle]::Regular })); $f.Controls.Add($l); $l
}
function Chk($t, $y) { $c = New-Object Windows.Forms.CheckBox; $c.Text = $t; $c.Location = "30,$y"; $c.Size = '480,26'; $c.Checked = $true; $c.FlatStyle = 'Standard'; $f.Controls.Add($c); $c }
$null = Lbl "Install ArcLink $ver" 28 22 480 40 20 $fg $true
$null = Lbl 'Play your PC VR games on a Quest, phone or another PC over Wi-Fi. No SteamVR needed.' 30 68 480 44 10 $dim $false
$cCable = Chk 'Let games hear my headset microphone' 124
$null = Lbl 'Installs VB-CABLE, a free virtual microphone, straight from vb-audio.com.' 48 150 470 22 8.5 $dim $false
$cAuto = Chk 'Start ArcLink when Windows starts' 182
$cDesk = Chk 'Put a shortcut on the desktop' 214
$cRun = Chk 'Open ArcLink when this finishes' 246
$status = Lbl 'Windows will ask for permission once. Choose Yes.' 30 296 480 44 9.5 $dim $false
$bar = New-Object Windows.Forms.ProgressBar; $bar.Location = '30,344'; $bar.Size = '480,10'; $bar.Visible = $false; $f.Controls.Add($bar)
$go = New-Object Windows.Forms.Button; $go.Text = 'Install'; $go.Location = '370,378'; $go.Size = '140,40'; $go.FlatStyle = 'Flat'
$go.BackColor = $acc; $go.ForeColor = [Drawing.Color]::White; $go.FlatAppearance.BorderSize = 0; $go.Font = New-Object Drawing.Font('Segoe UI', 11, [Drawing.FontStyle]::Bold); $f.Controls.Add($go)
$where = Lbl "Goes in $Dir" 30 388 330 22 8 $dim $false
$f.AcceptButton = $go
$script:done = $false
$go.Add_Click({
  if ($script:done) { $f.Close(); return }
  $go.Enabled = $false; $cCable.Enabled = $cAuto.Enabled = $cDesk.Enabled = $cRun.Enabled = $false; $bar.Visible = $true
  $opts.Cable = $cCable.Checked; $opts.Autostart = $cAuto.Checked; $opts.Desktop = $cDesk.Checked
  try {
    $n = Install $opts { param($p, $t) $bar.Value = $p; $status.Text = $t; [Windows.Forms.Application]::DoEvents() }
    if ($n) { $status.ForeColor = [Drawing.Color]::FromArgb(255, 200, 110); $status.Text = ($n -join ' ') } else { $status.ForeColor = [Drawing.Color]::FromArgb(120, 230, 150); $status.Text = 'ArcLink is installed. Find it in the Start menu.' }
    $script:ok = $true
  } catch { $status.ForeColor = [Drawing.Color]::FromArgb(255, 120, 120); $status.Text = "Install failed: $($_.Exception.Message)"; $script:ok = $false }
  $script:done = $true; $go.Text = 'Finish'; $go.Enabled = $true
})
[void]$f.ShowDialog()
if ($script:ok -and $cRun.Checked) { Launch }
