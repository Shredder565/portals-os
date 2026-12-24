/*
 * psapi.c - looking at the processes of the system (for task managers):
 *
 *   kernel32  CreateToolhelp32Snapshot (TH32CS_SNAPPROCESS; modules: the
 *             program itself), Process32First/Next(W), Module32First/Next(W),
 *             K32EnumProcesses, K32GetProcessMemoryInfo,
 *             K32GetModuleBaseNameW/A, K32GetModuleFileNameExW/A,
 *             K32GetProcessImageFileNameW/A, QueryFullProcessImageNameW/A,
 *             K32GetPerformanceInfo
 *   psapi     the same without the K32 prefix
 *
 * All of it reads one kernel snapshot (SYS_PROC_INFO 5, src/process.c): pid,
 * creator, threads, CPU time, pages in the working set and pages of private
 * regions. GetSystemTimes and GetProcessTimes (k32x.c) and
 * NtQuerySystemInformation(SystemProcessInformation) (ntapi.c) use it too.
 */
#include "../../../src/user/user.h"

typedef int BOOL;
typedef unsigned int DWORD;
typedef void *HANDLE;
#define MAXP 256
#define SNAP_MAGIC 0x50414E53u
typedef struct { u32 magic; int n, pos, mpos; u32 flags, pid; kproc_info p[1]; } snap;

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static u32 my_pid(void) { return (u32)*(u64 *)(teb() + 0x40); }

static kproc_info *take(int *n)
{
    kproc_info *k = proc_alloc(MAXP * sizeof *k);
    if (!k) return NULL;
    long long c = (long long)sys_proc_info(5, k, MAXP);
    if (c < 0) { proc_free(k); return NULL; }
    *n = c > MAXP ? MAXP : (int)c;
    return k;
}
static int find(u32 pid, kproc_info *out)
{
    int n = 0, ok = 0;
    kproc_info *k = take(&n);
    if (!k) return 0;
    for (int i = 0; i < n; i++) if (k[i].pid == pid) { *out = k[i]; ok = 1; }
    proc_free(k);
    return ok;
}
static u32 pid_of(HANDLE h) { return h == (HANDLE)~0ull ? my_pid() : (u32)sys_get_id((u64)h); }

/* ---- toolhelp ---------------------------------------------------------------------- */
static void remember(snap *s);
static HANDLE WINAPI CreateToolhelp32Snapshot(DWORD flags, DWORD pid)
{
    int n = 0;
    kproc_info *k = take(&n);
    if (!k) { set_err(8); return (HANDLE)~0ull; }
    snap *s = proc_alloc(sizeof *s + (size_t)n * sizeof(kproc_info));
    if (!s) { proc_free(k); set_err(8); return (HANDLE)~0ull; }
    s->magic = SNAP_MAGIC; s->n = n; s->pos = 0; s->mpos = 0; s->flags = flags; s->pid = pid ? pid : my_pid();
    memcpy(s->p, k, (size_t)n * sizeof *k);
    /* oldest first, like Windows lists them */
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && s->p[j].pid < s->p[j - 1].pid; j--) { kproc_info t = s->p[j]; s->p[j] = s->p[j - 1]; s->p[j - 1] = t; }
    proc_free(k);
    remember(s);
    return (HANDLE)s;
}
/* A snapshot handle is the address of the snapshot (in the process heap); the live ones are remembered
 * so that CloseHandle (kernel32.c asks toolhelp_close for values that are not kernel handles) can free them. */
#define MAXSNAP 32
static snap *volatile live[MAXSNAP];
static void remember(snap *s) { for (int i = 0; i < MAXSNAP; i++) if (__sync_bool_compare_and_swap(&live[i], NULL, s)) return; }
int toolhelp_close(void *h)
{
    if (!h) return 0;
    for (int i = 0; i < MAXSNAP; i++)
        if (live[i] == h && __sync_bool_compare_and_swap(&live[i], (snap *)h, NULL)) { ((snap *)h)->magic = 0; proc_free(h); return 1; }
    return 0;
}
static snap *snap_of(HANDLE h)
{
    for (int i = 0; h && i < MAXSNAP; i++) if (live[i] == h && ((snap *)h)->magic == SNAP_MAGIC) return h;
    set_err(6);
    return NULL;
}
typedef struct { DWORD dwSize, cntUsage, th32ProcessID; u64 th32DefaultHeapID; DWORD th32ModuleID, cntThreads, th32ParentProcessID;
                 int pcPriClassBase; DWORD dwFlags; wchar szExeFile[260]; } PROCESSENTRY32W_;
typedef struct { DWORD dwSize, cntUsage, th32ProcessID; u64 th32DefaultHeapID; DWORD th32ModuleID, cntThreads, th32ParentProcessID;
                 int pcPriClassBase; DWORD dwFlags; char szExeFile[260]; } PROCESSENTRY32A_;
