<#
.SYNOPSIS
  Build a portable .zip distribution of hft-platform from build_release.

.DESCRIPTION
  Assembles a self-contained folder and zips it:
    hft-portable-<ver>/
      hft_mvp.exe / hft_ui.exe / hft_backtest.exe / hft_compliance.exe / bench / read_tfx / tls_probe
      assets/            (logo + fonts; required by the UI)
      config/            (example configs; operator edits copy)
      models/            (linear JSON models)
      connectors/        (MT5 .mq5 EA/feeder exporter)
      tools/             (python: ml lab, tick export, align)  [optional runtime]
      README-PORTABLE.md (requirements + usage)
      PRODUCTION_READINESS.md

  Test/harness binaries (hft_tests*, hft_bench, hft_read_tfx) are excluded from
  the shipped set by default; pass -IncludeTests to add them.

.PARAMETER OutDir
  Output directory for the zip (default: dist/)

.PARAMETER Version
  Version tag in the zip name (default: date + git short sha)

.PARAMETER IncludeTests
  Include the unit-test executables and fuzz/bench harnesses.
#>
param(
  [string]$OutDir = "dist",
  [string]$Version = "",
  [switch]$IncludeTests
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
  if (Test-Path $p) { Copy-Item $p $stage }
  else { Write-Warning "missing $b (skipped)" }
}

# ---- data dirs ------------------------------------------------------------
function Copy-Dir($src, $dstName) {
  if (Test-Path $src) {
    Copy-Item $src (Join-Path $stage $dstName) -Recurse -Force
  } else { Write-Warning "missing $src (skipped)" }
}
Copy-Dir (Join-Path $root "assets")    "assets"
Copy-Dir (Join-Path $root "config")    "config"
Copy-Dir (Join-Path $root "models")    "models"
Copy-Dir (Join-Path $root "connectors") "connectors"
Copy-Dir (Join-Path $root "tools")     "tools"
if (Test-Path (Join-Path $root "PRODUCTION_READINESS.md")) {
  Copy-Item (Join-Path $root "PRODUCTION_READINESS.md") $stage
}
# Empty runtime dirs the engine expects to create; provide them for clarity.
foreach ($d in @("state","logs","ticks")) {
  New-Item -ItemType Directory -Path (Join-Path $stage $d) -Force | Out-Null
}

# ---- portable README ------------------------------------------------------
$readme = @'
# hft-platform — Portable Build

## Requirements (VPS / Windows x64)
- Windows Server 2019/2022 x64 or Windows 10/11 x64.
- **Microsoft Visual C++ 2015-2022 Redistributable (x64)** — required
  (MSVCP140.dll, VCRUNTIME140.dll, VCRUNTIME140_1.dll).
- UI (hft_ui.exe) needs a **desktop session + DirectX 11** (D3DCOMPILER_47.dll).
  On a headless VPS run the ENGINE only (hft_mvp.exe); the UI is optional.
- Python 3.8+ only for the offline tools (ML Lab / tick export). Not needed to trade.

## Quick start (engine, demo first)
1. Edit a copy of `config/cfix_multiasset_live.json` (or your own):
   - `order_venue`: `ea` or `cfixapi` (NOT `stub`; live+stub is refused).
   - set profiles/credentials as your setup requires.
2. Validate the config:
     hft_mvp.exe --config=config\<your>.json --check-config
   -> must exit 0.
3. LIVE EA venue requires an auth token in the environment:
     set EA_AUTH_TOKEN=<same token the EA uses>
   (a live EA run without it is refused; `EA_ALLOW_NO_AUTH=1` overrides for a
    trusted single-host setup and logs a WARN.)
4. Start on DEMO first:
     hft_mvp.exe --config=config\<demo>.json
5. Watch `logs/`, `state/*.journal`, and metrics. Then move to live config.

## Directories
- `config/`  engine configs (JSON; `--check-config` is the contract).
- `models/`  linear ML models (`<SYM>_linear.json`, `<SYM>_pair.json`).
- `assets/`  logo + fonts (UI).  `connectors/mt5/` MT5 EA + tick exporter.
- `state/`   journal + presets (created at runtime).  `logs/` output.  `ticks/` data.
- `tools/`   python helpers (align_streams, train_pair, zticks_export, fit_ou_theta).

## Safety (enforced by the engine)
- LIVE + synthetic stub venue -> refused (no fake fills).
- LIVE allows only real venues: ea / cfixapi / fix / ctrader.
- Journal appends are fsync'd (crash durable). Disable with HFT_JOURNAL_SYNC=0.

## Not production-ready yet
See `PRODUCTION_READINESS.md`: end-to-end DEMO and restart/crash tests must be
run before real money. ML gate is NO-GO; ONNX is OFF (JSON models only).
'@
Set-Content -Path (Join-Path $stage "README-PORTABLE.md") -Value $readme -Encoding utf8

# ---- zip ------------------------------------------------------------------
if (Test-Path $zip) { Remove-Item $zip -Force }
Compress-Archive -Path $stage -DestinationPath $zip -CompressionLevel Optimal
$mb = [math]::Round((Get-Item $zip).Length / 1MB, 2)
Write-Host "Portable build: $zip ($mb MB)"
# also print a SHA256 for distribution integrity
$h = (Get-FileHash -Algorithm SHA256 $zip).Hash
Write-Host "SHA256: $h"
Set-Content -Path "$zip.sha256" -Value "$h  $name.zip" -Encoding ascii
Write-Host "SHA256 file: $zip.sha256"
