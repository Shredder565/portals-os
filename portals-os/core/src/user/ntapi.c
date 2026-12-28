/*
 * ntapi.c - the Nt* / Zw* / Rtl* functions of ntdll that programs and DLLs
 * import most (part of portals.dll): process, thread and system
 * information, virtual memory, waits and events, strings (UNICODE_STRING,
 * code page conversion), heaps, versions (Windows 11 23H2, build 22631),
 * NTSTATUS -> Win32 error codes, SLists, time fields, stack back traces,
 * and Rtl* names of the kernel32 synchronisation functions.
 * NTSTATUS values are returned as u32.
 */
#include "user.h"

typedef u32 NTSTATUS;
#define STATUS_SUCCESS              0x00000000u
#define STATUS_TIMEOUT              0x00000102u
#define STATUS_PENDING              0x00000103u
#define STATUS_BUFFER_OVERFLOW      0x80000005u
#define STATUS_UNSUCCESSFUL         0xC0000001u
#define STATUS_NOT_IMPLEMENTED      0xC0000002u
#define STATUS_INVALID_INFO_CLASS   0xC0000003u
#define STATUS_INFO_LENGTH_MISMATCH 0xC0000004u
#define STATUS_INVALID_HANDLE       0xC0000008u
#define STATUS_INVALID_PARAMETER    0xC000000Du
#define STATUS_NO_MEMORY            0xC0000017u
#define STATUS_CONFLICTING_ADDRESSES 0xC0000018u
#define STATUS_BUFFER_TOO_SMALL     0xC0000023u
#define STATUS_REVISION_MISMATCH    0xC0000059u
#define STATUS_PORT_NOT_SET         0xC0000353u
#define STATUS_MEMORY_NOT_ALLOCATED 0xC00000A0u
#define STATUS_SOME_NOT_MAPPED      0x00000107u
#define STATUS_INVALID_PAGE_PROTECTION 0xC0000045u

typedef struct { u16 Length, MaximumLength; PAD64(pad) wchar *Buffer; } USTR;
typedef struct { u16 Length, MaximumLength; PAD64(pad) char *Buffer; } ASTR;
#define CUR_PROCESS (~(uptr)0)
#define CUR_THREAD  (~(uptr)1)

/* kernel32 functions this file reuses (they are static in kernel32.c) */
typedef void (WINAPI *v1)(void *);
static void *k32(const char *n) { return find_export(find_dll("kernel32.dll"), n); }
#define K32(name, type) static type name##_p; if (!name##_p) name##_p = (type)k32(#name)

/* ==== status codes ======================================================== */
static const struct { u32 st, err; } st_map[] = {
    { 0x00000000, 0 }, { 0x00000102, 258 }, { 0x00000103, 997 }, { 0x80000005, 234 }, { 0x80000006, 18 },
    { 0x8000001A, 259 }, { 0x80000011, 170 }, { 0xC0000001, 31 }, { 0xC0000002, 1 }, { 0xC0000003, 87 },
    { 0xC0000004, 24 }, { 0xC0000005, 998 }, { 0xC0000008, 6 }, { 0xC000000D, 87 }, { 0xC000000F, 2 },
    { 0xC0000010, 1 }, { 0xC0000011, 38 }, { 0xC0000017, 8 }, { 0xC0000018, 487 }, { 0xC000001D, 1 },
    { 0xC0000022, 5 }, { 0xC0000023, 122 }, { 0xC0000024, 6 }, { 0xC0000030, 87 }, { 0xC0000033, 123 },
    { 0xC0000034, 2 }, { 0xC0000035, 183 }, { 0xC000003A, 3 }, { 0xC0000043, 32 }, { 0xC0000045, 87 },
    { 0xC0000056, 5 }, { 0xC0000059, 1150 }, { 0xC000007A, 127 }, { 0xC000007F, 112 }, { 0xC0000098, 1006 },
    { 0xC000009A, 1450 }, { 0xC00000A0, 487 }, { 0xC00000BA, 5 }, { 0xC00000BB, 50 }, { 0xC00000C3, 1450 },
    { 0xC00000D0, 1 }, { 0xC0000101, 145 }, { 0xC0000120, 995 }, { 0xC0000135, 126 }, { 0xC0000138, 182 },
    { 0xC0000139, 127 }, { 0xC0000142, 1114 }, { 0xC000014B, 109 }, { 0xC00000B5, 121 }, { 0xC0000121, 5 },
    { 0xC0000034, 2 }, { 0xC00000E3, 6 }, { 0xC0000353, 0x3D }, { 0xC0000225, 1168 }, { 0xC0000184, 4317 },
    { 0xC0000008, 6 }, { 0xC0000037, 6 }, { 0xC0000039, 161 }, { 0xC000003B, 161 }, { 0xC0000040, 8 },
    { 0xC0000044, 1453 }, { 0xC0000046, 288 }, { 0xC0000047, 298 }, { 0xC000004B, 1 }, { 0xC0000061, 1314 },
    { 0xC00000AB, 231 }, { 0xC00000AC, 231 }, { 0xC00000AD, 230 }, { 0xC00000AE, 231 }, { 0xC00000AF, 1 }, { 0xC00000B0, 233 },
    { 0xC00000B1, 232 }, { 0xC00000B2, 535 }, { 0xC00000B3, 536 }, { 0xC00000B4, 230 }, { 0xC000000E, 55 }, { 0x8000000D, 299 }, { 0xC0000019, 487 }, { 0xC000001F, 87 }, { 0xC0000021, 5 },
    { 0xC000002D, 487 }, { 0xC000004E, 87 }, { 0xC0000054, 33 }, { 0xC0000055, 33 }, { 0xC000007E, 158 }, { 0xC000007C, 1008 }, { 0xC0000103, 267 }, { 0xC00000A2, 19 }, { 0xC00000D4, 17 },
    { 0xC0000100, 203 }, { 0xC000012D, 1455 }, { 0xC0000185, 1117 }, { 0xC0000206, 1784 }, { 0xC0000275, 4390 }, { 0xC000010A, 5 }, { 0xC0000121, 5 }, { 0xC00000EF, 1 }, { 0xC00000F0, 87 }, { 0xC00000F1, 87 }, { 0xC00000F2, 87 }, { 0xC00000BF, 51 },
    { 0xC00000C9, 59 }, { 0xC00000CC, 67 }, { 0xC0000207, 1238 }, { 0xC0000236, 1225 }, { 0xC000020C, 64 }, { 0xC000020D, 64 }, { 0xC000023C, 1231 }, { 0xC000023D, 1232 }, { 0xC0000238, 1230 }, { 0xC0000141, 487 },
    { 0xC00002B5, 0 }, { 0xC0000409, 1282 }, { 0x40000000, 1 }, { 0xC000012F, 193 }, { 0xC0000130, 193 },
    { 0xC0000131, 193 }, { 0xC0000133, 1460 }, { 0xC00000FD, 1001 }, { 0xC0000194, 1131 },
};
u32 WINAPI RtlNtStatusToDosErrorNoTeb(NTSTATUS st)
{
    if (!st || (st & 0x20000000)) return st & 0xFFFF ? st : 0;   /* customer codes pass through */
    if ((st & 0xFFFF0000) == 0x80070000 || (st & 0xFFFF0000) == 0xC0070000) return st & 0xFFFF;   /* FACILITY_WIN32 */
    for (size_t i = 0; i < sizeof st_map / sizeof st_map[0]; i++) if (st_map[i].st == st) return st_map[i].err;
    return 317;                                            /* ERROR_MR_MID_NOT_FOUND */
}
#define TEB_LAST_STATUS(t) (*(u32 *)((t) + ON64(0x1250, 0xBF4)))
u32 WINAPI RtlNtStatusToDosError(NTSTATUS st) { TEB_LAST_STATUS(teb()) = st; return RtlNtStatusToDosErrorNoTeb(st); }
static NTSTATUS WINAPI RtlGetLastNtStatus(void) { return TEB_LAST_STATUS(teb()); }
static void WINAPI RtlSetLastWin32ErrorAndNtStatusFromNtStatus(NTSTATUS st) { TEB_LAST_ERROR(teb()) = RtlNtStatusToDosError(st); }

/* ==== process, thread and system information ================================== */
typedef struct { u32 ExitStatus; PAD64(pad) void *PebBaseAddress; uptr AffinityMask; s32 BasePriority; PAD64(pad2) uptr UniqueProcessId, InheritedFromUniqueProcessId; } PBI;
typedef struct { u32 ExitStatus; PAD64(pad) void *TebBaseAddress; uptr pid, tid; uptr AffinityMask; s32 Priority, BasePriority; } TBI;

static uptr cpu_mask(void) { u64 n = sys_proc_info(0); return n >= 8 * sizeof(uptr) ? ~(uptr)0 : ((uptr)1 << n) - 1; }

static NTSTATUS put_info(void *buf, u32 len, u32 *ret, const void *src, u32 n)
{
    if (ret) *ret = n;
    if (len < n) return STATUS_INFO_LENGTH_MISMATCH;
    memcpy(buf, src, n);
    return STATUS_SUCCESS;
}

static NTSTATUS image_name(void *buf, u32 len, u32 *ret, int win32)
{
    char p[300];
    if (win32) fmt_snprintf(p, sizeof p, "%s", cur->path);
    else fmt_snprintf(p, sizeof p, "\\Device\\HarddiskVolume1%s", cur->path[1] == ':' ? cur->path + 2 : cur->path);
    size_t n = utf8_to_utf16(p, strlen(p), NULL, 0);
    u32 need = (u32)(sizeof(USTR) + (n + 1) * 2);
    if (ret) *ret = need;
    if (len < need) return STATUS_INFO_LENGTH_MISMATCH;
    USTR *u = buf;
    u->Buffer = (wchar *)(u + 1);
    utf8_to_utf16(p, strlen(p), u->Buffer, n + 1);
    u->Buffer[n] = 0;
    u->Length = (u16)(n * 2); u->MaximumLength = (u16)(n * 2 + 2);
    return STATUS_SUCCESS;
}