static void put_w(wchar *d, const char *s, int n) { size_t k = utf8_to_utf16(s, strlen(s), d, (size_t)n - 1); d[k] = 0; }
static BOOL next_w(HANDLE h, PROCESSENTRY32W_ *e, int first)
{
    snap *s = snap_of(h);
    if (!s || !e || e->dwSize < sizeof *e) { if (s) set_err(24); return 0; }
    if (first) s->pos = 0;
    if (s->pos >= s->n) { set_err(18); return 0; }      /* ERROR_NO_MORE_FILES */
    kproc_info *k = &s->p[s->pos++];
    e->cntUsage = 0; e->th32ProcessID = k->pid; e->th32DefaultHeapID = 0; e->th32ModuleID = 0; e->cntThreads = k->threads;
    e->th32ParentProcessID = k->parent_pid; e->pcPriClassBase = (int)k->prio; e->dwFlags = 0;
    put_w(e->szExeFile, k->name, 260);
    return 1;
}
static BOOL WINAPI Process32FirstW(HANDLE h, PROCESSENTRY32W_ *e) { return next_w(h, e, 1); }
static BOOL WINAPI Process32NextW(HANDLE h, PROCESSENTRY32W_ *e) { return next_w(h, e, 0); }
static BOOL next_a(HANDLE h, PROCESSENTRY32A_ *e, int first)
{
    PROCESSENTRY32W_ w;
    w.dwSize = sizeof w;
    if (!e || e->dwSize < sizeof *e) { set_err(24); return 0; }
    if (!next_w(h, &w, first)) return 0;
    memcpy(e, &w, (size_t)((u8 *)w.szExeFile - (u8 *)&w));
    e->dwSize = sizeof *e;
    e->szExeFile[utf16_to_utf8(w.szExeFile, wcslen(w.szExeFile), e->szExeFile, 259)] = 0;
    return 1;
}
static BOOL WINAPI Process32First(HANDLE h, PROCESSENTRY32A_ *e) { return next_a(h, e, 1); }
static BOOL WINAPI Process32Next(HANDLE h, PROCESSENTRY32A_ *e) { return next_a(h, e, 0); }
typedef struct { DWORD dwSize, th32ModuleID, th32ProcessID, GlblcntUsage, ProccntUsage; u8 *modBaseAddr; DWORD modBaseSize; void *hModule;
                 wchar szModule[256]; wchar szExePath[260]; } MODULEENTRY32W_;
static BOOL WINAPI Module32FirstW(HANDLE h, MODULEENTRY32W_ *e)
{
    snap *s = snap_of(h);
    if (!s || !e) return 0;
    for (int i = 0; i < s->n; i++) if (s->p[i].pid == s->pid) {
        e->th32ModuleID = 1; e->th32ProcessID = s->pid; e->GlblcntUsage = e->ProccntUsage = 1; e->modBaseAddr = NULL; e->modBaseSize = 0; e->hModule = NULL;
        put_w(e->szModule, s->p[i].name, 256); put_w(e->szExePath, s->p[i].path, 260);
        s->mpos = 1;
        return 1;
    }
    set_err(18);
    return 0;
}
static BOOL WINAPI Module32NextW(HANDLE h, MODULEENTRY32W_ *e) { (void)h; (void)e; set_err(18); return 0; }

/* ---- psapi ------------------------------------------------------------------------- */
static BOOL WINAPI K32EnumProcesses(DWORD *ids, DWORD cb, DWORD *needed)
{
    int n = 0;
    kproc_info *k = take(&n);
    if (!k) return 0;
    DWORD max = cb / 4, c = 0;
    for (int i = 0; i < n && c < max; i++) ids[c++] = k[i].pid;
    if (needed) *needed = c * 4;
    proc_free(k);
    return 1;
}
typedef struct { DWORD cb, PageFaultCount; u64 PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage,
                 QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage, PrivateUsage; } PMC_EX;
