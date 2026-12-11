# Test tooling: ask ArcLink XR for a fresh full-size snapshot of the encoder input every ~0.8 s until killed.
while ($true) { New-Item "$env:TEMP\arclink_snap.req" -Force | Out-Null; Start-Sleep -Milliseconds 800 }