int kproc_wow(khandle p);                                 /* kio.c */
NTSTATUS WINAPI NtQueryInformationProcess(uptr h, u32 cls, void *buf, u32 len, u32 *ret)
{
    int self = h == CUR_PROCESS || (u32)sys_get_id(h) == cur->pid;
    uptr zero = 0;
    switch (cls) {
    case 0: {                                              /* ProcessBasicInformation */
        PBI b;
        memset(&b, 0, sizeof b);
        b.ExitStatus = 0x103;
        b.AffinityMask = cpu_mask();
        b.BasePriority = 8;
        if (self) { b.PebBaseAddress = cur->peb; b.UniqueProcessId = cur->pid; }
        else {
            u32 code = 0x103;
            b.UniqueProcessId = sys_get_id(h);
            if (!b.UniqueProcessId) return STATUS_INVALID_HANDLE;
            if (sys_exit_code(h, &code) != ~0ull) b.ExitStatus = code;
        }
        return put_info(buf, len, ret, &b, sizeof b);
    }
    case 4: {                                              /* ProcessTimes: KERNEL_USER_TIMES */
        u64 t[4] = { filetime_now() - tick_ms() * 10000, 0, 0, 0 };
        return put_info(buf, len, ret, t, sizeof t);
    }
    case 7: return put_info(buf, len, ret, &zero, sizeof zero);      /* ProcessDebugPort: no debugger */
    case 12: case 29: case 33: case 20: {                  /* HardErrorMode, BreakOnTermination, IoPriority, HandleCount */
        u32 v = cls == 33 ? 2 : cls == 20 ? 16 : 0;
        return put_info(buf, len, ret, &v, 4);
    }
    case 24: { u32 s = 1; return put_info(buf, len, ret, &s, 4); }   /* ProcessSessionInformation */
    case 26: { const int is = kproc_wow((khandle)h); if (is < 0) return 0xC0000008u; uptr w = (uptr)is; return put_info(buf, len, ret, &w, sizeof w); }     /* ProcessWow64Information: the 32-bit PEB (here: not 0), 0 = a 64-bit program */
    case 27: return image_name(buf, len, ret, 0);          /* ProcessImageFileName */
    case 43: return image_name(buf, len, ret, 1);          /* ProcessImageFileNameWin32 */
    case 30: if (ret) *ret = sizeof(uptr); return STATUS_PORT_NOT_SET; /* ProcessDebugObjectHandle */
    case 31: { u32 f = 1; return put_info(buf, len, ret, &f, 4); }   /* ProcessDebugFlags: NoDebugInherit */
    case 34: { u32 f = 0x2 | 0x8 | 0x20; return put_info(buf, len, ret, &f, 4); }   /* ProcessExecuteFlags: NX on, permanent */
    case 36: { u32 c = (u32)(rdtsc_() ^ (rdtsc_() >> 17) ^ 0x5A17C0DEu); return put_info(buf, len, ret, &c, 4); }   /* ProcessCookie */
    }
    return STATUS_INVALID_INFO_CLASS;
}

NTSTATUS WINAPI NtSetInformationProcess(uptr h, u32 cls, void *buf, u32 len) { (void)h; (void)cls; (void)buf; (void)len; return STATUS_SUCCESS; }

NTSTATUS WINAPI NtQueryInformationThread(uptr h, u32 cls, void *buf, u32 len, u32 *ret)
{
    int self = h == CUR_THREAD || (u32)sys_get_id(h) == current_tid_u();
    switch (cls) {
    case 0: {                                              /* ThreadBasicInformation */
        TBI b;
        memset(&b, 0, sizeof b);
        b.ExitStatus = 0x103;
        b.pid = cur->pid;
        b.AffinityMask = cpu_mask();
        b.Priority = b.BasePriority = 8;
        if (self) { b.TebBaseAddress = teb(); b.tid = current_tid_u(); }
        else {
            u32 code = 0x103;
            b.tid = sys_get_id(h);
            if (!b.tid) return STATUS_INVALID_HANDLE;
            if (sys_exit_code(h, &code) != ~0ull) b.ExitStatus = code;
        }
        return put_info(buf, len, ret, &b, sizeof b);
    }
    case 9: {                                              /* ThreadQuerySetWin32StartAddress */
        uptr a = 0;
        return put_info(buf, len, ret, &a, sizeof a);
    }
    case 12: { u32 v = 1; return put_info(buf, len, ret, &v, 4); }   /* ThreadAmILastThread */
    case 17: { u8 v = 0; return put_info(buf, len, ret, &v, 1); }    /* ThreadHideFromDebugger */
    }
    return STATUS_INVALID_INFO_CLASS;
}
NTSTATUS WINAPI NtSetInformationThread(uptr h, u32 cls, void *buf, u32 len) { (void)h; (void)cls; (void)buf; (void)len; return STATUS_SUCCESS; }

typedef struct {
    u32 Reserved, TimerResolution, PageSize, NumberOfPhysicalPages, LowestPhysicalPageNumber, HighestPhysicalPageNumber,
        AllocationGranularity; PAD64(pad)
    uptr MinimumUserModeAddress, MaximumUserModeAddress, ActiveProcessorsAffinityMask;
    u8 NumberOfProcessors, pad2[sizeof(uptr) - 1];
} SBI;                                                     /* 64 bytes (44) */

NTSTATUS WINAPI NtQuerySystemInformation(u32 cls, void *buf, u32 len, u32 *ret)
{
    switch (cls) {
    case 0: {                                              /* SystemBasicInformation */
        SBI b;
        memset(&b, 0, sizeof b);
        b.TimerResolution = 10000; b.PageSize = 4096;
        b.NumberOfPhysicalPages = (u32)sys_proc_info(2);
        b.LowestPhysicalPageNumber = 1; b.HighestPhysicalPageNumber = b.NumberOfPhysicalPages;
        b.AllocationGranularity = 65536;
        b.MinimumUserModeAddress = 0x10000; b.MaximumUserModeAddress = ON64(0x7FFFFFFEFFFFull, 0x7FFEFFFFu);
        b.ActiveProcessorsAffinityMask = cpu_mask();
        b.NumberOfProcessors = (u8)sys_proc_info(0);
        return put_info(buf, len, ret, &b, sizeof b);
    }
    case 1: {                                              /* SystemProcessorInformation */
        u16 p[6] = { ON64(9, 0), 6, 0, 0, 0, 0 };          /* AMD64 (INTEL), level 6 */
        u32 a, b2, c, d;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b2), "=c"(c), "=d"(d) : "a"(1), "c"(0));
        p[1] = (u16)(((a >> 8) & 15) == 15 ? ((a >> 8) & 15) + ((a >> 20) & 0xFF) : (a >> 8) & 15);
        p[2] = (u16)((((a >> 4) & 15) | ((a >> 12) & 0xF0)) << 8 | (a & 15));
        u32 feat = d;
        u8 out[12];
        memcpy(out, p, 8);
        memcpy(out + 8, &feat, 4);
        return put_info(buf, len, ret, out, 12);
    }
    case 2: {                                              /* SystemPerformanceInformation (0x158 bytes) */
        u8 sp[0x158];
        memset(sp, 0, sizeof sp);
        *(u32 *)(sp + 0x2C) = (u32)sys_proc_info(3);     /* AvailablePages */
        *(u32 *)(sp + 0x30) = (u32)(sys_proc_info(2) - sys_proc_info(3));   /* CommittedPages */
        *(u32 *)(sp + 0x34) = (u32)sys_proc_info(2);     /* CommitLimit */
        return put_info(buf, len, ret, sp, sizeof sp);
    }
    case 3: {                                              /* SystemTimeOfDayInformation */
        u64 t[6];
        memset(t, 0, sizeof t);
        t[1] = filetime_now();
        t[0] = t[1] - tick_ms() * 10000;                   /* boot time */
        t[2] = *(volatile u32 *)0x7FFE0020 | (u64)*(volatile u32 *)0x7FFE0024 << 32;     /* time zone bias */
        return put_info(buf, len, ret, t, sizeof t);
    }
    case 8: {                                              /* SystemProcessorPerformanceInformation */
        u32 n = (u32)sys_proc_info(0), need = n * 48;
        if (ret) *ret = need;
        if (len < need) return STATUS_INFO_LENGTH_MISMATCH;
        memset(buf, 0, need);
        u64 up = tick_ms() * 10000, shared = sys_proc_info(4) * 10000 / (n ? n : 1);
        for (u32 i = 0; i < n; i++) {
            u64 idle = sys_proc_info(6, KA(i));           /* this processor's own idle time (ms) */
            idle = idle == (u64)-1 ? shared : idle * 10000;
            if (idle > up) idle = up;
            *(u64 *)((u8 *)buf + i * 48 + 0) = idle;       /* IdleTime */
            *(u64 *)((u8 *)buf + i * 48 + 8) = idle;       /* KernelTime (incl. idle) */
            *(u64 *)((u8 *)buf + i * 48 + 16) = up - idle; /* UserTime */
        }
        return STATUS_SUCCESS;
    }
    case 5: {                                              /* SystemProcessInformation: one entry per process, no thread array */
        kproc_info *k = proc_alloc(256 * sizeof *k);
        if (!k) return STATUS_INFO_LENGTH_MISMATCH;
        long long c = (long long)sys_proc_info(5, k, 256);
        int n = c < 0 ? 0 : c > 256 ? 256 : (int)c;
        u32 need = 0;
        enum { HEAD = ON64(0x100, 0xB8) };                 /* SYSTEM_PROCESS_INFORMATION */
        for (int i = 0; i < n; i++) need += HEAD + ((((u32)strlen(k[i].name) + 1) * 2 + 7) & ~7u);
        if (ret) *ret = need;
        if (len < need || !buf) { proc_free(k); return STATUS_INFO_LENGTH_MISMATCH; }
        memset(buf, 0, need);
        u8 *e = buf;
        u64 boot = filetime_now() - tick_ms() * 10000;
#define PTR_AT(a64, a32) (*(uptr *)(e + ON64(a64, a32)))
        for (int i = 0; i < n; i++) {
            u32 nl = (u32)strlen(k[i].name), size = HEAD + (((nl + 1) * 2 + 7) & ~7u);
            *(u32 *)(e + 0x00) = i == n - 1 ? 0 : size;    /* NextEntryOffset */
            *(u32 *)(e + 0x04) = 0;                        /* NumberOfThreads in the array that follows: none */
            *(u64 *)(e + 0x20) = boot + k[i].start_ms * 10000;   /* CreateTime */
            *(u64 *)(e + 0x28) = k[i].cpu_ms * 10000;      /* UserTime */
            wchar *nm = (wchar *)(e + HEAD);
            size_t wl = utf8_to_utf16(k[i].name, nl, nm, nl);
            *(u16 *)(e + 0x38) = (u16)(wl * 2); *(u16 *)(e + 0x3A) = (u16)(wl * 2 + 2); PTR_AT(0x40, 0x3C) = (uptr)nm;   /* ImageName */
            *(u32 *)(e + ON64(0x48, 0x40)) = k[i].prio;    /* BasePriority */
            PTR_AT(0x50, 0x44) = k[i].pid;                 /* UniqueProcessId */
            PTR_AT(0x58, 0x48) = k[i].parent_pid;          /* InheritedFromUniqueProcessId */
            *(u32 *)(e + ON64(0x60, 0x4C)) = (u32)k[i].handles;        /* HandleCount */
            PTR_AT(0x80, 0x5C) = (uptr)(k[i].commit_pages << 12);      /* VirtualSize */
            PTR_AT(0x90, 0x64) = (uptr)(k[i].ws_pages << 12);          /* PeakWorkingSetSize */
            PTR_AT(0x98, 0x68) = (uptr)(k[i].ws_pages << 12);          /* WorkingSetSize */
            PTR_AT(0xB8, 0x7C) = (uptr)(k[i].commit_pages << 12);      /* PagefileUsage */
            PTR_AT(0xC8, 0x84) = (uptr)(k[i].commit_pages << 12);      /* PrivatePageCount */
            e += size;
        }
        proc_free(k);
        return STATUS_SUCCESS;
    }
    case 35: { u8 kd[2] = { 0, 1 }; return put_info(buf, len, ret, kd, 2); }   /* SystemKernelDebuggerInformation */
    case 50: { uptr r = ON64(0xFFFF800000000000ull, 0x80000000u); return put_info(buf, len, ret, &r, sizeof r); }   /* SystemRangeStartInformation */
    case 103: { u32 ci[2] = { 8, 1 }; return put_info(buf, len, ret, ci, 8); }   /* SystemCodeIntegrityInformation */
    case 149: { u8 kd[3] = { 0, 1, 0 }; return put_info(buf, len, ret, kd, 3); }   /* SystemKernelDebuggerInformationEx */
    }
    if (ret) *ret = 0;
    return STATUS_INVALID_INFO_CLASS;
}
static NTSTATUS WINAPI NtQuerySystemInformationEx(u32 cls, void *in, u32 inlen, void *buf, u32 len, u32 *ret)
{
    (void)in; (void)inlen;
    return NtQuerySystemInformation(cls, buf, len, ret);
}

