# SplannesAI launcher (Windows). Starts the local server, opens the window, and stops the server
# when the window is closed and the app has been idle for a while.
#   powershell -ExecutionPolicy Bypass -File SplannesAI.ps1
$ErrorActionPreference = "Stop"
# Where are we? Installed: SplannesAI.exe sits next to bantu.exe. Development: this script is in gui\.
$exeDir = Split-Path -Parent ([System.Diagnostics.Process]::GetCurrentProcess().MainModule.FileName)
if (Test-Path (Join-Path $exeDir "bantu.exe")) { $root = $exeDir }
else {
  $here = Split-Path -Parent $MyInvocation.MyCommand.Path
  if (Test-Path (Join-Path $here "bantu.exe")) { $root = $here } else { $root = Split-Path -Parent $here }
}
Set-Location $root
$port = 17878
$env:SPLANNES_PORT = "$port"
$env:BANTU_BIND_HOST = "127.0.0.1"          # local only: nothing else on the network can reach it
if (-not (Test-Path "data")) { New-Item -ItemType Directory -Path "data" | Out-Null }
if (Test-Path "data\token.txt") { Remove-Item "data\token.txt" -Force }

$server = Start-Process -FilePath (Join-Path $root "bantu.exe") -ArgumentList "run","gui\server.b","--quiet" `
          -WorkingDirectory $root -WindowStyle Hidden -PassThru
$deadline = (Get-Date).AddSeconds(60)
while (-not (Test-Path "data\token.txt")) {
  if ($server.HasExited -or (Get-Date) -gt $deadline) {
    Add-Type -AssemblyName System.Windows.Forms
    [System.Windows.Forms.MessageBox]::Show("SplannesAI could not start its engine.`n`nTry running Qwen-Chat.bat for details.","SplannesAI") | Out-Null
    exit 1
  }
  Start-Sleep -Milliseconds 250
}
$token = (Get-Content "data\token.txt" -Raw).Trim()
$url = "http://127.0.0.1:$port/#t=$token"

# App-style window: Microsoft Edge (built into Windows 10), else Chrome, else the default browser.
$candidates = @(
  "${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe",
  "$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe",
  "$env:ProgramFiles\Google\Chrome\Application\chrome.exe",
  "$env:LOCALAPPDATA\Google\Chrome\Application\chrome.exe")
$exe = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
$profile = Join-Path $root "data\window-profile"
if ($exe) {
  Start-Process -FilePath $exe -ArgumentList "--app=$url","--user-data-dir=`"$profile`"","--window-size=1180,780","--no-first-run" | Out-Null
} else {
  Start-Process $url | Out-Null
}

# When the window has gone (the page reports it, or it stops pinging) and nothing is generating, stop the engine.
$quietSince = $null
while (-not $server.HasExited) {
  Start-Sleep -Seconds 3
  try {
    $idle = Invoke-RestMethod -Uri "http://127.0.0.1:$port/api/idle" -Headers @{ "X-Splannes-Token" = $token } -TimeoutSec 5
    $gone = ($idle.idle_ms -gt 15000) -or $idle.closing
    if ($gone -and -not $idle.busy) {
      if ($null -eq $quietSince) { $quietSince = Get-Date }
      if (((Get-Date) - $quietSince).TotalSeconds -gt 6) { break }
    } else { $quietSince = $null }
  } catch { break }
}
try { Invoke-RestMethod -Uri "http://127.0.0.1:$port/api/bye" -Method Post -Headers @{ "X-Splannes-Token" = $token } -TimeoutSec 5 | Out-Null } catch {}
Start-Sleep -Milliseconds 500
if (-not $server.HasExited) { Stop-Process -Id $server.Id -Force -ErrorAction SilentlyContinue }
