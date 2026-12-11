# Test tooling: point the fake right controller (yaw/pitch in degrees), optionally click, then snapshot.
# Beat Saber ignores controllers that haven't moved, so we sweep into the target like a real hand would.
param([double]$Yaw = 0, [double]$Pitch = 0, [switch]$Click, [string]$Out = "$env:TEMP\arclink_snap.png", [int]$Wait = 1, [double]$HeadYaw = 0)
$cfg = Join-Path $PSScriptRoot 'fake_headset.json'
function pose([double]$y, [double]$p, [int]$trig) {
  ('{"head":{"yaw":' + $HeadYaw + '},"left":{"x":-0.25,"y":1.1,"z":-0.3,"pitch":-60},"right":{"x":0.15,"y":1.4,"z":-0.2,"yaw":' + $y + ',"pitch":' + $p + ',"trigger":' + $trig + '}}') | Set-Content $cfg -Encoding ascii
}
foreach ($k in 4, 2, 1) { pose ($Yaw + $k) ($Pitch - $k) 0; Start-Sleep -Milliseconds 150 }
pose $Yaw $Pitch 0; Start-Sleep -Milliseconds 500
if ($Click) { pose $Yaw $Pitch 1; Start-Sleep -Milliseconds 300; pose $Yaw $Pitch 0 }
Start-Sleep $Wait
& (Join-Path $PSScriptRoot 'snap.ps1') -Out $Out


