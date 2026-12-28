# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Finding 51's reader: how many Thread handles a process holds, and how many
# of them belong to threads that have exited. Dot-sourced by kill-handles.ps1
# ([ModRbKillHandles]::Count(pid)); with -ProcessId it prints the two numbers,
# "HANDLES DEAD" (test/host/rows.rb). Runs as the process's own account, so it
# needs no elevation.
#
#   pwsh -File test\rails\check\thread-handles.ps1 -ProcessId PID
param([int]$ProcessId = 0)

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

if ($ProcessId) {
    $c = [ModRbKillHandles]::Count($ProcessId)
    "$($c[0]) $($c[1])"
}
