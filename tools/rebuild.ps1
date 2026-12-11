# Test tooling: stop everything that locks the runtime files (the ArcLink server restarts the desktop streamer a few
# seconds after a game closes), then rebuild; retries until the build can write its files.
Get-Process test_app,'Beat Saber' -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep 6
for ($try = 0; $try -lt 4; $try++) {
  Get-Process arclink_desktop -ErrorAction SilentlyContinue | Stop-Process -Force
  $out = cmd /c "`"$PSScriptRoot\..\runtime\build.bat`"" 2>&1 | Select-String -Pattern "error|BUILD OK" | Select-Object -First 4
  $out
  if ($out -match 'BUILD OK') { break }
  Start-Sleep 2
}
