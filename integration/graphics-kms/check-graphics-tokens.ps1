# SPDX-License-Identifier: MIT
# Read only the caller and the two long-lived children of one admitted desktop.
param(
    [Parameter(Mandatory=$true,ParameterSetName='Preflight')][switch]$Preflight,
    [Parameter(Mandatory=$true,ParameterSetName='Desktop')][string]$Directory,
    [Parameter(Mandatory=$true,ParameterSetName='Desktop')][string]$Executable
)
$ErrorActionPreference = 'Stop'
$hash = (Get-FileHash -Algorithm SHA256 -LiteralPath $PSCommandPath).Hash.ToLowerInvariant()
Add-Type @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Security.Principal;
using System.Text;
public sealed class WsxToken {
    [DllImport("kernel32.dll", SetLastError=true)] static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll", SetLastError=true)] static extern bool GetProcessTimes(IntPtr process, out long start, out long end, out long kernel, out long user);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool QueryFullProcessImageName(IntPtr process, uint flags, StringBuilder path, ref int size);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool GetTokenInformation(IntPtr token, int kind, IntPtr buf, int size, out int needed);
    public int pid, elevation_type;
    public string creation_filetime, integrity;
    public bool elevated, administrators, hyperv_administrators, same_user;
    public bool standard { get { return same_user && !elevated && elevation_type==1 &&
        integrity=="S-1-16-8192" && !administrators && !hyperv_administrators; } }
    static void Check(bool ok) { if(!ok) throw new Win32Exception(Marshal.GetLastWin32Error()); }
    static void Read(IntPtr token, int kind, Action<IntPtr,int> inspect) {
        int size=(kind==18 || kind==20) ? 4 : 4096,used;
        while(true) {
            IntPtr buf=Marshal.AllocHGlobal(size);
            try {
                if(GetTokenInformation(token,kind,buf,size,out used)) {
                    if(used<4 || used>size) throw new InvalidOperationException("Invalid token response");
                    inspect(buf,used);
                    return;
                }
                int error=Marshal.GetLastWin32Error();
                if(error!=122 || used<=size || used>1048576) throw new Win32Exception(error);
                size=used;
            } finally { Marshal.FreeHGlobal(buf); }
        }
    }
    static string Sid(IntPtr p) { return new SecurityIdentifier(Marshal.ReadIntPtr(p)).Value; }
    public static WsxToken Observe(int id, string created, string expected) {
        IntPtr process=OpenProcess(0x1000,false,id),token=IntPtr.Zero;
        Check(process!=IntPtr.Zero);
        try {
            long start,end,k,u;
            Check(GetProcessTimes(process,out start,out end,out k,out u));
            int size=32768;
            var path=new StringBuilder(size);
            Check(QueryFullProcessImageName(process,0,path,ref size));
            if(end!=0 || (!String.IsNullOrEmpty(expected) && (start.ToString()!=created ||
               !String.Equals(path.ToString(),expected,StringComparison.OrdinalIgnoreCase))))
                throw new InvalidOperationException("Unexpected graphics process identity");
            Check(OpenProcessToken(process,8,out token));
            var r=new WsxToken {pid=id,creation_filetime=start.ToString()};
            using(var self=WindowsIdentity.GetCurrent()) {
                Read(token,1,(p,n)=>r.same_user=Sid(p)==self.User.Value);
            }
            Read(token,18,(p,n)=>r.elevation_type=Marshal.ReadInt32(p));
            Read(token,20,(p,n)=>r.elevated=Marshal.ReadInt32(p)!=0);
            Read(token,25,(p,n)=>r.integrity=Sid(p));
            // TokenGroups includes deny-only SIDs on a filtered administrator token.
            Read(token,2,(p,n)=>{
                int count=Marshal.ReadInt32(p), step=2*IntPtr.Size;
                if(count<0 || count>(n-IntPtr.Size)/step) throw new InvalidOperationException("Invalid token groups");
                for(int i=0;i<count;i++) {
                    string sid=Sid(IntPtr.Add(p,IntPtr.Size+i*step));
                    r.administrators |= sid=="S-1-5-32-544";
                    r.hyperv_administrators |= sid=="S-1-5-32-578";
                }
            });
            Check(GetProcessTimes(process,out start,out end,out k,out u));
            if(end!=0) throw new InvalidOperationException("Process exited during token check");
            return r;
        } finally {
            if(token!=IntPtr.Zero) CloseHandle(token);
            CloseHandle(process);
        }
    }
}
'@
$caller = [WsxToken]::Observe($PID,$null,$null)
$report = [ordered]@{observer_sha256=$hash; caller=$caller}
$ok = $caller.standard
if (!$Preflight) {
    $native = Get-Content -Raw -LiteralPath (Join-Path $Directory 'native.json') | ConvertFrom-Json
    $guest = Get-Content -Raw -LiteralPath (Join-Path $Directory 'session-pid.json') | ConvertFrom-Json
    if (!$native.instance -or ([Guid]$native.instance) -eq [Guid]::Empty -or
        $native.instance -ne $guest.instance -or $native.pid -eq $guest.pid -or
        [IO.Path]::GetFileName($Executable) -ne 'wsx-native-host.exe' -or $native.executable -ne $Executable) {
        throw 'Mismatched graphics process receipts'
    }
    $report.instance = $native.instance
    $report.native = [WsxToken]::Observe($native.pid,$native.creation_filetime,$Executable)
    $report.session = [WsxToken]::Observe($guest.pid,$guest.creation_filetime,(Join-Path ([Environment]::SystemDirectory) 'wsl.exe'))
    $ok = $ok -and $report.native.standard -and $report.session.standard
}
$report | ConvertTo-Json -Depth 4 -Compress
if (!$ok) {
    [Console]::Error.WriteLine('Standard token check failed. Use a standard Windows test account without Hyper-V management rights.')
    exit 1
}