static BOOL WINAPI K32GetProcessMemoryInfo(HANDLE h, PMC_EX *out, DWORD cb)
{
    kproc_info k;
    if (!out || cb < 72) { set_err(24); return 0; }
    if (!find(pid_of(h), &k)) { set_err(6); return 0; }
    PMC_EX m;
    memset(&m, 0, sizeof m);
    m.cb = cb < sizeof m ? 72 : sizeof m;
    m.WorkingSetSize = m.PeakWorkingSetSize = k.ws_pages << 12;
    m.PagefileUsage = m.PeakPagefileUsage = m.PrivateUsage = k.commit_pages << 12;
    memcpy(out, &m, cb < sizeof m ? 72 : sizeof m);
    return 1;
}
static DWORD image_name(HANDLE h, wchar *buf, DWORD n, int base)
{
    kproc_info k;
    if (!buf || !n) return 0;
    if (!find(pid_of(h), &k)) { set_err(6); return 0; }
    wchar tmp[260];
    put_w(tmp, base ? k.name : k.path[0] ? k.path : k.name, 260);
    DWORD i = 0;
    for (; tmp[i] && i < n - 1; i++) buf[i] = tmp[i];
    buf[i] = 0;
    return i;
}
static DWORD WINAPI K32GetModuleBaseNameW(HANDLE h, void *mod, wchar *buf, DWORD n) { (void)mod; return image_name(h, buf, n, 1); }
static DWORD WINAPI K32GetModuleFileNameExW(HANDLE h, void *mod, wchar *buf, DWORD n) { (void)mod; return image_name(h, buf, n, 0); }
static DWORD WINAPI K32GetProcessImageFileNameW(HANDLE h, wchar *buf, DWORD n) { return image_name(h, buf, n, 0); }
static DWORD name_a(HANDLE h, char *buf, DWORD n, int base)
{
    wchar w[260];
    if (!buf || !n || !image_name(h, w, 260, base)) return 0;
    size_t k = utf16_to_utf8(w, wcslen(w), buf, n - 1);
    buf[k] = 0;
    return (DWORD)k;
}
static DWORD WINAPI K32GetModuleBaseNameA(HANDLE h, void *mod, char *buf, DWORD n) { (void)mod; return name_a(h, buf, n, 1); }
static DWORD WINAPI K32GetModuleFileNameExA(HANDLE h, void *mod, char *buf, DWORD n) { (void)mod; return name_a(h, buf, n, 0); }
static DWORD WINAPI K32GetProcessImageFileNameA(HANDLE h, char *buf, DWORD n) { return name_a(h, buf, n, 0); }
static BOOL WINAPI QueryFullProcessImageNameW(HANDLE h, DWORD flags, wchar *buf, DWORD *n)
{
    (void)flags;
    if (!n) return 0;
    DWORD r = image_name(h, buf, *n, 0);
    if (!r) return 0;
    *n = r;
    return 1;
}
static BOOL WINAPI QueryFullProcessImageNameA(HANDLE h, DWORD flags, char *buf, DWORD *n)
{
    (void)flags;
    if (!n) return 0;
    DWORD r = name_a(h, buf, *n, 0);
    if (!r) return 0;
    *n = r;
    return 1;
}
typedef struct { DWORD cb; u64 CommitTotal, CommitLimit, CommitPeak, PhysicalTotal, PhysicalAvailable, SystemCache, KernelTotal, KernelPaged,
                 KernelNonpaged, PageSize; DWORD HandleCount, ProcessCount, ThreadCount; } PERFINFO_;
static BOOL WINAPI K32GetPerformanceInfo(PERFINFO_ *p, DWORD cb)
{
    if (!p || cb < sizeof *p) { set_err(24); return 0; }
    memset(p, 0, sizeof *p);
    p->cb = sizeof *p; p->PageSize = 4096;
    p->PhysicalTotal = sys_proc_info(2); p->PhysicalAvailable = sys_proc_info(3);
    p->CommitTotal = p->PhysicalTotal - p->PhysicalAvailable; p->CommitLimit = p->PhysicalTotal; p->CommitPeak = p->CommitTotal;
    int n = 0;
    kproc_info *k = take(&n);
    if (k) { p->ProcessCount = (DWORD)n; for (int i = 0; i < n; i++) { p->ThreadCount += k[i].threads; p->HandleCount += (DWORD)k[i].handles; } proc_free(k); }
    return 1;
}

#define E(n) { #n, (void *)n }
static const export_t psapi_k32[] = {
    E(CreateToolhelp32Snapshot), E(K32EnumProcesses), E(K32GetModuleBaseNameA), E(K32GetModuleBaseNameW), E(K32GetModuleFileNameExA),
    E(K32GetModuleFileNameExW), E(K32GetPerformanceInfo), E(K32GetProcessImageFileNameA), E(K32GetProcessImageFileNameW),
    E(K32GetProcessMemoryInfo), E(Module32FirstW), E(Module32NextW), E(Process32First), E(Process32FirstW), E(Process32Next),
    E(Process32NextW), E(QueryFullProcessImageNameA), E(QueryFullProcessImageNameW),
    { NULL, NULL }
};
USER_DLL(psapi_k32, "kernel32.dll", psapi_k32);
static const export_t psapi_exports[] = {
    { "EnumProcesses", (void *)K32EnumProcesses }, { "GetModuleBaseNameA", (void *)K32GetModuleBaseNameA },
    { "GetModuleBaseNameW", (void *)K32GetModuleBaseNameW }, { "GetModuleFileNameExA", (void *)K32GetModuleFileNameExA },
    { "GetModuleFileNameExW", (void *)K32GetModuleFileNameExW }, { "GetPerformanceInfo", (void *)K32GetPerformanceInfo },
    { "GetProcessImageFileNameA", (void *)K32GetProcessImageFileNameA }, { "GetProcessImageFileNameW", (void *)K32GetProcessImageFileNameW },
    { "GetProcessMemoryInfo", (void *)K32GetProcessMemoryInfo },
    { NULL, NULL }
};
USER_DLL(psapi, "psapi.dll", psapi_exports);
