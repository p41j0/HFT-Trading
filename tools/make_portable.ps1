<#
.SYNOPSIS
  Build a portable .zip distribution of hft-platform from build_release.

.DESCRIPTION
  Assembles a self-contained folder and zips it:
    hft-portable-<ver>/
      hft_mvp.exe / hft_ui.exe / hft_backtest.exe / hft_compliance.exe / tls_probe
      *.dll                       (app-local VC++ CRT + D3DCompiler_47 for UI)
      vc_redist.x64.exe           (only with -WithRedistributable)
      assets/ config/ models/ connectors/ tools/ state/ logs/ ticks/
      third_party/ca-bundle.crt   (TLS trust store; required by live TLS)
      scripts/                    (install-service.ps1, uninstall-service.ps1,
                                   run-engine.ps1, README)
      README-PORTABLE.md
      PRODUCTION_READINESS.md

  App-local CRT (msvcp140/vcruntime140/140_1, etc.) is copied next to the exes so
  the engine runs WITHOUT a system-wide VC++ install. D3DCompiler_47.dll is also
  bundled so the UI works on a fresh Windows without a DirectX SDK.

.PARAMETER OutDir           Output directory for the zip (default: dist/)
.PARAMETER Version          Version tag (default: date + git short sha)
.PARAMETER IncludeTests     Include unit-test / bench / harness executables.
.PARAMETER WithRedistributable  Also ship vc_redist.x64.exe (full offline install).
#>
param(
  [string]$OutDir = "dist",
  [string]$Version = "",
  [switch]$IncludeTests,
  [switch]$WithRedistributable
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot          # repo root (tools/..)
Set-Location $root

$rel = Join-Path $root "build_release\Release"
if (-not (Test-Path $rel)) {
  throw "build_release not found. Build first: cmake --build build_release --config Release"
}

if ([string]::IsNullOrWhiteSpace($Version)) {
  $sha = "nogit"
  try { $sha = (git rev-parse --short HEAD) } catch {}
  $Version = "$(Get-Date -Format yyyyMMdd)-$sha"
}
$name = "hft-portable-$Version"
$stage = Join-Path $OutDir $name
$zip = Join-Path $OutDir "$name.zip"

Write-Host "Staging -> $stage"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Path $stage -Force | Out-Null

# ---- binaries -------------------------------------------------------------
$ship = @("hft_mvp.exe","hft_ui.exe","hft_backtest.exe","hft_compliance.exe",
          "hft_tls_probe.exe")
if ($IncludeTests) {
  $ship += @("hft_bench.exe","hft_read_tfx.exe",
             "hft_tests.exe","hft_tests_provider.exe",
             "hft_tests_strategy_instance.exe","hft_tests_connection_catalogue.exe",
             "hft_tests_connector_catalogue.exe","hft_tests_roadmap.exe",
             "hft_tests_stop.exe","hft_tests_pair_start.exe")
}
foreach ($b in $ship) {
  $p = Join-Path $rel $b
  if (Test-Path $p) { Copy-Item $p $stage } else { Write-Warning "missing $b (skipped)" }
}

# ---- app-local VC++ CRT (so no system-wide redist is required) -------------
$vsRoots = @(
  "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools",
  "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools",
  "C:\Program Files\Microsoft Visual Studio\2022\BuildTools"
)
$crtDir = $null
foreach ($vs in $vsRoots) {
  if (-not (Test-Path $vs)) { continue }
  $cand = Get-ChildItem (Join-Path $vs "VC\Redist\MSVC") -Directory -ErrorAction SilentlyContinue |
          Sort-Object Name -Descending | ForEach-Object {
            Join-Path $_.FullName "x64\Microsoft.VC143.CRT"
          } | Where-Object { Test-Path $_ } | Select-Object -First 1
  if ($cand) { $crtDir = $cand; break }
}
if ($crtDir) {
  Copy-Item (Join-Path $crtDir "*.dll") $stage -Force
  Write-Host "App-local CRT from $crtDir"
} else {
  Write-Warning "VC++ CRT not found on this machine; target VPS must install the VC++ Redistributable."
}

# ---- D3DCompiler_47 (UI DX11) ---------------------------------------------
foreach ($d in @("C:\Windows\System32\D3DCompiler_47.dll")) {
  if (Test-Path $d) { Copy-Item $d $stage -Force; Write-Host "Bundled D3DCompiler_47.dll" }
}

# ---- optional offline redistributable -------------------------------------
if ($WithRedistributable) {
  $vc = Get-ChildItem "C:\Program Files (x86)\Microsoft Visual Studio\*" -Recurse `
          -Filter 'vc_redist.x64.exe' -ErrorAction SilentlyContinue |
        Select-Object -First 1
  if ($vc) { Copy-Item $vc.FullName $stage -Force; Write-Host "Bundled vc_redist.x64.exe" }
  else { Write-Warning "vc_redist.x64.exe not found to bundle" }
}

# ---- data dirs ------------------------------------------------------------
function Copy-Dir($src, $dstName) {
  if (Test-Path $src) { Copy-Item $src (Join-Path $stage $dstName) -Recurse -Force }
  else { Write-Warning "missing $src (skipped)" }
}
Copy-Dir (Join-Path $root "assets")     "assets"
Copy-Dir (Join-Path $root "config")     "config"
Copy-Dir (Join-Path $root "models")     "models"
Copy-Dir (Join-Path $root "connectors") "connectors"
Copy-Dir (Join-Path $root "tools")      "tools"
# TLS trust store: the engine resolves third_party/ca-bundle.crt relative to
# the CWD (C:\hft). Without this file every TLS venue fails at handshake
# ("CA bundle parse failed") while plain TCP still works.
$caSrc = Join-Path $root "third_party\ca-bundle.crt"
if (Test-Path $caSrc) {
  $caDst = Join-Path $stage "third_party"
  New-Item -ItemType Directory -Path $caDst -Force | Out-Null
  Copy-Item $caSrc (Join-Path $caDst "ca-bundle.crt") -Force
  Write-Host "Bundled third_party/ca-bundle.crt"
} else {
  Write-Warning "third_party/ca-bundle.crt missing; TLS venues will fail on the target"
}
if (Test-Path (Join-Path $root "PRODUCTION_READINESS.md")) {
  Copy-Item (Join-Path $root "PRODUCTION_READINESS.md") $stage
}
foreach ($d in @("state","logs","ticks","scripts")) {
  New-Item -ItemType Directory -Path (Join-Path $stage $d) -Force | Out-Null
}

# ---- service / run scripts ------------------------------------------------
$svcInstall = @'
# Install hft_mvp.exe as a Windows service (engine only; no UI on a VPS).
# Requires: the service name, the config path, and (for live EA) EA_AUTH_TOKEN.
# Run in an ELEVATED PowerShell from this scripts\ folder's parent.
param(
  [string]$ServiceName = "HFTEngine",
  [string]$ConfigPath  = "..\config\cfix_multiasset_live.json",
  [string]$EaToken     = ""
)
$ErrorActionPreference = "Stop"
$here    = Split-Path -Parent $MyInvocation.MyCommand.Path
$root    = Split-Path -Parent $here
$exe     = Join-Path $root "hft_mvp.exe"
$cfg     = (Resolve-Path (Join-Path $here $ConfigPath)).Path
if (-not (Test-Path $exe)) { throw "hft_mvp.exe not found at $exe" }
if (-not (Test-Path $cfg)) { throw "config not found at $cfg" }

if (Get-Service -Name $ServiceName -ErrorAction SilentlyContinue) {
  Write-Host "Service $ServiceName already exists; removing first..."
  sc.exe stop $ServiceName | Out-Null
  sc.exe delete $ServiceName | Out-Null
  Start-Sleep -Seconds 2
}
# binPath: exe + args. The engine refuses live+stub and live-EA-without-token.
$bin = "`"$exe`" --config=`"$cfg`""
sc.exe create $ServiceName binPath= $bin start= auto DisplayName= "HFT Platform Engine" | Out-Null
sc.exe description $ServiceName "hft-platform trading engine (headless)" | Out-Null
if ($EaToken -ne "") {
  # Persist the token for the service via a machine environment variable.
  [Environment]::SetEnvironmentVariable("EA_AUTH_TOKEN", $EaToken, "Machine")
  Write-Host "Set machine EA_AUTH_TOKEN (restart service to apply)."
}
sc.exe failure $ServiceName reset= 86400 actions= restart/5000/restart/5000/restart/5000 | Out-Null
sc.exe start $ServiceName | Out-Null
Write-Host "Service $ServiceName installed and started. Logs: $root\logs"
'@
Set-Content -Path (Join-Path $stage "scripts\install-service.ps1") -Value $svcInstall -Encoding utf8

$svcUninstall = @'
param([string]$ServiceName = "HFTEngine")
$ErrorActionPreference = "Stop"
sc.exe stop $ServiceName | Out-Null
Start-Sleep -Seconds 2
sc.exe delete $ServiceName | Out-Null
Write-Host "Service $ServiceName removed."
'@
Set-Content -Path (Join-Path $stage "scripts\uninstall-service.ps1") -Value $svcUninstall -Encoding utf8

$runEngine = @'
# Run the engine in the foreground (simplest; good for a first DEMO test).
param([string]$ConfigPath = "..\config\mvp_config.json")
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$root = Split-Path -Parent $here
$exe  = Join-Path $root "hft_mvp.exe"
$cfg  = (Resolve-Path (Join-Path $here $ConfigPath)).Path
Write-Host "Validate: $exe --config=`"$cfg`" --check-config"
& $exe --config="$cfg" --check-config
if ($LASTEXITCODE -ne 0) { throw "config invalid (exit $LASTEXITCODE)" }
Write-Host "Starting engine..."
& $exe --config="$cfg"
'@
Set-Content -Path (Join-Path $stage "scripts\run-engine.ps1") -Value $runEngine -Encoding utf8

# ---- portable README (detailed) -------------------------------------------
$readme = @'
# hft-platform — Portable Build

This folder is a self-contained Windows x64 distribution. The engine runs
headless on a VPS; the UI (hft_ui.exe) is optional and needs a desktop session.

## Contents
- hft_mvp.exe            Trading engine (the process you actually run).
- hft_ui.exe             Desktop UI (Win32 + DirectX 11). Optional.
- hft_backtest.exe       Offline backtester.
- hft_compliance.exe     Compliance/report tool.  hft_tls_probe.exe  TLS diag.
- *.dll                  App-local VC++ runtime + D3DCompiler_47 (see below).
- vc_redist.x64.exe      Only if built with -WithRedistributable.
- assets/                Logo + fonts (UI).
- config/                Engine configs (JSON). --check-config is the contract.
- models/                Linear ML models (<SYM>_linear.json, <SYM>_pair.json).
- connectors/mt5/        MT5 Expert Advisors + tick exporter (copy into MT5).
- tools/                 Python helpers (align_streams, train_pair, zticks_export...).
- scripts/               install-service.ps1, uninstall-service.ps1, run-engine.ps1.
- third_party/           ca-bundle.crt (TLS trust store; required by live TLS).
- state/ logs/ ticks/    Created/used at runtime.

## Why the DLLs are bundled (app-local)
msvcp140.dll, vcruntime140.dll, vcruntime140_1.dll (and siblings) are the Visual
C++ runtime; D3DCompiler_47.dll is needed by the UI's DirectX 11 backend. They
are placed NEXT TO the exes so the build runs on a clean Windows WITHOUT a
system-wide VC++ install or a DirectX SDK. If they are missing, install the
VC++ 2015-2022 x64 Redistributable (vc_redist.x64.exe) and re-copy, or use
-WithRedistributable when building.

## Requirements
- Windows Server 2019/2022 x64, or Windows 10/11 x64.
- Engine: works without a desktop. UI: requires an interactive desktop session
  (RDP/console) and DirectX 11 (D3DCompiler_47.dll is bundled).
- Python 3.8+ ONLY for the offline tools (ML Lab / tick export); not needed to
  trade.
- Network: outbound to your broker/cFIX host; EA bridge is loopback 127.0.0.1.
- MT5 terminals on the SAME host as the engine: enable **Algo Trading**, and in
  Tools -> Options -> Expert Advisors add `127.0.0.1` to
  **Allow WebRequest for listed URL**. Without the whitelist the EAs fail with
  err 4014 and the EA bridge stays disconnected.
- Keep `third_party/ca-bundle.crt` next to `hft_mvp.exe`'s working directory
  (`C:\hft\third_party`). Override with `HFT_CA_BUNDLE` if the file lives
  elsewhere. Missing CA bundle = TLS handshake failure on live cFIX/cTrader.

## First run (DEMO) — step by step
1. Extract the zip to e.g. C:\hft.
2. Open PowerShell in C:\hft.
3. Validate a config:
     .\hft_mvp.exe --config=config\mvp_config.json --check-config
   Expect exit 0 (no FATAL/unknown-key lines).
4. Run a foreground DEMO test (simplest):
     .\scripts\run-engine.ps1 -ConfigPath ..\config\mvp_config.json
   OR directly:
     .\hft_mvp.exe --config=config\mvp_config.json
5. Watch logs\ and state\ (journal). Ctrl+C to stop.

## Live (after DEMO passes)
1. Edit config\cfix_multiasset_live.json (or your own):
   - order_venue = "ea" (MT5 EA) or "cfixapi" (cTrader FIX). NOT "stub":
     live+stub is refused by the engine (no synthetic fills).
   - set profiles/credentials per your broker; passwords come from the
     Connections store (DPAPI) or env, never from CLI args.
2. For an EA venue in LIVE, set the auth token (must match the EA):
     setx EA_AUTH_TOKEN "<token>"        # then open a NEW shell
   (A live EA run without it is refused; EA_ALLOW_NO_AUTH=1 overrides for a
    trusted single-host setup and logs a WARN.)
3. On the same VPS, start MT5, enable Algo Trading, whitelist `127.0.0.1`
   under Allow WebRequest, then attach `MqlPriceFeeder` (20003) and
   `MqlTradeExecutor` (21003) to the traded chart. Confirm "CONNECTED" in the
   Experts log before trusting the SLOW feed.
4. Validate, then install as a service (headless, auto-restart):
     .\scripts\install-service.ps1 -ConfigPath ..\config\cfix_multiasset_live.json -EaToken "<token>"
   Manage with services.msc or: sc.exe query HFTEngine
   Remove with: .\scripts\uninstall-service.ps1

## What the engine ENFORCES (safety)
- LIVE + synthetic stub venue -> refused (no fake fills).
- LIVE allows only real venues: ea / cfixapi / fix / ctrader.
- LIVE EA venue requires EA_AUTH_TOKEN (or explicit EA_ALLOW_NO_AUTH=1).
- Journal appends are fsync'd (crash durable). Disable with HFT_JOURNAL_SYNC=0.

## Common startup failures
- `CA bundle parse failed: third_party/ca-bundle.crt` -> copy the bundle to
  `C:\hft\third_party\ca-bundle.crt` or set `HFT_CA_BUNDLE`.
- EA log `err 4014` -> add `127.0.0.1` to Allow WebRequest in MT5 Options.
- EA log `err 5272` -> no engine listener; start the engine first.
- `EA AUTH FAILED` -> EA `InpAuthToken` differs from `EA_AUTH_TOKEN`.
- FAST FRESH but SLOW NEVER -> `MqlPriceFeeder` is not attached to 20003.

## Not production-ready yet
See PRODUCTION_READINESS.md. Before real money you MUST run (on a DEMO account):
- end-to-end DEMO (order -> real fill), and
- restart/crash test (no duplicate orders after recovery).
ML gate is NO-GO; ONNX is OFF (linear JSON models only).
'@
Set-Content -Path (Join-Path $stage "README-PORTABLE.md") -Value $readme -Encoding utf8

# ---- zip ------------------------------------------------------------------
if (Test-Path $zip) { Remove-Item $zip -Force }
Compress-Archive -Path $stage -DestinationPath $zip -CompressionLevel Optimal
$mb = [math]::Round((Get-Item $zip).Length / 1MB, 2)
Write-Host "Portable build: $zip ($mb MB)"
$h = (Get-FileHash -Algorithm SHA256 $zip).Hash
Write-Host "SHA256: $h"
Set-Content -Path "$zip.sha256" -Value "$h  $name.zip" -Encoding ascii
Write-Host "SHA256 file: $zip.sha256"
