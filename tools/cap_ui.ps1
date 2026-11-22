Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public class CapUI {
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string title);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
  public struct RECT { public int L, T, R, B; }
}
"@

$p = Get-Process hft_ui -ErrorAction SilentlyContinue
if ($p -eq $null) { Write-Output 'PROCESS NOT RUNNING'; exit 1 }

$h = $p.MainWindowHandle
if ($h -eq [IntPtr]::Zero) { Write-Output 'NO MAIN WINDOW'; exit 1 }

[CapUI]::ShowWindow($h, 9) | Out-Null       # SW_RESTORE
[CapUI]::SetForegroundWindow($h) | Out-Null
Start-Sleep -Milliseconds 1200

$r = New-Object CapUI+RECT
[CapUI]::GetWindowRect($h, [ref]$r) | Out-Null
$w = $r.R - $r.L
$hh = $r.B - $r.T
Write-Output ("rect: {0}x{1}" -f $w, $hh)

$bmp = New-Object System.Drawing.Bitmap($w, $hh)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$dc = $g.GetHdc()
[CapUI]::PrintWindow($h, $dc, 2) | Out-Null
$g.ReleaseHdc($dc)

$out = 'C:\workspace\hft-platform\ui_smoke2.png'
$bmp.Save($out, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose()
$bmp.Dispose()

if (Test-Path $out) {
  Write-Output ("SAVED {0} bytes" -f (Get-Item $out).Length)
} else {
  Write-Output 'SAVE FAILED'
}
