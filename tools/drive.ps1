# Drive the app by hand-written script, for checking what the selftest can't reach: the
# window. Start it, screenshot it, click and drag in it, press keys, answer its dialogs.
#   . .\tools\drive.ps1
#   $p = Start-App @("C:\clips\a.mp4")    # opens it at 40,40, 1600 x 940
#   Shot "C:\temp\a.png"                   # the whole window, as PrintWindow draws it
#   Click 49 273; Drag 160 275 260 850       # screenshot coordinates; messages, not real input
#   Dialogs $p.Id; Dismiss $p.Id 2           # list / answer the app's dialogs
#   Stop-App $p
# Paths must be absolute: .NET's working directory is not PowerShell's.
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class W {
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
    [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern IntPtr SendMessageTimeout(IntPtr h, uint m, IntPtr w, IntPtr l, uint f, uint ms, out IntPtr r);
    public delegate bool EnumProc(IntPtr h, IntPtr l);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(IntPtr h, System.Text.StringBuilder s, int n);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, System.Text.StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    public static System.Collections.Generic.List<IntPtr> Dialogs(uint pid) {
        var found = new System.Collections.Generic.List<IntPtr>();
        EnumWindows((h, l) => {
            uint p; GetWindowThreadProcessId(h, out p);
            var c = new System.Text.StringBuilder(64); GetClassName(h, c, 64);
            if (p == pid && IsWindowVisible(h) && (c.ToString() == "#32770" || c.ToString().StartsWith("VCE_"))) found.Add(h);
            return true;
        }, IntPtr.Zero);
        return found;
    }
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool MoveWindow(IntPtr h, int x, int y, int w, int hh, bool r);
    [DllImport("user32.dll")] public static extern IntPtr FindWindow(string cls, string title);
    [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern void mouse_event(uint f, int x, int y, uint d, IntPtr e);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
}
"@
$script:exe = Join-Path (Split-Path $PSScriptRoot -Parent) "bin\VideoClipEditor.exe"
$script:hwnd = [IntPtr]::Zero

function Start-App([string[]]$files) {
    $q = $files | ForEach-Object { '"' + $_ + '"' }
    $p = Start-Process -FilePath $script:exe -ArgumentList $q -PassThru
    for ($i = 0; $i -lt 100; $i++) {
        Start-Sleep -Milliseconds 100
        $p.Refresh()
        if ($p.MainWindowHandle -ne [IntPtr]::Zero) { break }
    }
    $script:hwnd = $p.MainWindowHandle
    [W]::MoveWindow($script:hwnd, 40, 40, 1600, 940, $true) | Out-Null
    return $p
}
function Shot([string]$path) {
    $r = New-Object W+RECT
    [W]::GetWindowRect($script:hwnd, [ref]$r) | Out-Null
    $w = $r.R - $r.L; $h = $r.B - $r.T
    $bmp = New-Object System.Drawing.Bitmap $w, $h
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc()
    [W]::PrintWindow($script:hwnd, $hdc, 2) | Out-Null
    $g.ReleaseHdc($hdc); $g.Dispose()
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
}
function MakeLParam([int]$x, [int]$y) { return [IntPtr](($y -shl 16) -bor ($x -band 0xFFFF)) }
# Mouse messages sent straight to the window at client coordinates, so it needn't be
# in front. Coordinates are in screenshot pixels (the whole window); `Off` converts.
$script:offX = 0; $script:offY = 0
function Off() {
    $r = New-Object W+RECT; [W]::GetWindowRect($script:hwnd, [ref]$r) | Out-Null
    $pt = New-Object W+POINT; [W]::ClientToScreen($script:hwnd, [ref]$pt) | Out-Null
    $script:offX = $pt.X - $r.L; $script:offY = $pt.Y - $r.T
}
function Msg([uint32]$m, [int]$wp, [int]$x, [int]$y) {
    $r = [IntPtr]::Zero
    # A modal box opened by the message keeps the call from returning: give up after a
    # while and carry on (Dialogs / Dismiss deal with the box).
    [W]::SendMessageTimeout($script:hwnd, $m, [IntPtr]$wp, (MakeLParam ($x - $script:offX) ($y - $script:offY)), 2, 1500, [ref]$r) | Out-Null
}
# The app's open dialogs: their titles and text.
function Dialogs([int]$procId) {
    foreach ($h in [W]::Dialogs([uint32]$procId)) {
        $t = New-Object System.Text.StringBuilder 256; [W]::GetWindowText($h, $t, 256) | Out-Null
        "dialog $h : $($t.ToString())"
    }
}
# Answer every open dialog with `$id` (1 = OK/Yes, 2 = Cancel, 6 = Yes, 7 = No).
function Dismiss([int]$procId, [int]$id = 2) {
    foreach ($h in [W]::Dialogs([uint32]$procId)) { [W]::PostMessage($h, 0x111, [IntPtr]$id, [IntPtr]0) | Out-Null }
    Start-Sleep -Milliseconds 300
}
function Click([int]$x, [int]$y, [switch]$double, [switch]$right) {
    Off
    if ($right) { Msg 0x204 2 $x $y; Msg 0x205 0 $x $y; return }
    Msg 0x200 0 $x $y; Msg 0x201 1 $x $y; Msg 0x202 0 $x $y
    if ($double) { Msg 0x203 1 $x $y; Msg 0x202 0 $x $y }
    Start-Sleep -Milliseconds 120
}
function Drag([int]$x0, [int]$y0, [int]$x1, [int]$y1) {
    Off
    Msg 0x200 0 $x0 $y0; Msg 0x201 1 $x0 $y0
    for ($i = 1; $i -le 16; $i++) {
        Msg 0x200 1 ([int]($x0 + ($x1 - $x0) * $i / 16)) ([int]($y0 + ($y1 - $y0) * $i / 16))
        Start-Sleep -Milliseconds 20
    }
    Msg 0x202 0 $x1 $y1
    Start-Sleep -Milliseconds 120
}
function Key([int]$vk) {
    [W]::SendMessage($script:hwnd, 0x100, [IntPtr]$vk, [IntPtr]0) | Out-Null
    [W]::SendMessage($script:hwnd, 0x101, [IntPtr]$vk, [IntPtr]0) | Out-Null
}
function Stop-App($p) { if ($p -and -not $p.HasExited) { Stop-Process -Id $p.Id -Force } }
