# Test tooling: ask ArcLink XR for a snapshot of what the game is drawing and save it as PNG.
param([string]$Out = "$env:TEMP\arclink_snap.png")
Remove-Item "$env:TEMP\arclink_mirror.bmp" -ErrorAction SilentlyContinue
New-Item "$env:TEMP\arclink_snap.req" -Force | Out-Null
$t = 0; while ($t -lt 50 -and -not (Test-Path "$env:TEMP\arclink_mirror.bmp")) { Start-Sleep -Milliseconds 200; $t++ }
Start-Sleep -Milliseconds 300
Add-Type -AssemblyName System.Drawing
$i = [System.Drawing.Image]::FromFile("$env:TEMP\arclink_mirror.bmp"); $i.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png); $i.Dispose()
"saved $Out"
