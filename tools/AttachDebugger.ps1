# SPDX-License-Identifier: MIT
<#
.SYNOPSIS
    Non-invasive live thread, CPU-delta, and call-stack debugger for NFS14.exe.
.DESCRIPTION
    Attaches to a running Need for Speed Rivals (NFS14.exe) process using read-only
    Win32 thread/module inspection (without DebugActiveProcess, avoiding anti-debug
    interference) and prints per-thread CPU usage, RIP, registers, and stack frames.
#>
param(
    [int]$SampleMs = 500
)

$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @"
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;

public static class RuLiveDebugger {
    private const uint TH32CS_SNAPTHREAD   = 0x00000004;
    private const uint TH32CS_SNAPMODULE   = 0x00000008;
    private const uint TH32CS_SNAPMODULE32 = 0x00000010;
    private const uint PROCESS_QUERY_INFORMATION = 0x0400;
    private const uint PROCESS_VM_READ           = 0x0010;
    private const uint THREAD_SUSPEND_RESUME     = 0x0002;
    private const uint THREAD_GET_CONTEXT        = 0x0008;
    private const uint THREAD_QUERY_INFORMATION  = 0x0040;
    private const uint CONTEXT_FULL              = 0x0010000B;

    [StructLayout(LayoutKind.Sequential)]
    private struct THREADENTRY32 {
        public uint dwSize, cntUsage, th32ThreadID, th32OwnerProcessID;
        public int tpBasePri, tpDeltaPri;
        public uint dwFlags;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct MODULEENTRY32W {
        public uint dwSize, th32ModuleID, th32ProcessID, GlblcntUsage, ProccntUsage;
        public IntPtr modBaseAddr;
        public uint modBaseSize;
        public IntPtr hModule;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string szModule;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string szExePath;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct FILETIME { public uint Low, High; }

    [StructLayout(LayoutKind.Sequential, Pack = 16)]
    private struct CONTEXT64 {
        public ulong P1Home, P2Home, P3Home, P4Home, P5Home, P6Home;
        public uint ContextFlags, MxCsr;
        public ushort SegCs, SegDs, SegEs, SegFs, SegGs, SegSs;
        public uint EFlags;
        public ulong Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
        public ulong Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8, R9, R10, R11, R12, R13, R14, R15, Rip;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 512 + 26 * 16 + 48)]
        public byte[] Tail;
    }

