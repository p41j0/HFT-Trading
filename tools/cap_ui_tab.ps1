# Capture hft_ui after clicking nav tab N (0..7).
# Usage: powershell -File tools\cap_ui_tab.ps1 <tab_index> <out_png> [process_id]
# Nav geometry: root padding 12, 8 equal buttons, 8 spacing, y=42 (client).
# ClickX/ClickY (>0) add a second click relative to the window top-left, for
# capturing a sub-tab inside the selected tab.
param(
  [int]$Tab = 2,
  [string]$Out = 'C:\workspace\hft-platform\ui_tab.png',
  [int]$ProcessId = 0,
  [int]$ClickX = 0,
  [int]$ClickY = 0
)

if ($Tab -lt 0 -or $Tab -gt 7) {
  Write-Output 'TAB OUT OF RANGE (0..7)'
  exit 1
}

Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public class CapTabUI {
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string title);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint flags, uint dx, uint dy, uint data, UIntPtr extra);
  public struct RECT { public int L, T, R, B; }
}
"@

if ($ProcessId -gt 0) {
  $p = Get-Process -Id $ProcessId -ErrorAction SilentlyContinue
} else {
  $p = Get-Process hft_ui -ErrorAction SilentlyContinue
}
if ($p -eq $null) { Write-Output 'PROCESS NOT RUNNING'; exit 1 }
$h = $p.MainWindowHandle
if ($h -eq [IntPtr]::Zero) { Write-Output 'NO MAIN WINDOW'; exit 1 }

[CapTabUI]::ShowWindow($h, 9) | Out-Null
[CapTabUI]::SetForegroundWindow($h) | Out-Null
Start-Sleep -Milliseconds 900

$r = New-Object CapTabUI+RECT
[CapTabUI]::GetWindowRect($h, [ref]$r) | Out-Null
$cr = New-Object CapTabUI+RECT
[CapTabUI]::GetClientRect($h, [ref]$cr) | Out-Null

# client offset for WS_OVERLAPPEDWINDOW at 100% DPI ~ (8, 31); root window
# padding pushes children down 8px; nav button center y = 8 + 36 + 6 + 13.
# The nav row is 8 equal-width buttons: content width = client width - 24
# (root padding), minus 8 borders/spacing, minus 7 inter-button gaps.
$gap = 8
$tab_w = ($cr.R - 40 - 7 * $gap) / 8
if ($tab_w -lt 70) { $tab_w = 70 }
$cx = $r.L + 8 + 12 + 8 + [int]($Tab * ($tab_w + $gap) + $tab_w / 2)
$cy = $r.T + 31 + 63 + 8
[CapTabUI]::SetCursorPos($cx, $cy) | Out-Null
Start-Sleep -Milliseconds 150
# click twice: first may only activate the window when it was not foreground
for ($i = 0; $i -lt 2; $i++) {
  [CapTabUI]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero)  # LEFTDOWN
  Start-Sleep -Milliseconds 60
  [CapTabUI]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero)  # LEFTUP
  Start-Sleep -Milliseconds 400
}
Start-Sleep -Milliseconds 700

if ($ClickX -gt 0 -and $ClickY -gt 0) {
  [CapTabUI]::SetCursorPos($r.L + $ClickX, $r.T + $ClickY) | Out-Null
  Start-Sleep -Milliseconds 150
  for ($i = 0; $i -lt 2; $i++) {
    [CapTabUI]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 60
    [CapTabUI]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 400
  }
  Start-Sleep -Milliseconds 1000
}

$w = $r.R - $r.L
$hh = $r.B - $r.T
$bmp = New-Object System.Drawing.Bitmap($w, $hh)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$dc = $g.GetHdc()
[CapTabUI]::PrintWindow($h, $dc, 2) | Out-Null
$g.ReleaseHdc($dc)

$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose()
$bmp.Dispose()

if (Test-Path $Out) {
  Write-Output ("SAVED {0} bytes -> {1}" -f (Get-Item $Out).Length, $Out)
} else {
  Write-Output 'SAVE FAILED'
}