/* ==== virtual memory ========================================================== */
static int self_process(uptr h) { return h == CUR_PROCESS || (u32)sys_get_id(h) == cur->pid; }

NTSTATUS WINAPI NtAllocateVirtualMemory(uptr h, void **base, uptr zero_bits, uptr *size, u32 type, u32 prot)
{
    (void)zero_bits;
    if (!self_process(h)) return STATUS_INVALID_HANDLE;
    if (!base || !size || !*size) return STATUS_INVALID_PARAMETER;
    u64 want = (uptr)*base;
    u64 r = sys_vm_alloc(want, *size, type, prot);
    if (!r) return want ? STATUS_CONFLICTING_ADDRESSES : STATUS_NO_MEMORY;
    u64 end = (want + *size + 4095) & ~4095ull;
    if (want && !(type & 0x2000)) { *size = end - (want & ~4095ull); *base = (void *)(want & ~4095ull); }
    else { *size = want ? end - r : (*size + 4095) & ~4095ull; *base = (void *)r; }
    return STATUS_SUCCESS;
}
NTSTATUS WINAPI NtFreeVirtualMemory(uptr h, void **base, uptr *size, u32 type)
{
    if (!self_process(h)) return STATUS_INVALID_HANDLE;
    if (!base) return STATUS_INVALID_PARAMETER;
    u64 sz = size ? *size : 0;
    if (sys_vm_free(KA(*base), sz, type) == ~0ull) return STATUS_MEMORY_NOT_ALLOCATED;
    if (size && !*size) {
        u8 mbi[48];
        *size = 0;
        (void)mbi;
    }
    *base = (void *)((uptr)*base & ~4095ull);
    return STATUS_SUCCESS;
}
NTSTATUS WINAPI NtProtectVirtualMemory(uptr h, void **base, uptr *size, u32 prot, u32 *old)
{
    if (!self_process(h)) return STATUS_INVALID_HANDLE;
    if (!base || !size) return STATUS_INVALID_PARAMETER;
    u32 o = 0;
    if (sys_vm_protect(KA(*base), *size, prot, &o) == ~0ull) return STATUS_INVALID_PAGE_PROTECTION;
    if (old) *old = o;
    u64 b = (uptr)*base & ~4095ull, e = ((uptr)*base + *size + 4095) & ~4095ull;
    *base = (void *)b; *size = e - b;
    return STATUS_SUCCESS;
}
int mbi_out(const u64 *k, void *out);                      /* kernel32.c */
NTSTATUS WINAPI NtQueryVirtualMemory(uptr h, void *addr, u32 cls, void *buf, uptr len, uptr *ret)
{
    if (!self_process(h)) return STATUS_INVALID_HANDLE;
    if (cls != 0) return STATUS_INVALID_INFO_CLASS;        /* MemoryBasicInformation only */
    if (ret) *ret = ON64(48, 28);
    if (len < ON64(48, 28)) return STATUS_INFO_LENGTH_MISMATCH;
    u64 b[6];
    if (sys_vm_query(KA(addr), b) == ~0ull) return STATUS_INVALID_PARAMETER;
    mbi_out(b, buf);
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI NtFlushInstructionCache(uptr h, void *a, uptr n) { (void)h; (void)a; (void)n; return STATUS_SUCCESS; }
static NTSTATUS WINAPI NtLockVirtualMemory(uptr h, void **b, uptr *s, u32 t) { (void)h; (void)b; (void)s; (void)t; return STATUS_SUCCESS; }

/* ==== handles, waits, events ===================================================== */
NTSTATUS WINAPI NtClose(uptr h)
{
    if (h == 0x100 || h == 0x104 || h == 0x108 || h == 0x48454150 || h >= ~(uptr)1) return STATUS_SUCCESS;
    return sys_close(h) == ~0ull ? STATUS_INVALID_HANDLE : STATUS_SUCCESS;
}

/* NT timeouts: 100 ns units, negative = relative, positive = absolute (FILETIME), NULL = infinite */
static u32 nt_timeout_ms(const s64 *t)
{
    if (!t) return 0xFFFFFFFFu;
    s64 v = *t;
    if (v > 0) { u64 now = filetime_now(); v = (u64)v > now ? -(s64)((u64)v - now) : 0; }
    u64 ms = (u64)(-v + 9999) / 10000;
    return ms >= 0xFFFFFFFFull ? 0xFFFFFFFEu : (u32)ms;
}
static NTSTATUS wait_status(u64 r)
{
    if (r == 0xFFFFFFFFull) return STATUS_INVALID_HANDLE;
    if (r == 258) return STATUS_TIMEOUT;
    return (NTSTATUS)r;                                    /* WAIT_OBJECT_0 + i / WAIT_ABANDONED + i = STATUS_* */
}
NTSTATUS WINAPI NtWaitForSingleObject(uptr h, u8 alertable, const s64 *timeout)
{
    (void)alertable;
    proc_flush_stdout();
    u64 w = h;
    return wait_status(sys_wait(1, &w, 0, nt_timeout_ms(timeout)));
}
NTSTATUS WINAPI NtWaitForMultipleObjects(u32 n, const uptr *hs, u32 wait_type, u8 alertable, const s64 *timeout)
{
    (void)alertable;
    if (!n || n > 64) return STATUS_INVALID_PARAMETER;
    proc_flush_stdout();
    u64 w[64];
    for (u32 i = 0; i < n; i++) w[i] = hs[i];
    return wait_status(sys_wait(n, w, wait_type == 0, nt_timeout_ms(timeout)));   /* WaitAll = 0, WaitAny = 1 */
}
NTSTATUS WINAPI NtDelayExecution(u8 alertable, const s64 *interval)
{
    (void)alertable;
    proc_flush_stdout();
    u32 ms = nt_timeout_ms(interval);
    sys_sleep(ms);
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI NtYieldExecution(void) { sys_sleep(0); return STATUS_SUCCESS; }

static NTSTATUS WINAPI NtCreateEvent(uptr *h, u32 access, void *attr, u32 type, u8 initial)
{
    (void)access; (void)attr;
    u64 e = sys_create_event(type == 0, initial);          /* NotificationEvent = manual reset */
    if (!e) return STATUS_NO_MEMORY;
    *h = e;
    return STATUS_SUCCESS;
}
static NTSTATUS ev(u64 h, u64 op, s32 *prev) { if (prev) *prev = 0; return sys_event_op(h, op) == ~0ull ? STATUS_INVALID_HANDLE : 0; }
static NTSTATUS WINAPI NtSetEvent(uptr h, s32 *prev) { return ev(h, 0, prev); }
static NTSTATUS WINAPI NtResetEvent(uptr h, s32 *prev) { return ev(h, 1, prev); }
static NTSTATUS WINAPI NtClearEvent(uptr h) { return ev(h, 1, NULL); }
static NTSTATUS WINAPI NtPulseEvent(uptr h, s32 *prev) { return ev(h, 2, prev); }
static NTSTATUS WINAPI NtCreateMutant(uptr *h, u32 access, void *attr, u8 owned)
{
    (void)access; (void)attr;
    u64 m = sys_create_mutex(owned);
    if (!m) return STATUS_NO_MEMORY;
    *h = m;
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI NtReleaseMutant(uptr h, s32 *prev) { if (prev) *prev = 0; return sys_release_mutex(h) == ~0ull ? 0xC0000046u : 0; }
static NTSTATUS WINAPI NtCreateSemaphore(uptr *h, u32 access, void *attr, s32 initial, s32 max)
{
    (void)access; (void)attr;
    u64 s = sys_create_sem(KA(initial), KA(max));
    if (!s) return STATUS_INVALID_PARAMETER;
    *h = s;
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI NtReleaseSemaphore(uptr h, s32 n, s32 *prev) { return sys_release_sem(h, KA(n), prev) == ~0ull ? 0xC0000047u : 0; }
static NTSTATUS WINAPI NtDuplicateObject(uptr sp, uptr h, uptr dp, uptr *out, u32 access, u32 attr, u32 options)
{
    (void)access; (void)attr;
    u64 o = 0;
    if (h == 0x100 || h == 0x104 || h == 0x108) { if (out) *out = h; return 0; }
    if (sys_duplicate(sp, h, dp, &o, options) == ~0ull) return STATUS_INVALID_HANDLE;
    if (out) *out = o;
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI NtTerminateProcess(uptr h, NTSTATUS code)
{
    if (!h || h == CUR_PROCESS) { cur->exiting = 1; proc_flush_stdout(); sys_exit_process(code); }
    return sys_terminate(h, code) == ~0ull ? STATUS_INVALID_HANDLE : STATUS_SUCCESS;
}
void WINAPI thread_exit_current(u32 code);
static NTSTATUS WINAPI NtTerminateThread(uptr h, NTSTATUS code)
{
    if (!h || h == CUR_THREAD) sys_exit_thread(code);
    return sys_terminate(h, code) == ~0ull ? STATUS_INVALID_HANDLE : STATUS_SUCCESS;
}
static void WINAPI RtlExitUserThread(u32 code) { thread_exit_current(code); }
static void WINAPI RtlExitUserProcess(u32 code) { proc_exit((int)code); }
static NTSTATUS WINAPI NtQueryTimerResolution(u32 *mn, u32 *mx, u32 *cu) { *mn = 156250; *mx = 10000; *cu = 10000; return 0; }
static NTSTATUS WINAPI NtSetTimerResolution(u32 want, u8 set, u32 *cu) { (void)want; (void)set; *cu = 10000; return 0; }
static u32 WINAPI NtGetCurrentProcessorNumber(void) { return (u32)sys_proc_info(1); }
static u32 WINAPI NtGetTickCount(void) { return (u32)tick_ms(); }
static void *WINAPI NtCurrentTeb(void) { return teb(); }
static void *WINAPI RtlGetCurrentPeb(void) { return cur->peb; }
static NTSTATUS WINAPI NtQuerySystemTime(u64 *t) { *t = filetime_now(); return 0; }
static NTSTATUS WINAPI NtQueryPerformanceCounter(s64 *c, s64 *f) { if (c) *c = (s64)rdtsc_(); if (f) *f = (s64)g_tsc_hz; return 0; }
static int WINAPI RtlQueryPerformanceCounter(s64 *c) { *c = (s64)rdtsc_(); return 1; }
static int WINAPI RtlQueryPerformanceFrequency(s64 *f) { *f = (s64)g_tsc_hz; return 1; }

/* ==== strings ================================================================== */
void WINAPI RtlInitUnicodeString(USTR *u, const wchar *s)
{
    size_t n = s ? wcslen(s) : 0;
    if (n > 32766) n = 32766;
    u->Length = (u16)(n * 2);
    u->MaximumLength = s ? (u16)(n * 2 + 2) : 0;
    u->Buffer = (wchar *)s;
}
static NTSTATUS WINAPI RtlInitUnicodeStringEx(USTR *u, const wchar *s)
{
    if (s && wcslen(s) > 32766) return 0xC0000106u;        /* STATUS_NAME_TOO_LONG */
    RtlInitUnicodeString(u, s);
    return 0;
}
static void WINAPI RtlInitAnsiString(ASTR *a, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    if (n > 65534) n = 65534;
    a->Length = (u16)n; a->MaximumLength = s ? (u16)(n + 1) : 0; a->Buffer = (char *)s;
}
static int WINAPI RtlCreateUnicodeString(USTR *u, const wchar *s)
{
    size_t n = wcslen(s);
    u->Buffer = proc_alloc((n + 1) * 2);
    if (!u->Buffer) return 0;
    memcpy(u->Buffer, s, (n + 1) * 2);
    u->Length = (u16)(n * 2); u->MaximumLength = (u16)(n * 2 + 2);
    return 1;
}
static int WINAPI RtlCreateUnicodeStringFromAsciiz(USTR *u, const char *s)
{
    size_t n = strlen(s);
    u->Buffer = proc_alloc((n + 1) * 2);
    if (!u->Buffer) return 0;
    for (size_t i = 0; i <= n; i++) u->Buffer[i] = (u8)s[i];
    u->Length = (u16)(n * 2); u->MaximumLength = (u16)(n * 2 + 2);
    return 1;
}
static void WINAPI RtlFreeUnicodeString(USTR *u) { if (u && u->Buffer) { proc_free(u->Buffer); u->Buffer = NULL; u->Length = u->MaximumLength = 0; } }
static void WINAPI RtlFreeAnsiString(ASTR *a) { if (a && a->Buffer) { proc_free(a->Buffer); a->Buffer = NULL; a->Length = a->MaximumLength = 0; } }

int  cp_mb_to_wc(u32 cp, const char *s, int n, wchar *out, int outn, int strict);   /* k32x.c */
int  cp_wc_to_mb(u32 cp, const wchar *s, int n, char *out, int outn, const char *defc, int *used);
#define ACP PORTALS_ACP
#define OEMCP PORTALS_OEMCP

/* Convert as much as fits: returns bytes (or units) written; *all = everything fitted */
static u32 mb2wc_partial(u32 cp, const char *s, u32 n, wchar *out, u32 outn, int *all)
{
    int need = cp_mb_to_wc(cp, s, (int)n, NULL, 0, 0);
    *all = (u32)need <= outn;
    if (*all) return (u32)cp_mb_to_wc(cp, s, (int)n, out, (int)outn, 0);
    u32 k = 0, i = 0;
    while (i < n) {
        u32 len = 1;
        if (cp == 65001) { u8 c = (u8)s[i]; len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1; if (i + len > n) len = n - i; }
        int units = cp_mb_to_wc(cp, s + i, (int)len, NULL, 0, 0);
        if (k + (u32)units > outn) break;
        k += (u32)cp_mb_to_wc(cp, s + i, (int)len, out + k, (int)(outn - k), 0);
        i += len;
    }
    return k;
}
static u32 wc2mb_partial(u32 cp, const wchar *s, u32 n, char *out, u32 outn, int *all)
{
    int need = cp_wc_to_mb(cp, s, (int)n, NULL, 0, NULL, NULL);
    *all = (u32)need <= outn;
    if (*all) return (u32)cp_wc_to_mb(cp, s, (int)n, out, (int)outn, NULL, NULL);
    u32 k = 0;
    for (u32 i = 0; i < n; i++) {
        u32 len = (s[i] >= 0xD800 && s[i] <= 0xDBFF && i + 1 < n) ? 2 : 1;
        int b = cp_wc_to_mb(cp, s + i, (int)len, NULL, 0, NULL, NULL);
        if (k + (u32)b > outn) break;
        k += (u32)cp_wc_to_mb(cp, s + i, (int)len, out + k, (int)(outn - k), NULL, NULL);
        i += len - 1;
    }
    return k;
}
static NTSTATUS WINAPI RtlMultiByteToUnicodeN(wchar *out, u32 outbytes, u32 *res, const char *s, u32 n)
{
    int all;
    u32 k = mb2wc_partial(ACP, s, n, out, outbytes / 2, &all);
    if (res) *res = k * 2;
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI RtlOemToUnicodeN(wchar *out, u32 outbytes, u32 *res, const char *s, u32 n)
{
    int all;
    u32 k = mb2wc_partial(OEMCP, s, n, out, outbytes / 2, &all);
    if (res) *res = k * 2;
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI RtlMultiByteToUnicodeSize(u32 *res, const char *s, u32 n) { *res = (u32)cp_mb_to_wc(ACP, s, (int)n, NULL, 0, 0) * 2; return 0; }
static NTSTATUS WINAPI RtlUnicodeToMultiByteN(char *out, u32 outn, u32 *res, const wchar *s, u32 nbytes)
{
    int all;
    u32 k = wc2mb_partial(ACP, s, nbytes / 2, out, outn, &all);
    if (res) *res = k;
    return all ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
}
static NTSTATUS WINAPI RtlUnicodeToOemN(char *out, u32 outn, u32 *res, const wchar *s, u32 nbytes)
{
    int all;
    u32 k = wc2mb_partial(OEMCP, s, nbytes / 2, out, outn, &all);
    if (res) *res = k;
    return all ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
}
static NTSTATUS WINAPI RtlUnicodeToMultiByteSize(u32 *res, const wchar *s, u32 nbytes) { *res = (u32)cp_wc_to_mb(ACP, s, (int)(nbytes / 2), NULL, 0, NULL, NULL); return 0; }
static NTSTATUS WINAPI RtlUTF8ToUnicodeN(wchar *out, u32 outbytes, u32 *res, const char *s, u32 n)
{
    int need = cp_mb_to_wc(65001, s, (int)n, NULL, 0, 0);
    if (!out) { if (res) *res = (u32)need * 2; return STATUS_SUCCESS; }
    int k = cp_mb_to_wc(65001, s, (int)n, out, (int)(outbytes / 2), 0);
    if (res) *res = (u32)(k ? k : (int)(outbytes / 2)) * 2;
    return k ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
}
static NTSTATUS WINAPI RtlUnicodeToUTF8N(char *out, u32 outn, u32 *res, const wchar *s, u32 nbytes)
{
    int need = cp_wc_to_mb(65001, s, (int)(nbytes / 2), NULL, 0, NULL, NULL);
    if (!out) { if (res) *res = (u32)need; return STATUS_SUCCESS; }
    int k = cp_wc_to_mb(65001, s, (int)(nbytes / 2), out, (int)outn, NULL, NULL);
    if (res) *res = (u32)(k ? k : (int)outn);
    return k ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
}

static NTSTATUS WINAPI RtlAnsiStringToUnicodeString(USTR *u, const ASTR *a, u8 alloc)
{
    u32 need = (u32)cp_mb_to_wc(ACP, a->Buffer, a->Length, NULL, 0, 0) * 2;
    if (need > 65532) return STATUS_INVALID_PARAMETER;
    if (alloc) { u->Buffer = proc_alloc(need + 2); if (!u->Buffer) return STATUS_NO_MEMORY; u->MaximumLength = (u16)(need + 2); }
    else if (u->MaximumLength < need) return STATUS_BUFFER_OVERFLOW;
    int k = cp_mb_to_wc(ACP, a->Buffer, a->Length, u->Buffer, (int)(u->MaximumLength / 2), 0);
    u->Length = (u16)(k * 2);
    if (u->MaximumLength >= u->Length + 2) u->Buffer[k] = 0;
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI RtlUnicodeStringToAnsiString(ASTR *a, const USTR *u, u8 alloc)
{
    u32 n = (u32)cp_wc_to_mb(ACP, u->Buffer, u->Length / 2, NULL, 0, NULL, NULL);
    if (alloc) { a->Buffer = proc_alloc(n + 1); if (!a->Buffer) return STATUS_NO_MEMORY; a->MaximumLength = (u16)(n + 1); }
    else if (a->MaximumLength < n) return STATUS_BUFFER_OVERFLOW;
    int k = cp_wc_to_mb(ACP, u->Buffer, (int)(u->Length / 2), a->Buffer, (int)a->MaximumLength, NULL, NULL);
    a->Length = (u16)k;
    if (a->MaximumLength > k) a->Buffer[k] = 0;
    return STATUS_SUCCESS;
}
static u32 WINAPI RtlAnsiStringToUnicodeSize(const ASTR *a) { return (u32)cp_mb_to_wc(ACP, a->Buffer, a->Length, NULL, 0, 0) * 2 + 2; }
static u32 WINAPI RtlUnicodeStringToAnsiSize(const USTR *u) { return (u32)cp_wc_to_mb(ACP, u->Buffer, u->Length / 2, NULL, 0, NULL, NULL) + 1; }

wchar ucase_w(wchar c);                                    /* k32x.c */
wchar lcase_w(wchar c);
static wchar WINAPI RtlUpcaseUnicodeChar(wchar c) { return ucase_w(c); }
static wchar WINAPI RtlDowncaseUnicodeChar(wchar c) { return lcase_w(c); }
static void WINAPI RtlCopyUnicodeString(USTR *d, const USTR *s)
{
    if (!s || !s->Buffer) { d->Length = 0; return; }
    u16 n = s->Length < d->MaximumLength ? s->Length : d->MaximumLength;
    memcpy(d->Buffer, s->Buffer, n);
    d->Length = n;
    if (n + 2 <= d->MaximumLength) d->Buffer[n / 2] = 0;
}
static NTSTATUS WINAPI RtlAppendUnicodeToString(USTR *d, const wchar *s)
{
    if (!s) return 0;
    u32 n = (u32)wcslen(s) * 2;
    if (d->Length + n > d->MaximumLength) return STATUS_BUFFER_TOO_SMALL;
    memcpy((u8 *)d->Buffer + d->Length, s, n);
    d->Length = (u16)(d->Length + n);
    if (d->Length + 2 <= d->MaximumLength) d->Buffer[d->Length / 2] = 0;
    return 0;
}
static NTSTATUS WINAPI RtlAppendUnicodeStringToString(USTR *d, const USTR *s)
{
    if (d->Length + s->Length > d->MaximumLength) return STATUS_BUFFER_TOO_SMALL;
    memcpy((u8 *)d->Buffer + d->Length, s->Buffer, s->Length);
    d->Length = (u16)(d->Length + s->Length);
    if (d->Length + 2 <= d->MaximumLength) d->Buffer[d->Length / 2] = 0;
    return 0;
}
static s32 WINAPI RtlCompareUnicodeStrings(const wchar *a, uptr na, const wchar *b, uptr nb, u8 ci)
{
    u64 n = na < nb ? na : nb;
    for (u64 i = 0; i < n; i++) {
        wchar x = a[i], y = b[i];
        if (ci) { x = ucase_w(x); y = ucase_w(y); }
        if (x != y) return (s32)x - (s32)y;
    }
    return (s32)(na - nb);
}
static s32 WINAPI RtlCompareUnicodeString(const USTR *a, const USTR *b, u8 ci) { return RtlCompareUnicodeStrings(a->Buffer, a->Length / 2, b->Buffer, b->Length / 2, ci); }
static u8 WINAPI RtlEqualUnicodeString(const USTR *a, const USTR *b, u8 ci) { return a->Length == b->Length && !RtlCompareUnicodeString(a, b, ci); }
static u8 WINAPI RtlPrefixUnicodeString(const USTR *p, const USTR *s, u8 ci)
{
    if (p->Length > s->Length) return 0;
    return !RtlCompareUnicodeStrings(p->Buffer, p->Length / 2, s->Buffer, p->Length / 2, ci);
}
static NTSTATUS WINAPI RtlUpcaseUnicodeString(USTR *d, const USTR *s, u8 alloc)
{
    if (alloc) { d->Buffer = proc_alloc(s->Length + 2u); if (!d->Buffer) return STATUS_NO_MEMORY; d->MaximumLength = (u16)(s->Length + 2); }
    else if (d->MaximumLength < s->Length) return STATUS_BUFFER_OVERFLOW;
    for (u32 i = 0; i < s->Length / 2u; i++) d->Buffer[i] = ucase_w(s->Buffer[i]);
    d->Length = s->Length;
    return 0;
}
static NTSTATUS WINAPI RtlDowncaseUnicodeString(USTR *d, const USTR *s, u8 alloc)
{
    NTSTATUS r = RtlUpcaseUnicodeString(d, s, alloc);
    if (!r) for (u32 i = 0; i < s->Length / 2u; i++) d->Buffer[i] = lcase_w(s->Buffer[i]);
    return r;
}
static NTSTATUS WINAPI RtlHashUnicodeString(const USTR *s, u8 ci, u32 alg, u32 *h)
{
    (void)alg;
    u32 v = 0;
    for (u32 i = 0; i < s->Length / 2u; i++) v = v * 65599 + (ci ? ucase_w(s->Buffer[i]) : s->Buffer[i]);
    *h = v;
    return 0;
}
static NTSTATUS WINAPI RtlIntegerToChar(u32 v, u32 base, s32 len, char *out)
{
    char tmp[40]; int n = 0;
    if (!base) base = 10;
    if (base != 2 && base != 8 && base != 10 && base != 16) return STATUS_INVALID_PARAMETER;
    do { tmp[n++] = "0123456789ABCDEF"[v % base]; v /= base; } while (v);
    if (len < n) return STATUS_BUFFER_OVERFLOW;
    for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    if (len > n) out[n] = 0;
    return 0;
}
static NTSTATUS WINAPI RtlIntegerToUnicodeString(u32 v, u32 base, USTR *u)
{
    char tmp[40];
    NTSTATUS r = RtlIntegerToChar(v, base, sizeof tmp, tmp);
    if (r) return r;
    u32 n = (u32)strlen(tmp);
    if (n * 2 + 2 > u->MaximumLength) return STATUS_BUFFER_OVERFLOW;
    for (u32 i = 0; i <= n; i++) u->Buffer[i] = (u8)tmp[i];
    u->Length = (u16)(n * 2);
    return 0;
}
static NTSTATUS WINAPI RtlCharToInteger(const char *s, u32 base, u32 *v)
{
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0;
    if (*s == '-' || *s == '+') neg = *s++ == '-';
    if (!base) {
        base = 10;
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
        else if (s[0] == '0' && (s[1] == 'o' || s[1] == 'O')) { base = 8; s += 2; }
        else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) { base = 2; s += 2; }
    }
    u32 r = 0;
    for (;; s++) {
        int d = *s >= '0' && *s <= '9' ? *s - '0' : (*s | 32) >= 'a' && (*s | 32) <= 'z' ? (*s | 32) - 'a' + 10 : 99;
        if (d >= (int)base) break;
        r = r * base + (u32)d;
    }
    *v = neg ? (u32)-(s32)r : r;
    return 0;
}
static NTSTATUS WINAPI RtlUnicodeStringToInteger(const USTR *u, u32 base, u32 *v)
{
    char tmp[64]; u32 n = u->Length / 2 < 63 ? u->Length / 2 : 63;
    for (u32 i = 0; i < n; i++) tmp[i] = (char)u->Buffer[i];
    tmp[n] = 0;
    return RtlCharToInteger(tmp, base, v);
}

/* ==== heaps (kernel32.c) ============================ */
#define HEAP_ZERO_MEMORY 0x08
#define HEAP_REALLOC_IN_PLACE_ONLY 0x10
typedef void *(WINAPI *ha_fn)(void *, u32, size_t);
typedef void *(WINAPI *hr_fn)(void *, u32, void *, size_t);
typedef int (WINAPI *hf_fn)(void *, u32, void *);
typedef size_t (WINAPI *hs_fn)(void *, u32, void *);
static void *WINAPI RtlAllocateHeap(void *heap, u32 flags, uptr n) { K32(HeapAlloc, ha_fn); return HeapAlloc_p(heap, flags, n); }
static u8 WINAPI RtlFreeHeap(void *heap, u32 flags, void *p) { K32(HeapFree, hf_fn); return (u8)HeapFree_p(heap, flags, p); }
static void *WINAPI RtlReAllocateHeap(void *heap, u32 flags, void *p, uptr n) { K32(HeapReAlloc, hr_fn); return p ? HeapReAlloc_p(heap, flags, p, n) : NULL; }
static uptr WINAPI RtlSizeHeap(void *heap, u32 flags, void *p) { K32(HeapSize, hs_fn); return p ? HeapSize_p(heap, flags, p) : ~(uptr)0; }
static void *WINAPI RtlCreateHeap(u32 flags, void *base, uptr reserve, uptr commit, void *lock, void *params)
{
    (void)base; (void)commit; (void)lock; (void)params;
    typedef void *(WINAPI *hc_fn)(u32, size_t, size_t);
    K32(HeapCreate, hc_fn);
    return HeapCreate_p(flags, 0, flags & 2 ? 0 : reserve);
}
static void *WINAPI RtlDestroyHeap(void *h) { typedef int (WINAPI *hd_fn)(void *); K32(HeapDestroy, hd_fn); return HeapDestroy_p(h) ? NULL : h; }
static u8 WINAPI RtlValidateHeap(void *h, u32 f, void *p) { K32(HeapValidate, hf_fn); return (u8)HeapValidate_p(h, f, p); }
static uptr WINAPI RtlCompactHeap(void *h, u32 f) { (void)h; (void)f; return 0x10000; }
static u32 WINAPI RtlGetProcessHeaps(u32 n, void **heaps) { if (n) heaps[0] = (void *)0x48454150; return 1; }
static NTSTATUS WINAPI RtlSetHeapInformation(void *h, u32 c, void *i, uptr l) { (void)h; (void)c; (void)i; (void)l; return 0; }

/* ==== versions ===================================================================== */
#define VER_MAJOR 10
#define VER_MINOR 0
#define VER_BUILD 22631
typedef struct { u32 size, major, minor, build, platform; wchar csd[128]; u16 sp_major, sp_minor, suite; u8 product, reserved; } OSVIEXW;

NTSTATUS WINAPI RtlGetVersion(OSVIEXW *v)
{
    if (v->size != 276 && v->size != 284) return STATUS_INVALID_PARAMETER;
    u32 size = v->size;
    memset((u8 *)v + 4, 0, size - 4);
    v->major = VER_MAJOR; v->minor = VER_MINOR; v->build = VER_BUILD; v->platform = 2;
    if (size >= 284) { v->suite = 0x100; v->product = 1; }   /* VER_SUITE_SINGLEUSERTS, VER_NT_WORKSTATION */
    return STATUS_SUCCESS;
}
static void WINAPI RtlGetNtVersionNumbers(u32 *major, u32 *minor, u32 *build)
{
    if (major) *major = VER_MAJOR;
    if (minor) *minor = VER_MINOR;
    if (build) *build = VER_BUILD | 0xF0000000u;           /* free build */
}

u64 WINAPI VerSetConditionMask(u64 mask, u32 type, u8 cond)
{
    if (!type) return mask;
    cond &= 7;
    if (type & 0x80) mask |= (u64)cond << 21;              /* VER_PRODUCT_TYPE */
    else if (type & 0x40) mask |= (u64)cond << 18;         /* VER_SUITENAME */
    else if (type & 0x20) mask |= (u64)cond << 15;         /* VER_SERVICEPACKMAJOR */
    else if (type & 0x10) mask |= (u64)cond << 12;         /* VER_SERVICEPACKMINOR */
    else if (type & 0x08) mask |= (u64)cond << 9;          /* VER_PLATFORMID */
    else if (type & 0x04) mask |= (u64)cond << 6;          /* VER_BUILDNUMBER */
    else if (type & 0x02) mask |= (u64)cond << 3;          /* VER_MAJORVERSION */
    else if (type & 0x01) mask |= (u64)cond;               /* VER_MINORVERSION */
    return mask;
}

static int ver_cmp(u64 have, u64 want, u32 cond)
{
    switch (cond) {
    case 1: return have == want;                           /* VER_EQUAL */
    case 2: return have > want;                            /* VER_GREATER */
    case 3: return have >= want;                           /* VER_GREATER_EQUAL */
    case 4: return have < want;                            /* VER_LESS */
    case 5: return have <= want;                           /* VER_LESS_EQUAL */
    }
    return 0;
}

/* Fields: compare (major, minor, sp major, sp minor) as one version with
 * the condition of the most significant field given, like Windows does. */
NTSTATUS WINAPI RtlVerifyVersionInfo(const OSVIEXW *v, u32 type, u64 mask)
{
    if (!type || !mask) return STATUS_INVALID_PARAMETER;
    u32 c_minor = mask & 7, c_major = (mask >> 3) & 7, c_build = (mask >> 6) & 7, c_plat = (mask >> 9) & 7;
    u32 c_spmin = (mask >> 12) & 7, c_spmaj = (mask >> 15) & 7, c_suite = (mask >> 18) & 7, c_prod = (mask >> 21) & 7;
    if (type & 0x80) if (!ver_cmp(1, v->product, c_prod)) return STATUS_REVISION_MISMATCH;
    if (type & 0x40) {
        u16 have = 0x100;
        if (c_suite == 6 && (have & v->suite) != v->suite) return STATUS_REVISION_MISMATCH;   /* VER_AND */
        if (c_suite == 7 && !(have & v->suite)) return STATUS_REVISION_MISMATCH;              /* VER_OR */
    }
    if (type & 0x08) if (!ver_cmp(2, v->platform, c_plat)) return STATUS_REVISION_MISMATCH;
    if (type & 0x04) if (!ver_cmp(VER_BUILD, v->build, c_build)) return STATUS_REVISION_MISMATCH;
    if (type & 0x33) {
        u32 cond = (type & 0x02) ? c_major : (type & 0x01) ? c_minor : (type & 0x20) ? c_spmaj : c_spmin;
        u64 have = 0, want = 0;
        if (type & 0x02) { have |= (u64)VER_MAJOR << 48; want |= (u64)v->major << 48; }
        if (type & 0x01) { have |= (u64)VER_MINOR << 32; want |= (u64)v->minor << 32; }
        if (type & 0x20) { want |= (u64)v->sp_major << 16; }
        if (type & 0x10) { want |= v->sp_minor; }
        if (!ver_cmp(have, want, cond)) return STATUS_REVISION_MISMATCH;
    }
    return STATUS_SUCCESS;
}

/* ==== memory helpers ================================================================ */
static void WINAPI RtlZeroMemory(void *d, uptr n) { memset(d, 0, n); }
static void WINAPI RtlFillMemory(void *d, uptr n, u8 c) { memset(d, c, n); }
static void WINAPI RtlMoveMemory(void *d, const void *s, uptr n) { memmove(d, s, n); }
static uptr WINAPI RtlCompareMemory(const void *a, const void *b, uptr n)
{
    const u8 *x = a, *y = b;
    u64 i = 0;
    while (i < n && x[i] == y[i]) i++;
    return i;
}
static uptr WINAPI RtlCompareMemoryUlong(const void *a, uptr n, u32 v)
{
    const u32 *p = a;
    u64 i = 0;
    while (i + 4 <= n && p[i / 4] == v) i += 4;
    return i;
}
static u32 WINAPI RtlRandomEx(u32 *seed)
{
    u32 s = *seed * 0x7FFFFFED + 0x7FFFFFC3;
    s %= 0x7FFFFFFF;
    *seed = s;
    return s;
}
static u32 WINAPI RtlUniform(u32 *seed) { return RtlRandomEx(seed); }
static u32 WINAPI RtlComputeCrc32(u32 crc, const u8 *p, u32 n)
{
    crc = ~crc;
    while (n--) { crc ^= *p++; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1)); }
    return ~crc;
}
static void *WINAPI RtlEncodePointer(void *p) { return (void *)((uptr)p ^ (uptr)0x5A5A5A5A5A5A5A5Aull); }
static void *WINAPI RtlDecodePointer(void *p) { return (void *)((uptr)p ^ (uptr)0x5A5A5A5A5A5A5A5Aull); }
static void *WINAPI RtlEncodeSystemPointer(void *p) { return p; }

/* ==== SLists (also kernel32's Interlocked*SList) ====================================
 * SLIST_HEADER: low u64 = depth (16 bits) | sequence (48 bits), high u64 =
 * the first entry (16-byte aligned, so its low 4 bits are free); updated
 * together with cmpxchg16b like Windows does. In 32-bit programs all of it has 8 bytes: the first entry, the depth
 * (16 bits), the sequence (16 bits). SL_HEAD / SL_MAKE take the two forms apart. */
typedef struct SLE { struct SLE *Next; } SLE;
#ifdef __i386__
typedef struct __attribute__((aligned(8))) { volatile u64 v; } SLH;
typedef struct { u64 v; } sl_val;
static sl_val sl_read(const SLH *h) { return (sl_val){ __atomic_load_n(&h->v, __ATOMIC_SEQ_CST) }; }
static SLE *sl_first(sl_val s) { return (SLE *)(u32)s.v; }
static u16 sl_depth(sl_val s) { return (u16)(s.v >> 32); }
static int sl_put(SLH *h, sl_val was, SLE *first, u16 depth)
{
    return __atomic_compare_exchange_n(&h->v, &was.v, (u32)first | (u64)depth << 32 | ((was.v >> 48) + 1) << 48, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
#else
typedef struct __attribute__((aligned(16))) { volatile u64 lo, hi; } SLH;
typedef struct { u64 lo, hi; } sl_val;
static sl_val sl_read(const SLH *h) { u64 lo = h->lo, hi = h->hi; return (sl_val){ lo, hi }; }
static SLE *sl_first(sl_val s) { return (SLE *)(s.hi & ~15ull); }
static u16 sl_depth(sl_val s) { return (u16)s.lo; }
static int sl_put(SLH *h, sl_val was, SLE *first, u16 depth)
{
    u8 ok;
    u64 nlo = ((was.lo + 0x10000) & ~0xFFFFull) | depth;
    __asm__ volatile("lock cmpxchg16b %1; setz %0" : "=q"(ok), "+m"(*h), "+a"(was.lo), "+d"(was.hi) : "b"(nlo), "c"((u64)first) : "memory", "cc");
    return ok;
}
#endif
void WINAPI RtlInitializeSListHead(SLH *h) { memset(h, 0, sizeof *h); }
SLE *WINAPI RtlFirstEntrySList(const SLH *h) { return sl_first(sl_read(h)); }
u16 WINAPI RtlQueryDepthSList(SLH *h) { return sl_depth(sl_read(h)); }
SLE *WINAPI RtlInterlockedPushListSListEx(SLH *h, SLE *first, SLE *last, u32 count)
{
    for (;;) {
        sl_val s = sl_read(h);
        last->Next = sl_first(s);
        if (sl_put(h, s, first, (u16)(sl_depth(s) + count))) return last->Next;
    }
}
SLE *WINAPI RtlInterlockedPushEntrySList(SLH *h, SLE *e) { return RtlInterlockedPushListSListEx(h, e, e, 1); }
SLE *WINAPI RtlInterlockedPopEntrySList(SLH *h)
{
    for (;;) {
        sl_val s = sl_read(h);
        SLE *f = sl_first(s);
        if (!f) return NULL;
        /* f may be freed by another thread meanwhile: the read can fault; the
         * sequence number makes the CAS fail then (Windows has the same race,
         * resolved in its fault handler; ours just retries). */
        SLE *next = *(SLE *volatile *)&f->Next;
        if (sl_put(h, s, next, (u16)(sl_depth(s) - 1))) return f;
    }
}
SLE *WINAPI RtlInterlockedFlushSList(SLH *h)
{
    for (;;) {
        sl_val s = sl_read(h);
        if (!sl_first(s)) return NULL;
        if (sl_put(h, s, NULL, 0)) return sl_first(s);
    }
}

/* ==== time fields =================================================================== */
typedef struct { s16 Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday; } TIME_FIELDS;
static void WINAPI RtlTimeToTimeFields(const s64 *t, TIME_FIELDS *f)
{
    u64 ms = (u64)*t / 10000, days = ms / 86400000ull, rem = ms % 86400000ull;
    long long z = (long long)days - 134774 + 719468;
    long long era = z / 146097, doe = z - era * 146097;
    long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int d = (int)(doy - (153 * mp + 2) / 5 + 1), m = (int)(mp < 10 ? mp + 3 : mp - 9);
    f->Year = (s16)(yoe + era * 400 + (m <= 2)); f->Month = (s16)m; f->Day = (s16)d;
    f->Weekday = (s16)((days + 1) % 7);
    f->Hour = (s16)(rem / 3600000); f->Minute = (s16)(rem / 60000 % 60);
    f->Second = (s16)(rem / 1000 % 60); f->Milliseconds = (s16)(rem % 1000);
}
static u8 WINAPI RtlTimeFieldsToTime(const TIME_FIELDS *f, s64 *t)
{
    if (f->Month < 1 || f->Month > 12 || f->Day < 1 || f->Day > 31 || f->Hour > 23 || f->Minute > 59 || f->Second > 59 || f->Milliseconds > 999) return 0;
    long long y = f->Year - (f->Month <= 2);
    long long era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    long long doy = (153 * (f->Month + (f->Month > 2 ? -3 : 9)) + 2) / 5 + f->Day - 1;
    long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long long days = era * 146097 + doe - 719468 + 134774;   /* since 1601 */
    if (days < 0) return 0;
    *t = ((((days * 24 + f->Hour) * 60 + f->Minute) * 60 + f->Second) * 1000 + f->Milliseconds) * 10000;
    return 1;
}
static u8 WINAPI RtlTimeToSecondsSince1970(const s64 *t, u32 *s)
{
    s64 v = (*t - 116444736000000000ll) / 10000000;
    if (v < 0 || v > 0xFFFFFFFFll) return 0;
    *s = (u32)v;
    return 1;
}
static void WINAPI RtlSecondsSince1970ToTime(u32 s, s64 *t) { *t = (s64)s * 10000000 + 116444736000000000ll; }

/* ==== stack back traces ================================================================ */
#ifdef __i386__
/* 32-bit code has no unwind tables: along the saved ebp, as far as that leads. */
u16 WINAPI RtlCaptureStackBackTrace(u32 skip, u32 count, void **out, u32 *hash)
{
    u32 n = 0, h = 0, *bp = __builtin_frame_address(0), lo = TEB_DEALLOC(teb()), hi = TEB_STACK_BASE(teb());
    for (int depth = 0; depth < 256 && n < count && (u32)bp >= lo && (u32)bp + 8 <= hi && !((u32)bp & 3); depth++) {
        if (!bp[1]) break;
        if (skip) skip--;
        else { out[n++] = (void *)bp[1]; h += bp[1]; }
        if (*bp <= (u32)bp) break;
        bp = (u32 *)*bp;
    }
    if (hash) *hash = h;
    return (u16)n;
}
#else
void *WINAPI RtlLookupFunctionEntry(u64 pc, u64 *base, void *history);
void *WINAPI RtlVirtualUnwind(u32 type, u64 base, u64 pc, void *f, CONTEXT_ *ctx, void **hd, u64 *frame, void *cp);
u16 WINAPI RtlCaptureStackBackTrace(u32 skip, u32 count, void **out, u32 *hash)
{
    CONTEXT_ ctx;
    RtlCaptureContext(&ctx);
    u32 n = 0, h = 0;
    u64 lo = TEB_DEALLOC(teb()), hi = TEB_STACK_BASE(teb());
    skip++;                                                /* this function */
    for (int depth = 0; depth < 256 && n < count; depth++) {
        u64 base = 0, frame = 0;
        void *hd;
        void *f = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);
        if (f) RtlVirtualUnwind(0, base, ctx.Rip, f, &ctx, &hd, &frame, NULL);
        else { if (ctx.Rsp < lo || ctx.Rsp >= hi) break; ctx.Rip = *(u64 *)ctx.Rsp; ctx.Rsp += 8; }
        if (!ctx.Rip || ctx.Rsp < lo || ctx.Rsp >= hi) break;
        if (skip) { skip--; continue; }
        out[n++] = (void *)ctx.Rip;
        h += (u32)ctx.Rip;
    }
    if (hash) *hash = h;
    return (u16)n;
}
#endif

/* ==== debugging output ===================================================================== */
static void dbg_out(const char *s)
{
    char b[250];
    while (*s) {
        size_t n = strlen(s) < sizeof b - 1 ? strlen(s) : sizeof b - 1;
        memcpy(b, s, n); b[n] = 0;
        sys_debug(b);
        s += n;
    }
}
static u32 DbgPrint(const char *fmt, ...)
{
    char b[512];
    va_list ap; va_start(ap, fmt);
    fmt_vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    dbg_out(b);
    return 0;
}
static void WINAPI DbgBreakPoint(void) { __asm__ volatile("int3"); }
static void WINAPI RtlRaiseStatus(NTSTATUS st) { RaiseException(st, 1, 0, NULL); }
static void WINAPI RtlAssert(const char *a, const char *file, u32 line, const char *msg)
{
    kprintf("[portals] assertion failed: %s (%s:%u) %s\n", a, file, line, msg ? msg : "");
}

/* ==== Rtl names of the kernel32 synchronisation functions ================================== */
#define FWD1(rtl, k)  static void WINAPI rtl(void *a) { K32(k, v1); k##_p(a); }
#define FWD1R(rtl, k) static u32 WINAPI rtl(void *a) { typedef u32 (WINAPI *f1)(void *); K32(k, f1); return k##_p(a); }
FWD1R(RtlEnterCriticalSection, EnterCriticalSection)
FWD1R(RtlLeaveCriticalSection, LeaveCriticalSection)
FWD1R(RtlInitializeCriticalSection, InitializeCriticalSection)
FWD1R(RtlDeleteCriticalSection, DeleteCriticalSection)
FWD1R(RtlTryEnterCriticalSection, TryEnterCriticalSection)
FWD1(RtlInitializeSRWLock, InitializeSRWLock)
FWD1(RtlAcquireSRWLockExclusive, AcquireSRWLockExclusive)
FWD1(RtlReleaseSRWLockExclusive, ReleaseSRWLockExclusive)
FWD1(RtlAcquireSRWLockShared, AcquireSRWLockShared)
FWD1(RtlReleaseSRWLockShared, ReleaseSRWLockShared)
FWD1R(RtlTryAcquireSRWLockExclusive, TryAcquireSRWLockExclusive)
FWD1R(RtlTryAcquireSRWLockShared, TryAcquireSRWLockShared)
FWD1(RtlInitializeConditionVariable, InitializeConditionVariable)
FWD1(RtlWakeConditionVariable, WakeConditionVariable)
FWD1(RtlWakeAllConditionVariable, WakeAllConditionVariable)
FWD1(RtlWakeAddressSingle, WakeByAddressSingle)
FWD1(RtlWakeAddressAll, WakeByAddressAll)
static NTSTATUS WINAPI RtlInitializeCriticalSectionAndSpinCount(void *cs, u32 spin)
{
    typedef int (WINAPI *f)(void *, u32);
    K32(InitializeCriticalSectionAndSpinCount, f);
    InitializeCriticalSectionAndSpinCount_p(cs, spin);
    return 0;
}
static NTSTATUS WINAPI RtlInitializeCriticalSectionEx(void *cs, u32 spin, u32 fl)
{
    typedef int (WINAPI *f)(void *, u32, u32);
    K32(InitializeCriticalSectionEx, f);
    InitializeCriticalSectionEx_p(cs, spin, fl);
    return 0;
}
static NTSTATUS WINAPI RtlSleepConditionVariableCS(void *cv, void *cs, const s64 *t)
{
    typedef int (WINAPI *f)(void *, void *, u32);
    K32(SleepConditionVariableCS, f);
    return SleepConditionVariableCS_p(cv, cs, nt_timeout_ms(t)) ? 0 : STATUS_TIMEOUT;
}
static NTSTATUS WINAPI RtlSleepConditionVariableSRW(void *cv, void *l, const s64 *t, u32 flags)
{
    typedef int (WINAPI *f)(void *, void *, u32, u32);
    K32(SleepConditionVariableSRW, f);
    return SleepConditionVariableSRW_p(cv, l, nt_timeout_ms(t), flags) ? 0 : STATUS_TIMEOUT;
}
static NTSTATUS WINAPI RtlWaitOnAddress(volatile void *a, void *cmp, uptr size, const s64 *t)
{
    typedef int (WINAPI *f)(volatile void *, void *, size_t, u32);
    K32(WaitOnAddress, f);
    return WaitOnAddress_p(a, cmp, size, nt_timeout_ms(t)) ? 0 : STATUS_TIMEOUT;
}
static NTSTATUS WINAPI RtlRunOnceExecuteOnce(void *o, void *fn, void *param, void **ctx)
{
    typedef int (WINAPI *f)(void *, void *, void *, void **);
    K32(InitOnceExecuteOnce, f);
    return InitOnceExecuteOnce_p(o, fn, param, ctx) ? 0 : STATUS_UNSUCCESSFUL;
}
static void WINAPI RtlRunOnceInitialize(uptr *o) { *o = 0; }
static u32 WINAPI RtlGetCurrentProcessorNumber(void) { return (u32)sys_proc_info(1); }

/* ==== export table ============================================================================ */
#define E(f) { #f, (void *)f }
#define Z(f) { "Nt" #f, (void *)Nt##f }, { "Zw" #f, (void *)Nt##f }
const export_t ntapi_exports[] = {
    Z(QueryInformationProcess), Z(SetInformationProcess), Z(QueryInformationThread), Z(SetInformationThread),
    Z(QuerySystemInformation), Z(QuerySystemInformationEx), Z(AllocateVirtualMemory), Z(FreeVirtualMemory),
    Z(ProtectVirtualMemory), Z(QueryVirtualMemory), Z(FlushInstructionCache), Z(LockVirtualMemory), Z(Close),
    Z(WaitForSingleObject), Z(WaitForMultipleObjects), Z(DelayExecution), Z(YieldExecution), Z(CreateEvent),
    Z(SetEvent), Z(ResetEvent), Z(ClearEvent), Z(PulseEvent), Z(CreateMutant), Z(ReleaseMutant), Z(CreateSemaphore),
    Z(ReleaseSemaphore), Z(DuplicateObject), Z(TerminateProcess), Z(TerminateThread), Z(QueryTimerResolution),
    Z(SetTimerResolution), Z(GetCurrentProcessorNumber), Z(QuerySystemTime), Z(QueryPerformanceCounter),
    E(NtGetTickCount), E(NtCurrentTeb), E(RtlGetCurrentPeb), E(RtlExitUserThread), E(RtlExitUserProcess),
    E(RtlNtStatusToDosError), E(RtlNtStatusToDosErrorNoTeb), E(RtlGetLastNtStatus), E(RtlSetLastWin32ErrorAndNtStatusFromNtStatus),
    E(RtlInitUnicodeString), E(RtlInitUnicodeStringEx), E(RtlInitAnsiString), { "RtlInitString", (void *)RtlInitAnsiString },
    E(RtlCreateUnicodeString), E(RtlCreateUnicodeStringFromAsciiz), E(RtlFreeUnicodeString), E(RtlFreeAnsiString),
    { "RtlFreeOemString", (void *)RtlFreeAnsiString }, E(RtlMultiByteToUnicodeN), E(RtlOemToUnicodeN),
    E(RtlMultiByteToUnicodeSize), E(RtlUnicodeToMultiByteN), E(RtlUnicodeToOemN), E(RtlUnicodeToMultiByteSize),
    E(RtlUTF8ToUnicodeN), E(RtlUnicodeToUTF8N), E(RtlAnsiStringToUnicodeString), E(RtlUnicodeStringToAnsiString),
    { "RtlOemStringToUnicodeString", (void *)RtlAnsiStringToUnicodeString }, { "RtlUnicodeStringToOemString", (void *)RtlUnicodeStringToAnsiString },
    E(RtlAnsiStringToUnicodeSize), E(RtlUnicodeStringToAnsiSize), E(RtlUpcaseUnicodeChar), E(RtlDowncaseUnicodeChar),
    E(RtlCopyUnicodeString), E(RtlAppendUnicodeToString), E(RtlAppendUnicodeStringToString), E(RtlCompareUnicodeStrings),
    E(RtlCompareUnicodeString), E(RtlEqualUnicodeString), E(RtlPrefixUnicodeString), E(RtlUpcaseUnicodeString),
    E(RtlDowncaseUnicodeString), E(RtlHashUnicodeString), E(RtlIntegerToChar), E(RtlIntegerToUnicodeString),
    E(RtlCharToInteger), E(RtlUnicodeStringToInteger),
    E(RtlAllocateHeap), E(RtlFreeHeap), E(RtlReAllocateHeap), E(RtlSizeHeap), E(RtlCreateHeap), E(RtlDestroyHeap),
    E(RtlValidateHeap), E(RtlCompactHeap), E(RtlGetProcessHeaps), E(RtlSetHeapInformation),
    E(RtlGetVersion), E(RtlGetNtVersionNumbers), E(RtlVerifyVersionInfo), E(VerSetConditionMask),
    E(RtlZeroMemory), E(RtlFillMemory), E(RtlMoveMemory), { "RtlCopyMemory", (void *)RtlMoveMemory }, E(RtlCompareMemory),
    E(RtlCompareMemoryUlong), { "RtlRandom", (void *)RtlRandomEx }, E(RtlRandomEx), E(RtlUniform), E(RtlComputeCrc32),
    E(RtlEncodePointer), E(RtlDecodePointer), E(RtlEncodeSystemPointer), { "RtlDecodeSystemPointer", (void *)RtlEncodeSystemPointer },
    E(RtlInitializeSListHead), E(RtlFirstEntrySList), E(RtlQueryDepthSList), E(RtlInterlockedPushEntrySList),
    E(RtlInterlockedPopEntrySList), E(RtlInterlockedFlushSList), E(RtlInterlockedPushListSListEx),
    E(RtlTimeToTimeFields), E(RtlTimeFieldsToTime), E(RtlTimeToSecondsSince1970), E(RtlSecondsSince1970ToTime),
    E(RtlQueryPerformanceCounter), E(RtlQueryPerformanceFrequency),
    E(RtlCaptureStackBackTrace), { "RtlWalkFrameChain", (void *)RtlCaptureStackBackTrace },
    E(DbgPrint), { "DbgPrintEx", (void *)DbgPrint }, E(DbgBreakPoint), E(RtlRaiseStatus), E(RtlAssert),
    E(RtlEnterCriticalSection), E(RtlLeaveCriticalSection), E(RtlInitializeCriticalSection), E(RtlDeleteCriticalSection),
    E(RtlTryEnterCriticalSection), E(RtlInitializeCriticalSectionAndSpinCount), E(RtlInitializeCriticalSectionEx),
    E(RtlInitializeSRWLock), E(RtlAcquireSRWLockExclusive), E(RtlReleaseSRWLockExclusive), E(RtlAcquireSRWLockShared),
    E(RtlReleaseSRWLockShared), E(RtlTryAcquireSRWLockExclusive), E(RtlTryAcquireSRWLockShared),
    E(RtlInitializeConditionVariable), E(RtlWakeConditionVariable), E(RtlWakeAllConditionVariable),
    E(RtlSleepConditionVariableCS), E(RtlSleepConditionVariableSRW), E(RtlWaitOnAddress), E(RtlWakeAddressSingle),
    E(RtlWakeAddressAll), E(RtlRunOnceExecuteOnce), E(RtlRunOnceInitialize), E(RtlGetCurrentProcessorNumber),
    { NULL, NULL }
};
