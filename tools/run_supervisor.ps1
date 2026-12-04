# hft-platform supervisor (roadmap #12)
# Starts the engine (and optionally the UI), restarts it after a crash with
# backoff, rotates the engine log by size, and watches the engine heartbeat
# file (config "heartbeat_path") for staleness.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File tools\run_supervisor.ps1 `
#       -Config config\cfix_multiasset_live.json -Engine build_release\Release\hft_mvp.exe `
#       -Ui build_release\Release\hft_ui.exe
param(
  [string]$Engine = "build_release\Release\hft_mvp.exe",
  [string]$Config = "config\cfix_multiasset_live.json",
  [string]$Ui = "",
  [string]$LogDir = "logs",
  [int]$MaxLogMB = 64,
  [int]$HeartbeatStaleSec = 10,
  [int]$MaxRestarts = 20
)

$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
New-Item -ItemType Directory -Force -Path $LogDir | Out-Null

function Rotate-Log([string]$path) {
  if (-not (Test-Path $path)) { return }
  $size = (Get-Item $path).Length / 1MB
  if ($size -ge $MaxLogMB) {
    $stamp = Get-Date -Format "yyyyMMdd_HHmmss"
    Move-Item -Force $path "$path.$stamp"
  }
}

function Read-Heartbeat([string]$cfgPath) {
  # heartbeat_path is taken from the JSON config (flat parse)
  $json = Get-Content -Raw $cfgPath | ConvertFrom-Json
  if ($null -eq $json.heartbeat_path -or $json.heartbeat_path -eq "") { return "" }
  return [string]$json.heartbeat_path
}

$hbPath = Read-Heartbeat $Config
$restarts = 0
$engine = $null
$ui = $null

while ($restarts -le $MaxRestarts) {
  $stamp = Get-Date -Format "yyyyMMdd_HHmmss"
  $log = Join-Path $LogDir "engine.log"
  Rotate-Log $log

  $engine = Start-Process -FilePath $Engine -ArgumentList $Config `
    -RedirectStandardOutput $log -RedirectStandardError "$log.err" -PassThru
  Write-Host "supervisor: engine PID $($engine.Id) -> $log"
  Start-Sleep -Seconds 1
  if ($Ui -ne "") {
    Rotate-Log (Join-Path $LogDir "ui.log")
    $ui = Start-Process -FilePath $Ui `
      -RedirectStandardOutput (Join-Path $LogDir "ui.log") `
      -RedirectStandardError (Join-Path $LogDir "ui.err") -PassThru
  }

  $restartNow = $false
  while (-not $restartNow) {
    Start-Sleep -Seconds 2
    if ($engine.HasExited) {
      Write-Host "supervisor: engine exited code $($engine.ExitCode); restarting"
      $restartNow = $true
      break
    }
    if ($hbPath -ne "" -and (Test-Path $hbPath)) {
      $age = (Get-Date) - (Get-Item $hbPath).LastWriteTime
      if ($age.TotalSeconds -gt $HeartbeatStaleSec) {
        Write-Host "supervisor: heartbeat stale ($([int]$age.TotalSeconds)s) - restarting engine"
        Stop-Process -Id $engine.Id -Force
        $restartNow = $true
      }
    }
  }

  if ($null -ne $ui -and -not $ui.HasExited) { Stop-Process -Id $ui.Id -Force }
  $restarts++
  Start-Sleep -Seconds 5
}

Write-Host "supervisor: restart limit reached ($MaxRestarts)"
exit 1