    [DllImport("kernel32.dll", SetLastError = true)] private static extern IntPtr CreateToolhelp32Snapshot(uint flags, uint pid);
    [DllImport("kernel32.dll", SetLastError = true)] private static extern bool Thread32First(IntPtr snap, ref THREADENTRY32 te);
    [DllImport("kernel32.dll", SetLastError = true)] private static extern bool Thread32Next(IntPtr snap, ref THREADENTRY32 te);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)] private static extern bool Module32FirstW(IntPtr snap, ref MODULEENTRY32W me);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)] private static extern bool Module32NextW(IntPtr snap, ref MODULEENTRY32W me);
    [DllImport("kernel32.dll", SetLastError = true)] private static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
    [DllImport("kernel32.dll", SetLastError = true)] private static extern IntPtr OpenThread(uint access, bool inherit, uint tid);
    [DllImport("kernel32.dll", SetLastError = true)] private static extern uint SuspendThread(IntPtr ht);
    [DllImport("kernel32.dll", SetLastError = true)] private static extern uint ResumeThread(IntPtr ht);
    [DllImport("kernel32.dll", SetLastError = true)] private static extern bool GetThreadTimes(IntPtr ht, out FILETIME ct, out FILETIME et, out FILETIME kt, out FILETIME ut);
    [DllImport("kernel32.dll", SetLastError = true)] private static extern bool ReadProcessMemory(IntPtr hp, IntPtr addr, byte[] buf, int size, out IntPtr read);
    [DllImport("kernel32.dll", SetLastError = true)] private static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll", EntryPoint = "GetThreadContext", SetLastError = true)] private static extern bool GetThreadContextRaw(IntPtr ht, IntPtr ctxPtr);

    private static ulong ToU64(FILETIME ft) { return ((ulong)ft.High << 32) | ft.Low; }

    public static void Inspect(uint pid, int sampleMs) {
        IntPtr hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, false, pid);
        if (hProc == IntPtr.Zero) { Console.WriteLine("Failed to open NFS14.exe PID " + pid); return; }

        var mods = new List<Tuple<ulong, ulong, string>>();
        IntPtr mSnap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (mSnap != new IntPtr(-1)) {
            var me = new MODULEENTRY32W { dwSize = (uint)Marshal.SizeOf(typeof(MODULEENTRY32W)) };
            if (Module32FirstW(mSnap, ref me)) {
                do {
                    ulong b = (ulong)me.modBaseAddr.ToInt64();
                    mods.Add(Tuple.Create(b, b + me.modBaseSize, me.szModule));
                } while (Module32NextW(mSnap, ref me));
            }
            CloseHandle(mSnap);
        }

        var tids = new List<uint>();
        IntPtr tSnap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (tSnap != new IntPtr(-1)) {
            var te = new THREADENTRY32 { dwSize = (uint)Marshal.SizeOf(typeof(THREADENTRY32)) };
            if (Thread32First(tSnap, ref te)) {
                do { if (te.th32OwnerProcessID == pid) tids.Add(te.th32ThreadID); } while (Thread32Next(tSnap, ref te));
            }
            CloseHandle(tSnap);
        }

        var cpu0 = new Dictionary<uint, Tuple<ulong, ulong>>();
        foreach (uint tid in tids) {
            IntPtr ht = OpenThread(THREAD_QUERY_INFORMATION, false, tid);
            if (ht != IntPtr.Zero) {
                FILETIME ct, et, kt, ut;
                if (GetThreadTimes(ht, out ct, out et, out kt, out ut)) cpu0[tid] = Tuple.Create(ToU64(kt), ToU64(ut));
                CloseHandle(ht);
            }
        }

        System.Threading.Thread.Sleep(sampleMs);
        Console.WriteLine("=== Rivals-Unleashed Live Debugger: PID=" + pid + " Threads=" + tids.Count + " ===");

        Func<ulong, string> fmt = (addr) => {
            foreach (var m in mods) {
                if (addr >= m.Item1 && addr < m.Item2) {
                    return m.Item3.Equals("NFS14.exe", StringComparison.OrdinalIgnoreCase)
                        ? string.Format("NFS14.exe!0x{0:X}", addr)
                        : string.Format("{0}+0x{1:X}", m.Item3, addr - m.Item1);
                }
            }
            return string.Format("0x{0:X}", addr);
        };

        int ctxSz = Marshal.SizeOf(typeof(CONTEXT64));
        IntPtr rawMem = Marshal.AllocHGlobal(ctxSz + 16);
        IntPtr alignedCtx = new IntPtr((rawMem.ToInt64() + 15L) & ~15L);

        try {
            foreach (uint tid in tids) {
                IntPtr ht = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, false, tid);
                if (ht == IntPtr.Zero) continue;
                FILETIME ct, et, kt, ut;
                GetThreadTimes(ht, out ct, out et, out kt, out ut);
                ulong k2 = ToU64(kt), u2 = ToU64(ut);
                ulong k1 = cpu0.ContainsKey(tid) ? cpu0[tid].Item1 : k2;
                ulong u1 = cpu0.ContainsKey(tid) ? cpu0[tid].Item2 : u2;
                double dk = (k2 >= k1 ? k2 - k1 : 0) / 10000.0;
                double du = (u2 >= u1 ? u2 - u1 : 0) / 10000.0;

                SuspendThread(ht);
                var ctx = new CONTEXT64 { ContextFlags = CONTEXT_FULL, Tail = new byte[512 + 26 * 16 + 48] };
                Marshal.StructureToPtr(ctx, alignedCtx, false);
                bool ok = GetThreadContextRaw(ht, alignedCtx);
                if (ok) ctx = (CONTEXT64)Marshal.PtrToStructure(alignedCtx, typeof(CONTEXT64));
                byte[] stack = new byte[0x1000];
                IntPtr nRead = IntPtr.Zero;
                if (ok && ctx.Rsp != 0) ReadProcessMemory(hProc, new IntPtr((long)ctx.Rsp), stack, stack.Length, out nRead);
                ResumeThread(ht);
                CloseHandle(ht);

                if (!ok) continue;
                var frames = new List<string>();
                for (int off = 0; off + 8 <= nRead.ToInt32() && frames.Count < 8; off += 8) {
                    ulong v = BitConverter.ToUInt64(stack, off);
                    foreach (var m in mods) {
                        if (v >= m.Item1 && v < m.Item2) {
                            if (m.Item3.Equals("NFS14.exe", StringComparison.OrdinalIgnoreCase) && (v < 0x140001000UL || v >= 0x1413A961CUL)) break;
                            string s = fmt(v);
                            if (frames.Count == 0 || frames[frames.Count - 1] != s) frames.Add(s);
                            break;
                        }
                    }
                }
                if (dk + du >= 1.0 || frames.Exists(f => f.StartsWith("NFS14") || f.StartsWith("dinput8", StringComparison.OrdinalIgnoreCase))) {
                    Console.WriteLine(string.Format("[TID {0,5}] CPU=(U:{1,5:F1}ms K:{2,5:F1}ms) RIP={3} Stack={4}",
                        tid, du, dk, fmt(ctx.Rip), string.Join(" -> ", frames)));
                }
            }
        } finally {
            Marshal.FreeHGlobal(rawMem);
            CloseHandle(hProc);
        }
    }
}
"@

$proc = Get-Process -Name NFS14 -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $proc) {
    Write-Host "NFS14.exe is not currently running." -ForegroundColor Yellow
    exit 1
}
[RuLiveDebugger]::Inspect([uint32]$proc.Id, $SampleMs)
