# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Count a process's open handles by object type (Thread, Event, Semaphore,
# File, ...), to tell a cache from a leak when a process's handle count grows:
# a type that levels off is a pool or cache, one that keeps growing is a leak,
# and the type says whose (File = sockets and files, Semaphore = condition
# variables, Event = mpm_winnt's connection contexts, Thread handles growing
# while the thread count stays flat = handles not closed).
#
#   pwsh -File test\rails\check\handletypes.ps1 -Service httpd,myapp
#   pwsh -File test\rails\check\handletypes.ps1 1234 5678
#
# -Service takes Windows service names and reports each one's httpd child
# process (the process whose parent is the service's process; the parent too
# with -Parent). Read-only and needs no elevation: it reads the system handle
# table (NtQuerySystemInformation, SystemExtendedHandleInformation) and the
# type names (NtQueryObject, ObjectTypesInformation); it opens no process and
# no handle. 64-bit only. One line per process:
#   <label> pid <n>: <total> handles: <Type> <count>, ... (largest first)
[CmdletBinding(PositionalBinding = $false)]
param(
    [string[]]$Service = @(),
    [switch]$Parent,
    [Parameter(ValueFromRemainingArguments)][int[]]$ProcessId = @()
)
$ErrorActionPreference = 'Stop'
if ([IntPtr]::Size -ne 8) { throw 'handletypes.ps1 needs 64-bit PowerShell' }

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class ModRbHandleTypes {
    [DllImport("ntdll.dll")]
    static extern int NtQuerySystemInformation(int cls, IntPtr buf, int len,
                                               out int ret);
    [DllImport("ntdll.dll")]
    static extern int NtQueryObject(IntPtr h, int cls, IntPtr buf, int len,
                                    out int ret);
    const int LengthMismatch = unchecked((int)0xC0000004);

    // OBJECT_TYPES_INFORMATION: a ULONG count, then OBJECT_TYPE_INFORMATION
    // entries (0x68 bytes, TypeName first, TypeIndex at 0x5A), each followed
    // by its name buffer, aligned to 8.
    public static Dictionary<int, string> Types() {
        int len = 1 << 16, ret, st;
        IntPtr b;
        while (true) {
            b = Marshal.AllocHGlobal(len);
            st = NtQueryObject(IntPtr.Zero, 3, b, len, out ret);
            if (st != LengthMismatch) break;
            Marshal.FreeHGlobal(b);
            len *= 2;
        }
        try {
            if (st != 0) throw new Exception("NtQueryObject 0x" + st.ToString("X8"));
            var d = new Dictionary<int, string>();
            int n = Marshal.ReadInt32(b);
            long p = b.ToInt64() + IntPtr.Size;
            for (int i = 0; i < n; i++) {
                int nameLen = (ushort)Marshal.ReadInt16((IntPtr)p);
                int nameMax = (ushort)Marshal.ReadInt16((IntPtr)(p + 2));
                IntPtr name = Marshal.ReadIntPtr((IntPtr)(p + 8));
                d[Marshal.ReadByte((IntPtr)(p + 0x5A))] =
                    Marshal.PtrToStringUni(name, nameLen / 2);
                p += 0x68 + ((nameMax + 7) & ~7);
            }
            return d;
        } finally {
            Marshal.FreeHGlobal(b);
        }
    }

    // SYSTEM_HANDLE_INFORMATION_EX: two ULONG_PTRs (count, reserved), then
    // 40-byte entries: Object, UniqueProcessId at 8, ObjectTypeIndex at 30.
    public static Dictionary<long, Dictionary<int, int>> Counts() {
        int len = 1 << 24, ret, st;
        IntPtr b;
        while (true) {
            b = Marshal.AllocHGlobal(len);
            st = NtQuerySystemInformation(64, b, len, out ret);
            if (st != LengthMismatch) break;
            Marshal.FreeHGlobal(b);
            len = Math.Max(len * 2, ret + (1 << 20));
        }
        try {
            if (st != 0) throw new Exception("NtQuerySystemInformation 0x" + st.ToString("X8"));
            var res = new Dictionary<long, Dictionary<int, int>>();
            long n = Marshal.ReadInt64(b);
            long p = b.ToInt64() + 16;
            for (long i = 0; i < n; i++, p += 40) {
                long pid = Marshal.ReadInt64((IntPtr)(p + 8));
                int type = (ushort)Marshal.ReadInt16((IntPtr)(p + 30));
                Dictionary<int, int> m;
                if (!res.TryGetValue(pid, out m)) {
                    m = new Dictionary<int, int>();
                    res[pid] = m;
                }
                int c;
                m.TryGetValue(type, out c);
                m[type] = c + 1;
            }
            return res;
        } finally {
            Marshal.FreeHGlobal(b);
        }
    }
}
'@

# The processes to report, as (label, pid).
$targets = @()
# pwsh -File passes "a,b" as one string, so split it here.
foreach ($name in ($Service -split ',' | Where-Object { $_ })) {
    $svc = Get-CimInstance Win32_Service -Filter "Name='$name'"
    if (-not $svc -or -not $svc.ProcessId) {
        $targets += [pscustomobject]@{ Label = "$name"; Pid = 0 }
        continue
    }
    if ($Parent) {
        $targets += [pscustomobject]@{ Label = "$name parent"; Pid = [int]$svc.ProcessId }
    }
    $kids = @(Get-CimInstance Win32_Process -Filter "ParentProcessId=$($svc.ProcessId)" |
        Where-Object Name -eq 'httpd.exe')
    if ($kids.Count -eq 0) {
        $targets += [pscustomobject]@{ Label = "$name child"; Pid = 0 }
    }
    foreach ($k in $kids) {
        $targets += [pscustomobject]@{ Label = "$name child"; Pid = [int]$k.ProcessId }
    }
}
foreach ($id in $ProcessId) {
    $targets += [pscustomobject]@{ Label = 'process'; Pid = $id }
}
if ($targets.Count -eq 0) { throw 'give -Service names or process ids' }

$types = [ModRbHandleTypes]::Types()
$counts = [ModRbHandleTypes]::Counts()
foreach ($t in $targets) {
    if ($t.Pid -eq 0) { "$($t.Label): not running"; continue }
    $m = $counts[[long]$t.Pid]
    if (-not $m) { "$($t.Label) pid $($t.Pid): no handles visible"; continue }
    $total = ($m.Values | Measure-Object -Sum).Sum
    $parts = $m.GetEnumerator() | Sort-Object @{ e = 'Value'; Descending = $true }, @{ e = { $types[$_.Key] } } |
        ForEach-Object {
            $n = $types[$_.Key]
            if (-not $n) { $n = "type$($_.Key)" }
            "$n $($_.Value)"
        }
    "$($t.Label) pid $($t.Pid): $total handles: $($parts -join ', ')"
}
