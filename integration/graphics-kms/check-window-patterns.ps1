# SPDX-License-Identifier: MIT
# Sample only points belonging to the isolated test window, without changing focus.
param(
    [Parameter(Mandatory=$true)][string]$Receipt,
    [Parameter(Mandatory=$true)][string]$Executable,
    [Parameter(Mandatory=$true)][string]$MarkerDirectory,
    [ValidateRange(5,300)][int]$TimeoutSeconds=120,
    [ValidateSet('all','kms','wsi','rgb30','unorm16','rgb4444','rgb5551')][string]$Suite='all',
    [switch]$TemporaryTopmost
)
$ErrorActionPreference = 'Stop'
$scriptDigest = (Get-FileHash -Algorithm SHA256 -LiteralPath $PSCommandPath).Hash.ToLowerInvariant()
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
    [DllImport("user32.dll",EntryPoint="GetWindowLongW")] static extern int GetWindowLong(IntPtr w,int index);
    [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr w,IntPtr after,int x,int y,int cx,int cy,uint flags);
    [DllImport("dwmapi.dll")] static extern int DwmFlush();
    [DllImport("user32.dll")] static extern bool GetClientRect(IntPtr w,out Rect rect);
    [DllImport("user32.dll")] static extern bool ClientToScreen(IntPtr w,ref Point p);
    [DllImport("user32.dll")] static extern IntPtr WindowFromPoint(Point p);
    [DllImport("user32.dll")] static extern IntPtr GetDC(IntPtr w);
    [DllImport("user32.dll")] static extern int ReleaseDC(IntPtr w,IntPtr dc);
    [DllImport("user32.dll")] static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
    [DllImport("gdi32.dll")] static extern uint GetPixel(IntPtr dc,int x,int y);

    static readonly uint[] rgb={0xe02040,0x20e060,0x2040e0,0xe0c020,0xe020c0,0x20c0e0,
                              0x303030,0x909090,0xe0e0e0};
    public static string Signature = "";
    public static string Unavailable = "";
    static int Skip(string reason) {
        Unavailable = reason;
        return -2;
    }
    // NOMOVE | NOSIZE | NOACTIVATE | NOOWNERZORDER
    const uint layerOnly = 0x213;
    public static int Raises = 0;
    static IntPtr raised=IntPtr.Zero;
    public static void Restore(uint owner) {
        uint current;
        if (raised!=IntPtr.Zero && GetWindowThreadProcessId(raised,out current)!=0 && current==owner &&
            (!SetWindowPos(raised,new IntPtr(-2),0,0,0,0,layerOnly) || (GetWindowLong(raised,-20)&8)!=0))
            throw new InvalidOperationException("Unable to restore test window layer");
        raised=IntPtr.Zero;
    }
    public static int Sample(uint owner, bool temporaryTopmost) {
        Signature = "";
        Unavailable = "";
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
            if (windows!=1) return Skip(windows==0 ? "no-visible-owner" : "multiple-owner-windows");
            if (!GetClientRect(window,out r) || r.Right<100 || r.Bottom<100) return Skip("client-area");
            if (raised!=IntPtr.Zero && window!=raised) Restore(owner);
            if (temporaryTopmost && (GetWindowLong(window,-20)&8)==0) {
                uint current;
                if (GetWindowThreadProcessId(window,out current)==0 || current!=owner) return Skip("owner-changed");
                if (!SetWindowPos(window,new IntPtr(-1),0,0,0,0,layerOnly)) return Skip("raise-failed");
                raised=window;
                Raises++;
                if (DwmFlush()!=0) return Skip("composition-unavailable");
            }
            dc=GetDC(IntPtr.Zero);
            if (dc==IntPtr.Zero) return Skip("display-dc");
            int mask=0x1ff;
            string signature = r.Right + "x" + r.Bottom + "/";
            for (int i=0;i<9;i++) {
                Point p=new Point { X=r.Right*(i%3+1)/4, Y=r.Bottom*(i/3+1)/4 };
                uint pid;
                if (!ClientToScreen(window,ref p)) return Skip("coordinates");
                if (WindowFromPoint(p)!=window) return Skip("point-not-on-client");
                if (GetWindowThreadProcessId(window,out pid)==0 || pid!=owner) return Skip("owner-changed");
                uint pixel=GetPixel(dc,p.X,p.Y);
                if (pixel==0xffffffff) return Skip("pixel-unavailable");
                if (WindowFromPoint(p)!=window) return Skip("point-owner-changed");
                int hits=0x1ff;
                for (int phase=0;phase<9;phase++) {
                    uint wanted=rgb[(i+phase)%9];
                    for (int ch=0;ch<3;ch++) {
                        int a=(int)(pixel>>(8*ch))&255, b=(int)(wanted>>(16-8*ch))&255;
                        if (Math.Abs(a-b)>12) hits&=~(1<<phase);
                    }
                }
                mask &= hits;
                int match=Array.IndexOf(new int[]{1,2,4,8,16,32,64,128,256},hits);
                signature += match<0 ? "?" : ((i+match)%9).ToString();
            }
            Signature = signature;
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
$session = ([Guid]$record.instance).ToString('B')
$log = Join-Path (Split-Path -Parent ([IO.Path]::GetFullPath($Receipt))) ("wsx-native-" + $session + ".log")
if ($record.log -ne $log -or ((Get-Item -LiteralPath $log).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw 'Unexpected native log'
}
$owner = Get-Process -Id $record.pid
if ($owner.Path -ne $Executable -or $owner.StartTime.ToUniversalTime().ToFileTimeUtc().ToString() -ne
    $record.creation_filetime) { throw 'Native owner identity mismatch' }
$phases = switch ($Suite) { 'all' {0..5} 'kms' {0..2} 'wsi' {3..5} 'rgb30' {0,1,2,6,3,4,5} 'unorm16' {0,1,2,6,3,4,5} 'rgb4444' {0,1,2,6,3,4,5} 'rgb5551' {0,1,2,6,3,4,5} }
$marker = Join-Path $MarkerDirectory ("wsx-pattern-" + ([Guid]$record.instance).ToString('D'))
$observed = @()
$visible = @()
$unavailable = 0
$unavailableReasons = @{}
$mismatches = @{}
$samples = [Collections.Generic.List[object]]::new()
$presentTick = 0
$presentResource = 0
function Get-FirstPresent {
    # A KMS modeset can return while the host is still opening its first swapchain.
    $share = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
    $stream = [IO.File]::Open($log, [IO.FileMode]::Open, [IO.FileAccess]::Read, $share)
    try {
        $reader = [IO.StreamReader]::new($stream)
        try {
            $bound = $false
            while ($null -ne ($line = $reader.ReadLine())) {
                if ($line.StartsWith('WSX_NATIVE: SectionFS protocol-v2 session=')) {
                    if ($bound -or !$line.StartsWith("WSX_NATIVE: SectionFS protocol-v2 session=$session ")) {
                        throw 'Native log session mismatch'
                    }
                    $bound = $true
                }
                if ($bound -and $line -cmatch 'vkr: WSX_PRESENT_FRAME: resource=([1-9][0-9]*) result=0$') {
                    return [long]$Matches[1]
                }
            }
        } finally { $reader.Dispose() }
    } finally { $stream.Dispose() }
    return 0
}
function Read-PatternMarker {
    try {
        if ([IO.File]::Exists($marker)) {
            # The guest unlinks the marker on DrvFS when the pattern ends.
            # Never block that transition while polling the current phase.
            $share = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
            $stream = [IO.File]::Open($marker, [IO.FileMode]::Open, [IO.FileAccess]::Read, $share)
            try {
                $value = $stream.ReadByte()
                if ($value -ge 48 -and $value -le 54 -and $stream.ReadByte() -eq -1) {
                    return ($value - 48)
                }
            } finally {
                $stream.Dispose()
            }
        }
    } catch [IO.IOException] {}
    return -1
}
while (!$owner.HasExited -and $watch.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
    $expected = Read-PatternMarker
    if ($phases -contains $expected -and $visible -notcontains $expected) { $visible += $expected }
    if ($expected -ne $phases[$observed.Count]) {
        Start-Sleep -Milliseconds 35
        continue
    }
    $last = -1
    $markerTick = [Diagnostics.Stopwatch]::GetTimestamp()
    if (!$presentTick) {
        while (!$owner.HasExited -and $watch.Elapsed.TotalSeconds -lt $TimeoutSeconds -and
               (Read-PatternMarker) -eq $expected) {
            $presentResource = Get-FirstPresent
            if ($presentResource) {
                $presentTick = [Diagnostics.Stopwatch]::GetTimestamp()
                break
            }
            Start-Sleep -Milliseconds 10
        }
        if (!$presentTick) { break }
    }
    try {
        while (!$owner.HasExited -and $watch.Elapsed.TotalSeconds -lt $TimeoutSeconds -and
               (Read-PatternMarker) -eq $expected) {
            $begin = [Diagnostics.Stopwatch]::GetTimestamp()
            $phase = [WsxPattern]::Sample($owner.Id, $TemporaryTopmost.IsPresent)
            $end = [Diagnostics.Stopwatch]::GetTimestamp()
            if ((Read-PatternMarker) -ne $expected) { break }
            $samples.Add(@{expected=$expected; observed=$phase; marker=$markerTick; begin=$begin; end=$end})
            if ($phase -eq -2) {
                $unavailable++
                $reason = [WsxPattern]::Unavailable
                $unavailableReasons[$reason] = 1 + $unavailableReasons[$reason]
            } elseif ($phase -ne $expected) {
                $key = "$expected/" + [WsxPattern]::Signature
                $mismatches[$key] = 1 + $mismatches[$key]
            } elseif ($last -eq $expected) {
                $observed += $phase
                break
            }
            $last = $phase
            Start-Sleep -Milliseconds 35
        }
    } finally {
        [WsxPattern]::Restore($owner.Id)
    }
    if ($observed.Count -eq $phases.Count) { break }
}
$passed = $observed.Count -eq $phases.Count
@{instance=$record.instance; pid=$record.pid; creation_filetime=$record.creation_filetime;
  suite=$Suite; passed=$passed; patterns=$observed; markers=$visible; unavailable=$unavailable;
  mismatches=$mismatches; unavailable_reasons=$unavailableReasons; temporary_raises=[WsxPattern]::Raises;
  observer_sha256=$scriptDigest; first_present=$presentTick; first_resource=$presentResource;
  qpc_hz=[Diagnostics.Stopwatch]::Frequency; samples=$samples.ToArray();
  points_per_pattern=9; observations_per_pattern=2} | ConvertTo-Json -Depth 4 -Compress
if (!$passed) { exit 1 }
