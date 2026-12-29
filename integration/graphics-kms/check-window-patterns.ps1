# SPDX-License-Identifier: MIT
# Sample only points belonging to the isolated test window, without changing focus.
param(
    [Parameter(Mandatory=$true)][string]$Receipt,
    [Parameter(Mandatory=$true)][string]$Executable,
    [Parameter(Mandatory=$true)][string]$MarkerDirectory,
    [ValidateRange(5,300)][int]$TimeoutSeconds=120,
    [ValidateSet('all','kms','wsi')][string]$Suite='all'
)
$ErrorActionPreference = 'Stop'
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class WsxPattern {
    [StructLayout(LayoutKind.Sequential)] public struct Point { public int X,Y; }
    [StructLayout(LayoutKind.Sequential)] public struct Rect { public int Left,Top,Right,Bottom; }
    public delegate bool EnumCallback(IntPtr w, IntPtr param);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumCallback cb,IntPtr param);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr w,out uint pid);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr w);
    [DllImport("user32.dll")] static extern bool IsIconic(IntPtr w);
    [DllImport("user32.dll")] static extern bool GetClientRect(IntPtr w,out Rect rect);
    [DllImport("user32.dll")] static extern bool ClientToScreen(IntPtr w,ref Point p);
    [DllImport("user32.dll")] static extern IntPtr WindowFromPoint(Point p);
    [DllImport("user32.dll")] static extern IntPtr GetDC(IntPtr w);
    [DllImport("user32.dll")] static extern int ReleaseDC(IntPtr w,IntPtr dc);
    [DllImport("user32.dll")] static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
    [DllImport("gdi32.dll")] static extern uint GetPixel(IntPtr dc,int x,int y);

    static readonly uint[] rgb={0xe02040,0x20e060,0x2040e0,0xe0c020,0xe020c0,0x20c0e0,
                              0x303030,0x909090,0xe0e0e0};
    public static int Sample(uint owner) {
        IntPtr previous=SetThreadDpiAwarenessContext(new IntPtr(-4));
        if (previous==IntPtr.Zero) throw new InvalidOperationException("Missing per-monitor DPI support");
        IntPtr dc=IntPtr.Zero;
        try {
            IntPtr window=IntPtr.Zero;
            int windows=0;
            EnumWindows((w,param)=>{
                uint pid;
                GetWindowThreadProcessId(w,out pid);
                if (pid==owner && IsWindowVisible(w) && !IsIconic(w)) {window=w; windows++;}
                return true;
            },IntPtr.Zero);
            Rect r;
            if (windows!=1 || !GetClientRect(window,out r) || r.Right<100 || r.Bottom<100) return -2;
            dc=GetDC(IntPtr.Zero);
            if (dc==IntPtr.Zero) return -2;
            int mask=0x1ff;
            for (int i=0;i<9;i++) {
                Point p=new Point { X=r.Right*(i%3+1)/4, Y=r.Bottom*(i/3+1)/4 };
                uint pid;
                if (!ClientToScreen(window,ref p) || WindowFromPoint(p)!=window ||
                    GetWindowThreadProcessId(window,out pid)==0 || pid!=owner) return -2;
                uint pixel=GetPixel(dc,p.X,p.Y);
                if (pixel==0xffffffff || WindowFromPoint(p)!=window) return -2;
                for (int phase=0;phase<9;phase++) {
                    uint wanted=rgb[(i+phase)%9];
                    for (int ch=0;ch<3;ch++) {
                        int a=(int)(pixel>>(8*ch))&255, b=(int)(wanted>>(16-8*ch))&255;
                        if (Math.Abs(a-b)>12) mask&=~(1<<phase);
                    }
                }
                if (mask==0) return -1;
            }
            for(int i=0;i<9;i++) if(mask==(1<<i)) return i;
            return -1;
        } finally {
            if (dc!=IntPtr.Zero) ReleaseDC(IntPtr.Zero,dc);
            SetThreadDpiAwarenessContext(previous);
        }
    }
}
'@
$watch = [Diagnostics.Stopwatch]::StartNew()
while (!(Test-Path -LiteralPath $Receipt -PathType Leaf)) {
    if ($watch.Elapsed.TotalSeconds -ge $TimeoutSeconds) { throw 'Native receipt timeout' }
    Start-Sleep -Milliseconds 100
}
$record = Get-Content -LiteralPath $Receipt -Raw | ConvertFrom-Json
if (!$record.creation_filetime -or !$record.instance -or $record.executable -ne $Executable -or
    [IO.Path]::GetFileName($Executable) -ne 'wsx-native-host.exe') { throw 'Unexpected native receipt' }
$owner = Get-Process -Id $record.pid
if ($owner.Path -ne $Executable -or $owner.StartTime.ToUniversalTime().ToFileTimeUtc().ToString() -ne
    $record.creation_filetime) { throw 'Native owner identity mismatch' }
$phases = switch ($Suite) { 'all' {0..5} 'kms' {0..2} 'wsi' {3..5} }
$marker = Join-Path $MarkerDirectory ("wsx-pattern-" + ([Guid]$record.instance).ToString('D'))
$observed = @()
$visible = @()
$unavailable = 0
$last = -1
function Read-PatternMarker {
    try {
        if ([IO.File]::Exists($marker) -and [IO.FileInfo]::new($marker).Length -eq 1) {
            $value = [IO.File]::ReadAllText($marker)
            if ($value -cmatch '^[0-5]$') { return [int]$value }
        }
    } catch [IO.IOException] {}
    return -1
}
while (!$owner.HasExited -and $watch.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
    $expected = Read-PatternMarker
    $phase = -1
    if ($phases -contains $expected) {
        if ($visible -notcontains $expected) { $visible += $expected }
        $phase = [WsxPattern]::Sample($owner.Id)
        if ((Read-PatternMarker) -ne $expected -or ($phase -ge 0 -and $phase -ne $expected)) {
            $phase = -1
        }
    }
    if ($phase -eq -2) { $unavailable++ }
    if ($phase -eq $last -and $phase -eq $phases[$observed.Count]) {
        $observed += $phase
        if ($observed.Count -eq $phases.Count) { break }
    }
    $last = $phase
    Start-Sleep -Milliseconds 35
}
$passed = $observed.Count -eq $phases.Count
@{instance=$record.instance; pid=$record.pid; creation_filetime=$record.creation_filetime;
  suite=$Suite; passed=$passed; patterns=$observed; markers=$visible; unavailable=$unavailable;
  points_per_pattern=9; observations_per_pattern=2} | ConvertTo-Json -Compress
if (!$passed) { exit 1 }
