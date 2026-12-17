# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Finding 51 on Windows: a worker that ends must leave no handle to itself.
# Starts the 8095 fixture (the build's module), kills 20 workers one at a
# time (heavy/kill, each waiting for its replacement), then lists the child's
# Thread handles and asks each one's thread whether it has exited. Prints
# PASS/FAIL lines; exits 1 on any FAIL. Runs as the fixture's own account, so
# it needs no elevation (DuplicateHandle with PROCESS_DUP_HANDLE).
#
#   pwsh -File test\rails\check\kill-handles.ps1 [-Kills 20] [-Installed]
param([int]$Kills = 20, [switch]$Installed)
$ErrorActionPreference = 'Continue'
. "$PSScriptRoot\fixture.ps1"

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class ModRbKillHandles {
    [DllImport("ntdll.dll")] static extern int NtQuerySystemInformation(int c, IntPtr b, int l, out int r);
    [DllImport("ntdll.dll")] static extern int NtQueryObject(IntPtr h, int c, IntPtr b, int l, out int r);
    [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(int a, bool i, int pid);
    [DllImport("kernel32.dll")] static extern bool DuplicateHandle(IntPtr sp, IntPtr sh, IntPtr tp, out IntPtr th, int a, bool i, int o);
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll")] static extern bool GetExitCodeThread(IntPtr h, out int c);
    const int LengthMismatch = unchecked((int)0xC0000004);
    const int StillActive = 259;

    // The type index of "Thread" (OBJECT_TYPES_INFORMATION: entries of 0x68
    // bytes, TypeName first, TypeIndex at 0x5A, each followed by its name).
    static int ThreadType() {
        int len = 1 << 16, ret, st; IntPtr b;
        while (true) { b = Marshal.AllocHGlobal(len); st = NtQueryObject(IntPtr.Zero, 3, b, len, out ret);
            if (st != LengthMismatch) break; Marshal.FreeHGlobal(b); len *= 2; }
        try {
            if (st != 0) throw new Exception("NtQueryObject 0x" + st.ToString("X8"));
            int n = Marshal.ReadInt32(b); long p = b.ToInt64() + 8;
            for (int i = 0; i < n; i++) {
                int nl = (ushort)Marshal.ReadInt16((IntPtr)p), nm = (ushort)Marshal.ReadInt16((IntPtr)(p + 2));
                if (Marshal.PtrToStringUni(Marshal.ReadIntPtr((IntPtr)(p + 8)), nl / 2) == "Thread")
                    return Marshal.ReadByte((IntPtr)(p + 0x5A));
                p += 0x68 + ((nm + 7) & ~7);
            }
            throw new Exception("no Thread type");
        } finally { Marshal.FreeHGlobal(b); }
    }

    // [Thread handles, of them to threads that have exited] for pid
    // (SYSTEM_HANDLE_INFORMATION_EX entries of 40 bytes: pid at 8, handle at
    // 16, type at 30).
    public static int[] Count(int pid) {
        int type = ThreadType(), len = 1 << 24, ret, st; IntPtr b;
        while (true) { b = Marshal.AllocHGlobal(len); st = NtQuerySystemInformation(64, b, len, out ret);
            if (st != LengthMismatch) break; Marshal.FreeHGlobal(b); len = Math.Max(len * 2, ret + (1 << 20)); }
        var hs = new List<long>();
        try {
            if (st != 0) throw new Exception("NtQuerySystemInformation 0x" + st.ToString("X8"));
            long n = Marshal.ReadInt64(b), p = b.ToInt64() + 16;
            for (long i = 0; i < n; i++, p += 40)
                if (Marshal.ReadInt64((IntPtr)(p + 8)) == pid && (ushort)Marshal.ReadInt16((IntPtr)(p + 30)) == type)
                    hs.Add(Marshal.ReadInt64((IntPtr)(p + 16)));
        } finally { Marshal.FreeHGlobal(b); }
        IntPtr proc = OpenProcess(0x40, false, pid); // PROCESS_DUP_HANDLE
        if (proc == IntPtr.Zero) throw new Exception("OpenProcess " + Marshal.GetLastWin32Error());
        int dead = 0;
        try {
            foreach (long h in hs) {
                IntPtr d; int code;
                // THREAD_QUERY_LIMITED_INFORMATION
                if (!DuplicateHandle(proc, (IntPtr)h, GetCurrentProcess(), out d, 0x800, false, 0)) continue;
                if (GetExitCodeThread(d, out code) && code != StillActive) dead++;
                CloseHandle(d);
            }
        } finally { CloseHandle(proc); }
        return new int[] { hs.Count, dead };
    }
}
'@

$fails = 0
function Write-Verdict([bool]$ok, [string]$text) {
    if (-not $ok) { $script:fails++ }
    "$(if ($ok) { 'PASS' } else { 'FAIL' }) $text"
}
function Get-Replacements([long]$Off) { ([regex]::Matches((Read-FixtureLog $Off), 'started a replacement for worker')).Count }

$mod = if ($Installed) { 'C:\opt\httpd\current\modules\mod_rb.so' } else { "$FxRoot\build\mod_rb.so" }
"module $((Get-FileHash $mod).Hash.Substring(0, 16))"
Stop-Fixture
$p = Start-Fixture -Defines $(if ($Installed) { @('INSTALLED') } else { @() })
if (-not $p) { Write-Verdict $false 'the fixture did not start'; exit 1 }
try {
    $child = [int](Get-CimInstance Win32_Process -Filter "Name='httpd.exe' AND ParentProcessId=$($p.Id)" | Select-Object -First 1).ProcessId
    foreach ($i in 1..5) { $null = Get-FixtureStatus '/rbtest/' }
    $before = [ModRbKillHandles]::Count($child)
    $off = Get-FixtureLogSize
    $codes = @()
    foreach ($i in 1..$Kills) {
        $codes += Get-FixtureStatus '/rbtest/heavy/kill' 15
        $sw = [Diagnostics.Stopwatch]::StartNew()
        while ((Get-Replacements $off) -lt $i -and $sw.Elapsed.TotalSeconds -lt 30) { Start-Sleep -Milliseconds 250 }
    }
    $replaced = Get-Replacements $off
    Start-Sleep 5
    $after = [ModRbKillHandles]::Count($child)
    $answers = ($codes | Group-Object | ForEach-Object { "$($_.Name) x$($_.Count)" }) -join ', '
    Write-Verdict ($replaced -eq $Kills -and @($codes | Where-Object { $_ -ne 500 }).Count -eq 0) "$Kills kills: answers $answers, $replaced workers replaced"
    Write-Verdict ($after[1] -eq 0) "handles to dead threads after the kills: $($after[1]) (before: $($before[1])); Thread handles $($before[0]) -> $($after[0])"
} finally {
    Stop-Fixture
}
exit $(if ($fails) { 1 } else { 0 })
