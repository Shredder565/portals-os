/*
 * taskmgr.exe - the Portals Task Manager on Portals Core.
 *
 * Processes: every process with its CPU share, memory (working set), threads
 * and PID, read once a second with NtQuerySystemInformation
 * (SystemProcessInformation); "End task" is TerminateProcess. Performance:
 * the processor (GetSystemTimes), every logical processor on its own
 * (SystemProcessorPerformanceInformation) and memory (GlobalMemoryStatusEx)
 * as graphs of the last minute. Services: what the service control manager
 * knows (EnumServicesStatusEx), with Start and Stop; a standard user's Task
 * Manager offers to start again as administrator for that.
 * Ctrl+Shift+Esc (the shell's hot key) opens it; "/services" and
 * "/performance" open on that page.
 */
#include "ui.h"
#include <tlhelp32.h>
#include <shellapi.h>
#include <shlobj.h>

typedef struct { DWORD pid, threads, handles; WCHAR name[64]; ULONGLONG cpu_100ns, ws, priv; int cpu_x10, seen, bits32; } Proc;   /* cpu_x10: tenths of a percent */
static Proc procs[256];
static int nprocs, order[256], sel_pid = -1, sort_col = 0, sort_desc, scroll, hot = -1, tab, hot_tab = -1, hot_btn;
static ULONGLONG last_tick;
static int cpu_hist[60], mem_hist[60], nhist, cpu_now, mem_now, ncpu = 1;
#define MAXCORE 32
static int core_hist[MAXCORE][60], core_now[MAXCORE];
static ULONGLONG core_idle[MAXCORE], core_total[MAXCORE];
/* services */
typedef struct { WCHAR name[64], display[96]; DWORD state, pid, start, controls; } Svc;
static Svc svcs[128];
static int nsvcs, sel_svc = -1, svc_scroll, hot_svcbtn;
static WCHAR sel_svc_name[64];
static RECT rc_svcstart, rc_svcstop;
#define NTAB 3
static ULONGLONG last_idle, last_busy;
static HWND hMain;
static Canvas cv;
static int CW, CH;
#define NAV_W 176
#define HEAD_H 34
#define ROW_H 30
#define TOP_H 64
static RECT rc_end, rc_tab[NTAB], col_r[5];
static unsigned long long list_sig;
static char *u8(const WCHAR *w) { static char b[4][200]; static int k; k = (k + 1) & 3; WideCharToMultiByte(CP_UTF8, 0, w, -1, b[k], 200, NULL, NULL); b[k][199] = 0; return b[k]; }

typedef LONG (WINAPI *nqsi_fn)(ULONG, void *, ULONG, ULONG *);
static int is_32bit(DWORD pid)                                /* a 32-bit program: "(32 bit)" behind its name */
{
    BOOL w = FALSE;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) { IsWow64Process(h, &w); CloseHandle(h); }
    return w;
}
static void sample(void)
{
    static nqsi_fn nq;
    static BYTE *buf;
    if (!nq) nq = (nqsi_fn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    if (!buf) buf = HeapAlloc(GetProcessHeap(), 0, 256 * 1024);
    ULONGLONG now = GetTickCount64(), dt = last_tick ? now - last_tick : 0;
    ULONG ret = 0;
    for (int i = 0; i < nprocs; i++) procs[i].seen = 0;
    if (nq && buf && nq(5 /* SystemProcessInformation */, buf, 256 * 1024, &ret) == 0) {
        for (BYTE *e = buf; ; e += *(ULONG *)e) {
            DWORD pid = (DWORD)*(ULONGLONG *)(e + 0x50);
            ULONGLONG cpu = *(ULONGLONG *)(e + 0x28) + *(ULONGLONG *)(e + 0x30);
            int at = -1;
            for (int i = 0; i < nprocs; i++) if (procs[i].pid == pid) at = i;
            if (at < 0 && nprocs < 256) { at = nprocs++; ZeroMemory(&procs[at], sizeof procs[at]); procs[at].pid = pid; procs[at].cpu_100ns = cpu; procs[at].bits32 = is_32bit(pid); }
            if (at >= 0) {
                Proc *p = &procs[at];
                const WCHAR *nm = *(const WCHAR **)(e + 0x40);
                int nl = *(USHORT *)(e + 0x38) / 2;
                if (nl > 63) nl = 63;
                if (nm) { CopyMemory(p->name, nm, (SIZE_T)nl * 2); p->name[nl] = 0; }
                p->threads = 0; p->handles = *(ULONG *)(e + 0x60);
                p->ws = *(ULONGLONG *)(e + 0x98); p->priv = *(ULONGLONG *)(e + 0xC8);
                p->cpu_x10 = dt ? (int)((cpu - p->cpu_100ns) / 10 / (dt * (ULONGLONG)ncpu)) : 0;    /* 100 ns over ms over CPUs -> tenths of a percent */
                if (p->cpu_x10 > 1000) p->cpu_x10 = 1000;
                p->cpu_100ns = cpu;
                p->seen = 1;
            }
            if (!*(ULONG *)e) break;
        }
    }
    /* thread counts from the toolhelp snapshot (SystemProcessInformation carries no thread array here) */
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe;
        pe.dwSize = sizeof pe;
        if (Process32FirstW(s, &pe)) do { for (int i = 0; i < nprocs; i++) if (procs[i].pid == pe.th32ProcessID) procs[i].threads = pe.cntThreads; } while (Process32NextW(s, &pe));
        CloseHandle(s);
    }
    int n = 0;
    for (int i = 0; i < nprocs; i++) if (procs[i].seen) procs[n++] = procs[i];
    nprocs = n;
    last_tick = now;
    /* the whole machine */
    FILETIME fi, fk, fu;
    if (GetSystemTimes(&fi, &fk, &fu)) {
        ULONGLONG idle = (ULONGLONG)fi.dwHighDateTime << 32 | fi.dwLowDateTime, k = (ULONGLONG)fk.dwHighDateTime << 32 | fk.dwLowDateTime,
                  u = (ULONGLONG)fu.dwHighDateTime << 32 | fu.dwLowDateTime, busy = k + u - idle;
        ULONGLONG di = idle - last_idle, db = busy - last_busy;
        cpu_now = last_idle && di + db ? (int)(db * 100 / (di + db)) : 0;
        last_idle = idle; last_busy = busy;
    }
    /* every logical processor: idle and total time since the last sample */
    {
        static ULONGLONG pp[MAXCORE * 6];
        ULONG got = 0;
        int nc = ncpu > MAXCORE ? MAXCORE : ncpu;
        if (nq && nq(8 /* SystemProcessorPerformanceInformation */, pp, (ULONG)(nc * 48), &got) == 0) {
            for (int i = 0; i < nc; i++) {
                ULONGLONG idle = pp[i * 6], total = pp[i * 6 + 1] + pp[i * 6 + 2];
                ULONGLONG di = idle - core_idle[i], dtot = total - core_total[i];
                int v = core_total[i] && dtot ? 100 - (int)(di * 100 / dtot) : 0;
                core_now[i] = v < 0 ? 0 : v > 100 ? 100 : v;
                core_idle[i] = idle; core_total[i] = total;
                MoveMemory(core_hist[i], core_hist[i] + 1, 59 * sizeof(int));
                core_hist[i][59] = core_now[i];
            }
        }
    }
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    mem_now = ms.ullTotalPhys ? (int)((ms.ullTotalPhys - ms.ullAvailPhys) * 100 / ms.ullTotalPhys) : 0;
    if (nhist < 60) nhist++;
    MoveMemory(cpu_hist, cpu_hist + 1, 59 * sizeof(int)); MoveMemory(mem_hist, mem_hist + 1, 59 * sizeof(int));
    cpu_hist[59] = cpu_now; mem_hist[59] = mem_now;
}
/* ---- services (the service control manager) ---------------------------------- */
static void svc_scan(void)
{
    static BYTE buf[48 * 1024];
    DWORD need = 0, count = 0, resume = 0;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE);
    nsvcs = 0;
    if (!scm) return;
    if (EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL, buf, sizeof buf, &need, &count, &resume, NULL)) {
        ENUM_SERVICE_STATUS_PROCESSW *e = (ENUM_SERVICE_STATUS_PROCESSW *)buf;
        for (DWORD i = 0; i < count && nsvcs < 128; i++) {
            Svc *v = &svcs[nsvcs++];
            lstrcpynW(v->name, e[i].lpServiceName, 64); lstrcpynW(v->display, e[i].lpDisplayName ? e[i].lpDisplayName : e[i].lpServiceName, 96);
            v->state = e[i].ServiceStatusProcess.dwCurrentState; v->pid = e[i].ServiceStatusProcess.dwProcessId;
            v->controls = e[i].ServiceStatusProcess.dwControlsAccepted; v->start = 0xFFFFFFFF;
            SC_HANDLE sh = OpenServiceW(scm, v->name, SERVICE_QUERY_CONFIG);
            if (sh) {
                static BYTE cb[4096];
                DWORD cn = 0;
                if (QueryServiceConfigW(sh, (QUERY_SERVICE_CONFIGW *)cb, sizeof cb, &cn)) v->start = ((QUERY_SERVICE_CONFIGW *)cb)->dwStartType;
                CloseServiceHandle(sh);
            }
        }
    }
    CloseServiceHandle(scm);
    for (int i = 1; i < nsvcs; i++) for (int j = i; j > 0 && lstrcmpiW(svcs[j].name, svcs[j - 1].name) < 0; j--) { Svc t = svcs[j]; svcs[j] = svcs[j - 1]; svcs[j - 1] = t; }
    sel_svc = -1;
    for (int i = 0; i < nsvcs; i++) if (sel_svc_name[0] && !lstrcmpiW(svcs[i].name, sel_svc_name)) sel_svc = i;
}
static const WCHAR *svc_state(DWORD s)
{
    return s == SERVICE_RUNNING ? L"Running" : s == SERVICE_STOPPED ? L"Stopped" : s == SERVICE_START_PENDING ? L"Starting" : s == SERVICE_STOP_PENDING ? L"Stopping" :
           s == SERVICE_PAUSED ? L"Paused" : L"Changing";
}
static int svc_rows(void) { return (CH - TOP_H - HEAD_H - 8) / ROW_H; }
static void svc_log(void)
{
    POINT o = { 0, 0 };
    ClientToScreen(hMain, &o);
    int run = 0;
    for (int i = 0; i < nsvcs; i++) run += svcs[i].state == SERVICE_RUNNING;
    ui_log("[taskmgr] %d services, %d running\n", nsvcs, run);
    for (int i = svc_scroll; i < nsvcs && i < svc_scroll + svc_rows(); i++)
        ui_log("[taskmgr] service %s state %s pid %u%s at %d,%d\n", u8(svcs[i].name), u8(svc_state(svcs[i].state)), (unsigned)svcs[i].pid, i == sel_svc ? " selected" : "",
               (int)(o.x + NAV_W + 120), (int)(o.y + TOP_H + HEAD_H + 4 + (i - svc_scroll) * ROW_H + ROW_H / 2));
    ui_log("[taskmgr] button svcstart at %d,%d\n", (int)(o.x + (rc_svcstart.left + rc_svcstart.right) / 2), (int)(o.y + (rc_svcstart.top + rc_svcstart.bottom) / 2));
    ui_log("[taskmgr] button svcstop at %d,%d\n", (int)(o.x + (rc_svcstop.left + rc_svcstop.right) / 2), (int)(o.y + (rc_svcstop.top + rc_svcstop.bottom) / 2));
    ui_log("[taskmgr] services listed\n");
}
/* start (1) or stop (0) the selected service */
static void svc_control(int start)
{
    if (sel_svc < 0 || sel_svc >= nsvcs) return;
    Svc *v = &svcs[sel_svc];
    DWORD e = 0;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE sh = scm ? OpenServiceW(scm, v->name, start ? SERVICE_START : SERVICE_STOP) : NULL;
    if (!sh) e = GetLastError();
    else if (start) { if (!StartServiceW(sh, 0, NULL)) e = GetLastError(); }
    else { SERVICE_STATUS st; if (!ControlService(sh, SERVICE_CONTROL_STOP, &st)) e = GetLastError(); }
    if (sh) CloseServiceHandle(sh);
    if (scm) CloseServiceHandle(scm);
    ui_log("[taskmgr] service %s %s: %s (%u)\n", u8(v->name), start ? "start" : "stop", e ? "failed" : "ok", (unsigned)e);
    if (e == ERROR_ACCESS_DENIED) {
        if (MessageBoxW(hMain, L"Starting and stopping services needs an administrator.\n\nOpen Task Manager again as administrator?", L"Task Manager", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            WCHAR me[MAX_PATH];
            GetModuleFileNameW(NULL, me, MAX_PATH);
            ui_log("[taskmgr] restarting elevated\n");
            SetPropW(hMain, L"PortalsLeaving", (HANDLE)1);
            if ((INT_PTR)ShellExecuteW(hMain, L"runas", me, L"/services /elevated", NULL, SW_SHOWNORMAL) > 32) DestroyWindow(hMain);
            else RemovePropW(hMain, L"PortalsLeaving");
        }
    } else if (e) {
        WCHAR m[200];
        wsprintfW(m, L"The service '%s' could not be %s (error %u).", v->display, start ? L"started" : L"stopped", (unsigned)e);
        MessageBoxW(hMain, m, L"Task Manager", MB_OK | MB_ICONWARNING);
    }
}

static int cmp(int a, int b)
{
    Proc *x = &procs[a], *y = &procs[b];
    int r = 0;
    switch (sort_col) {
    case 0: r = lstrcmpiW(x->name, y->name); break;
    case 1: r = x->pid < y->pid ? -1 : x->pid > y->pid; break;
    case 2: r = x->cpu_x10 - y->cpu_x10; break;
    case 3: r = x->ws < y->ws ? -1 : x->ws > y->ws; break;
    case 4: r = (int)x->threads - (int)y->threads; break;
    }
    if (sort_desc) r = -r;
    if (!r) r = x->pid < y->pid ? -1 : x->pid > y->pid;
    return r;
}
static void sort(void)
{
    for (int i = 0; i < nprocs; i++) order[i] = i;
    for (int i = 1; i < nprocs; i++) { int v = order[i], j = i; while (j > 0 && cmp(v, order[j - 1]) < 0) { order[j] = order[j - 1]; j--; } order[j] = v; }
}
static int rows_vis(void) { return (CH - TOP_H - HEAD_H - 8) / ROW_H; }
static void log_list(void)
{
    POINT o = { 0, 0 };
    ClientToScreen(hMain, &o);
    ui_log("[taskmgr] %d processes, cpu %d%%, memory %d%%\n", nprocs, cpu_now, mem_now);
    for (int i = scroll; i < nprocs && i < scroll + rows_vis(); i++) {
        Proc *p = &procs[order[i]];
        ui_log("[taskmgr] process %s%s pid %u at %d,%d\n", u8(p->name), p->bits32 ? " (32 bit)" : "", (unsigned)p->pid, (int)(o.x + NAV_W + 120), (int)(o.y + TOP_H + HEAD_H + (i - scroll) * ROW_H + ROW_H / 2));
    }
    ui_log("[taskmgr] button endtask at %d,%d\n", (int)(o.x + (rc_end.left + rc_end.right) / 2), (int)(o.y + (rc_end.top + rc_end.bottom) / 2));
    static const char *tid[NTAB] = { "processes", "performance", "services" };
    for (int i = 0; i < NTAB; i++) ui_log("[taskmgr] tab %s at %d,%d\n", tid[i], (int)(o.x + 80), (int)(o.y + (rc_tab[i].top + rc_tab[i].bottom) / 2));
}

static void graph(int x, int y, int w, int h, const int *hist, u32 col)
{
    cv_round(&cv, (float)x, (float)y, (float)w, (float)h, 6, T.dark ? 0x17100B : 0xFFFFFF, 255);
    cv_round_line(&cv, (float)x, (float)y, (float)w, (float)h, 6, 1, T.border, 255);
    for (int i = 1; i < 4; i++) cv_fill(&cv, x + 1, y + h * i / 4, w - 2, 1, mix(T.panel, T.border, 140));
    for (int i = 1; i < 6; i++) cv_fill(&cv, x + w * i / 6, y + 1, 1, h - 2, mix(T.panel, T.border, 140));
    cv_clip(&cv, x + 1, y + 1, w - 2, h - 2);
    float px = 0, py = 0;
    for (int i = 60 - nhist; i < 60; i++) {
        float fx = x + (float)(w - 1) * i / 59, fy = y + h - 2 - (float)(h - 4) * hist[i] / 100;
        int ix = (int)fx, nx = i < 59 ? (int)(x + (float)(w - 1) * (i + 1) / 59) : ix + 1;
        if (i > 60 - nhist) {
            for (int c = (int)px; c < ix; c++) {                 /* the area under the line */
                float t = (c - px) / (fx - px > 0 ? fx - px : 1), yy = py + (fy - py) * t;
                cv_fill_a(&cv, c, (int)yy, 1, y + h - (int)yy, col, 46);
            }
            cv_line(&cv, px, py, fx, fy, 1.8f, col, 255);
        }
        (void)nx;
        px = fx; py = fy;
    }
    cv_unclip(&cv);
}

static void draw(void)
{
    RECT rc;
    GetClientRect(hMain, &rc);
    CW = rc.right; CH = rc.bottom;
    cv_size(&cv, CW, CH);
    HFONT f = ui_font(13, 0), fs = ui_font(12, 0);
    cv_fill(&cv, 0, 0, CW, CH, T.bg);
    /* the rail */
    cv_fill(&cv, 0, 0, NAV_W, CH, T.panel);
    cv_fill(&cv, NAV_W - 1, 0, 1, CH, T.border);
    static const WCHAR *tn[NTAB] = { L"Processes", L"Performance", L"Services" };
    static const int ti[NTAB] = { IC_LIST, IC_CHART, IC_GEAR };
    for (int i = 0; i < NTAB; i++) {
        SetRect(&rc_tab[i], 8, 14 + i * 46, NAV_W - 8, 14 + i * 46 + 42);
        if (tab == i) { cv_round(&cv, 8, (float)rc_tab[i].top, (float)(NAV_W - 16), 42, 6, T.sel, 255); cv_round(&cv, 8, (float)(rc_tab[i].top + 12), 3, 18, 1.5f, T.accent, 255); }
        else if (hot_tab == i) cv_round(&cv, 8, (float)rc_tab[i].top, (float)(NAV_W - 16), 42, 6, T.hover, 255);
        ui_icon(&cv, ti[i], 24, (float)(rc_tab[i].top + 11), 20, T.text, NULL);
        cv_text(&cv, ui_font(13, tab == i), 58, rc_tab[i].top + 12, tn[i], T.text);
    }
    WCHAR t[120];
    int x0 = NAV_W;
    if (tab == 0) {
        cv_text(&cv, ui_font(20, 1), x0 + 24, 18, L"Processes", T.text);
        SetRect(&rc_end, CW - 24 - 120, 16, CW - 24, 48);
        int can = sel_pid >= 0;
        cv_round(&cv, (float)rc_end.left, (float)rc_end.top, 120, 32, 5, !can ? T.hover : hot_btn ? T.accent_hi : T.accent, 255);
        ui_icon(&cv, IC_ENDTASK, (float)(rc_end.left + 14), (float)(rc_end.top + 9), 14, can ? T.accent_text : T.dim, NULL);
        cv_text(&cv, ui_font(13, can), rc_end.left + 38, rc_end.top + 7, L"End task", can ? T.accent_text : T.dim);
        wsprintfW(t, L"%d processes     CPU %d%%     Memory %d%%", nprocs, cpu_now, mem_now);
        cv_text_in(&cv, fs, x0 + 170, 26, rc_end.left - x0 - 190, 18, t, T.dim, DT_RIGHT | DT_SINGLELINE);
        /* columns */
        int lw = CW - x0 - 16;
        int wn = lw - 90 - 90 - 110 - 90;
        if (wn < 160) wn = 160;
        SetRect(&col_r[0], x0 + 8, TOP_H, x0 + 8 + wn, TOP_H + HEAD_H);
        SetRect(&col_r[1], col_r[0].right, TOP_H, col_r[0].right + 90, TOP_H + HEAD_H);
        SetRect(&col_r[2], col_r[1].right, TOP_H, col_r[1].right + 90, TOP_H + HEAD_H);
        SetRect(&col_r[3], col_r[2].right, TOP_H, col_r[2].right + 110, TOP_H + HEAD_H);
        SetRect(&col_r[4], col_r[3].right, TOP_H, col_r[3].right + 90, TOP_H + HEAD_H);
        static const WCHAR *cn[5] = { L"Name", L"PID", L"CPU", L"Memory", L"Threads" };
        cv_fill(&cv, x0, TOP_H, CW - x0, HEAD_H, T.panel);
        cv_fill(&cv, x0, TOP_H, CW - x0, 1, T.border);
        cv_fill(&cv, x0, TOP_H + HEAD_H - 1, CW - x0, 1, T.border);
        for (int c = 0; c < 5; c++) {
            if (c == 0) cv_text(&cv, fs, col_r[c].left + 44, TOP_H + 9, cn[c], T.dim);
            else cv_text_in(&cv, fs, col_r[c].left, TOP_H + 9, col_r[c].right - col_r[c].left - 12, 18, cn[c], T.dim, DT_RIGHT | DT_SINGLELINE);
            if (sort_col == c) cv_round(&cv, (float)(col_r[c].left + (c ? 10 : 12)), (float)(TOP_H + HEAD_H - 4), (float)(col_r[c].right - col_r[c].left - 22), 2, 1, T.accent, 255);
        }
        cv_clip(&cv, x0, TOP_H + HEAD_H, CW - x0, CH - TOP_H - HEAD_H);
        for (int i = scroll; i < nprocs; i++) {
            Proc *p = &procs[order[i]];
            int ry = TOP_H + HEAD_H + 4 + (i - scroll) * ROW_H;
            if (ry > CH) break;
            if ((int)p->pid == sel_pid) cv_round(&cv, (float)(x0 + 8), (float)ry, (float)(CW - x0 - 20), ROW_H - 2, 5, T.sel, 255);
            else if (hot == i) cv_round(&cv, (float)(x0 + 8), (float)ry, (float)(CW - x0 - 20), ROW_H - 2, 5, T.hover, 255);
            WCHAR app[64];
            ui_app_title(p->name, app, 64);
            ui_icon(&cv, ui_icon_for_exe(p->name), (float)(col_r[0].left + 12), (float)(ry + 4), 20, T.text, app);
            WCHAR shown[80];
            wsprintfW(shown, L"%s%s", p->name, p->bits32 ? L" (32 bit)" : L"");
            cv_text_in(&cv, f, col_r[0].left + 44, ry + 5, col_r[0].right - col_r[0].left - 50, 20, shown, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
            wsprintfW(t, L"%u", (unsigned)p->pid);
            cv_text_in(&cv, f, col_r[1].left, ry + 5, 78, 20, t, T.dim, DT_RIGHT | DT_SINGLELINE);
            wsprintfW(t, L"%d.%d%%", p->cpu_x10 / 10, p->cpu_x10 % 10);
            if (p->cpu_x10 >= 10) cv_round(&cv, (float)(col_r[2].left + 16), (float)(ry + 3), 68, ROW_H - 8, 4, T.accent, p->cpu_x10 > 500 ? 150 : 40 + p->cpu_x10 / 5);
            cv_text_in(&cv, f, col_r[2].left, ry + 5, 78, 20, t, T.text, DT_RIGHT | DT_SINGLELINE);
            ui_fmt_size(p->ws, t);
            cv_text_in(&cv, f, col_r[3].left, ry + 5, 98, 20, t, T.text, DT_RIGHT | DT_SINGLELINE);
            wsprintfW(t, L"%u", (unsigned)p->threads);
            cv_text_in(&cv, f, col_r[4].left, ry + 5, 78, 20, t, T.dim, DT_RIGHT | DT_SINGLELINE);
        }
        cv_unclip(&cv);
    } else if (tab == 1) {
        cv_text(&cv, ui_font(20, 1), x0 + 24, 18, L"Performance", T.text);
        int gw = CW - x0 - 48, nc = ncpu > MAXCORE ? MAXCORE : ncpu;
        int cols = nc <= 4 ? nc : nc <= 8 ? 4 : 8, crows = (nc + cols - 1) / cols;
        int avail = CH - TOP_H - 28 * 3 - 22 * 2 - 30;
        int ch = avail / 5;                               /* a small graph per processor */
        if (ch < 44) ch = 44;
        if (ch > 84) ch = 84;
        int gh = (avail - crows * (ch + 8)) / 2;
        if (gh < 70) gh = 70;
        int y = TOP_H;
        MEMORYSTATUSEX ms;
        ms.dwLength = sizeof ms;
        GlobalMemoryStatusEx(&ms);
        WCHAR a[40], b[40];
        cv_text(&cv, ui_font(15, 1), x0 + 24, y, L"CPU", T.text);
        wsprintfW(t, L"%d%%   \x00B7   %d logical processor%s   \x00B7   %d processes", cpu_now, ncpu, ncpu == 1 ? L"" : L"s", nprocs);
        cv_text_in(&cv, f, x0 + 120, y + 2, gw - 96, 18, t, T.dim, DT_RIGHT | DT_SINGLELINE);
        graph(x0 + 24, y + 28, gw, gh, cpu_hist, T.accent);
        y += 28 + gh + 10;
        cv_text(&cv, fs, x0 + 24, y, L"Logical processors", T.dim);
        y += 20;
        int cw = (gw - (cols - 1) * 8) / cols;
        for (int i = 0; i < nc; i++) {
            int gx = x0 + 24 + (i % cols) * (cw + 8), gy = y + (i / cols) * (ch + 8);
            graph(gx, gy, cw, ch, core_hist[i], T.accent);
            wsprintfW(t, L"CPU %d   %d%%", i, core_now[i]);
            cv_text(&cv, ui_font(11, 0), gx + 8, gy + 5, t, T.dim);
        }
        y += crows * (ch + 8) + 14;
        cv_text(&cv, ui_font(15, 1), x0 + 24, y, L"Memory", T.text);
        ui_fmt_size(ms.ullTotalPhys - ms.ullAvailPhys, a); ui_fmt_size(ms.ullTotalPhys, b);
        wsprintfW(t, L"%d%%   \x00B7   %s of %s in use", mem_now, a, b);
        cv_text_in(&cv, f, x0 + 120, y + 2, gw - 96, 18, t, T.dim, DT_RIGHT | DT_SINGLELINE);
        graph(x0 + 24, y + 28, gw, gh, mem_hist, 0x6FA86A);
        y += 28 + gh + 10;
        ULONGLONG up = GetTickCount64() / 1000;
        wsprintfW(t, L"Up time %u:%02u:%02u   \x00B7   the graphs show the last 60 seconds", (unsigned)(up / 3600), (unsigned)(up / 60 % 60), (unsigned)(up % 60));
        cv_text(&cv, fs, x0 + 24, y, t, T.dim);
    } else {
        cv_text(&cv, ui_font(20, 1), x0 + 24, 18, L"Services", T.text);
        Svc *sv = sel_svc >= 0 && sel_svc < nsvcs ? &svcs[sel_svc] : NULL;
        int can_start = sv && sv->state == SERVICE_STOPPED, can_stop = sv && sv->state == SERVICE_RUNNING;
        SetRect(&rc_svcstop, CW - 24 - 96, 16, CW - 24, 48);
        SetRect(&rc_svcstart, rc_svcstop.left - 10 - 96, 16, rc_svcstop.left - 10, 48);
        cv_round(&cv, (float)rc_svcstart.left, (float)rc_svcstart.top, 96, 32, 5, !can_start ? T.hover : hot_svcbtn == 1 ? T.accent_hi : T.accent, 255);
        cv_text_in(&cv, ui_font(13, can_start), rc_svcstart.left, rc_svcstart.top, 96, 32, L"Start", can_start ? T.accent_text : T.dim, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        cv_round(&cv, (float)rc_svcstop.left, (float)rc_svcstop.top, 96, 32, 5, !can_stop ? T.hover : hot_svcbtn == 2 ? T.press : T.panel2, 255);
        cv_round_line(&cv, (float)rc_svcstop.left, (float)rc_svcstop.top, 96, 32, 5, 1, T.border, 255);
        cv_text_in(&cv, ui_font(13, 0), rc_svcstop.left, rc_svcstop.top, 96, 32, L"Stop", can_stop ? T.text : T.dim, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        int run = 0;
        for (int i = 0; i < nsvcs; i++) run += svcs[i].state == SERVICE_RUNNING;
        wsprintfW(t, L"%d services     %d running", nsvcs, run);
        cv_text_in(&cv, fs, x0 + 170, 26, rc_svcstart.left - x0 - 190, 18, t, T.dim, DT_RIGHT | DT_SINGLELINE);
        int lw = CW - x0 - 16, c0 = x0 + 8, c1 = c0 + (lw - 310) * 4 / 10, c2 = c0 + lw - 310, c3 = c2 + 100, c4 = c3 + 120;
        cv_fill(&cv, x0, TOP_H, CW - x0, HEAD_H, T.panel);
        cv_fill(&cv, x0, TOP_H, CW - x0, 1, T.border);
        cv_fill(&cv, x0, TOP_H + HEAD_H - 1, CW - x0, 1, T.border);
        cv_text(&cv, fs, c0 + 44, TOP_H + 9, L"Name", T.dim);
        cv_text(&cv, fs, c1 + 8, TOP_H + 9, L"Description", T.dim);
        cv_text(&cv, fs, c2 + 8, TOP_H + 9, L"Status", T.dim);
        cv_text(&cv, fs, c3 + 8, TOP_H + 9, L"Start", T.dim);
        cv_text_in(&cv, fs, c4, TOP_H + 9, 78, 18, L"PID", T.dim, DT_RIGHT | DT_SINGLELINE);
        cv_clip(&cv, x0, TOP_H + HEAD_H, CW - x0, CH - TOP_H - HEAD_H);
        for (int i = svc_scroll; i < nsvcs; i++) {
            Svc *v = &svcs[i];
            int ry = TOP_H + HEAD_H + 4 + (i - svc_scroll) * ROW_H;
            if (ry > CH) break;
            if (i == sel_svc) cv_round(&cv, (float)(x0 + 8), (float)ry, (float)(CW - x0 - 20), ROW_H - 2, 5, T.sel, 255);
            else if (hot == i) cv_round(&cv, (float)(x0 + 8), (float)ry, (float)(CW - x0 - 20), ROW_H - 2, 5, T.hover, 255);
            ui_icon(&cv, IC_GEAR, (float)(c0 + 13), (float)(ry + 5), 18, v->state == SERVICE_RUNNING ? T.accent : T.dim, NULL);
            cv_text_in(&cv, f, c0 + 44, ry + 5, c1 - c0 - 50, 20, v->name, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
            cv_text_in(&cv, f, c1 + 8, ry + 5, c2 - c1 - 14, 20, v->display, T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
            cv_circle(&cv, (float)(c2 + 13), (float)(ry + 14), 4, v->state == SERVICE_RUNNING ? 0x6FAE5C : v->state == SERVICE_STOPPED ? T.border : T.accent, 255);
            cv_text(&cv, f, c2 + 24, ry + 5, svc_state(v->state), v->state == SERVICE_RUNNING ? T.text : T.dim);
            cv_text(&cv, f, c3 + 8, ry + 5, v->start == SERVICE_AUTO_START ? L"Automatic" : v->start == SERVICE_DEMAND_START ? L"Manual" : v->start == SERVICE_DISABLED ? L"Disabled" : L"", T.dim);
            if (v->pid) { wsprintfW(t, L"%u", (unsigned)v->pid); cv_text_in(&cv, f, c4, ry + 5, 78, 20, t, T.dim, DT_RIGHT | DT_SINGLELINE); }
        }
        if (!nsvcs) cv_text_in(&cv, f, x0, TOP_H + HEAD_H + 40, CW - x0, 20, L"The service control manager is not running.", T.dim, DT_CENTER | DT_SINGLELINE);
        cv_unclip(&cv);
    }
}
static void redraw(void) { InvalidateRect(hMain, NULL, FALSE); }

static void end_task(void)
{
    if (sel_pid < 0) return;
    Proc *p = NULL;
    for (int i = 0; i < nprocs; i++) if ((int)procs[i].pid == sel_pid) p = &procs[i];
    if (!p) return;
    if (!lstrcmpiW(p->name, L"explorer.exe") || !lstrcmpiW(p->name, L"services.exe") || p->pid == GetCurrentProcessId()) {
        WCHAR m[200];
        wsprintfW(m, L"'%s' is part of Portals. Ending it can make the desktop unusable until the next restart.\n\nEnd it anyway?", p->name);
        if (MessageBoxW(hMain, m, L"Task Manager", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    }
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, p->pid);
    BOOL ok = h && TerminateProcess(h, 1);
    DWORD e = GetLastError();
    if (h) CloseHandle(h);
    ui_log("[taskmgr] end task %s pid %u: %s\n", u8(p->name), (unsigned)p->pid, ok ? "ok" : "failed");
    if (!ok) {
        WCHAR m[200];
        wsprintfW(m, e == 5 ? L"Access is denied: '%s' belongs to the system or another user." : L"'%s' could not be ended.", p->name);
        MessageBoxW(hMain, m, L"Task Manager", MB_OK | MB_ICONWARNING);
    }
    sel_pid = -1;
}
static void refresh(int log)
{
    sample();
    sort();
    unsigned long long sig = (unsigned long long)nprocs * 1000003ull + (unsigned)scroll * 31 + (unsigned)sort_col * 7 + (unsigned)sort_desc;
    for (int i = 0; i < nprocs; i++) sig = sig * 31 + procs[order[i]].pid;
    if (tab == 2) {
        static unsigned long long svc_sig;
        svc_scan();
        unsigned long long g = (unsigned long long)nsvcs * 131 + (unsigned)svc_scroll + (unsigned)(sel_svc + 1) * 7919u;
        for (int i = 0; i < nsvcs; i++) g = g * 31 + svcs[i].state + svcs[i].pid;
        redraw();
        if (log || g != svc_sig) { draw(); svc_log(); }
        svc_sig = g;
        list_sig = sig;
        return;
    }
    redraw();
    if (log || (sig != list_sig && tab == 0)) { draw(); log_list(); }
    list_sig = sig;
}

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: redraw(); return 0;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); draw(); cv_show(&cv, dc, 0, 0); EndPaint(h, &ps); return 0; }
    case WM_TIMER: refresh(0); return 0;
    case WM_MOUSEMOVE: case 0x02A3: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l), nh = -1, nt = -1, nb = 0;
        if (m == WM_MOUSEMOVE) {
            if (tab == 0 && x > NAV_W && y > TOP_H + HEAD_H + 4) { nh = scroll + (y - TOP_H - HEAD_H - 4) / ROW_H; if (nh >= nprocs) nh = -1; }
            if (tab == 2 && x > NAV_W && y > TOP_H + HEAD_H + 4) { nh = svc_scroll + (y - TOP_H - HEAD_H - 4) / ROW_H; if (nh >= nsvcs) nh = -1; }
            for (int i = 0; i < NTAB; i++) if (pt_in(x, y, &rc_tab[i])) nt = i;
            nb = tab == 0 && pt_in(x, y, &rc_end);
        }
        int sb = m == WM_MOUSEMOVE && tab == 2 ? (pt_in(x, y, &rc_svcstart) ? 1 : pt_in(x, y, &rc_svcstop) ? 2 : 0) : 0;
        if (nh != hot || nt != hot_tab || nb != hot_btn || sb != hot_svcbtn) { hot = nh; hot_tab = nt; hot_btn = nb; hot_svcbtn = sb; redraw(); }
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        for (int i = 0; i < NTAB; i++) if (pt_in(x, y, &rc_tab[i]) && m == WM_LBUTTONDOWN) {
            tab = i; hot = -1;
            if (i == 1) { int pk = 0; for (int c = 0; c < ncpu && c < MAXCORE; c++) if (core_now[c] > pk) pk = core_now[c]; ui_log("[taskmgr] tab performance: cpu %d%% memory %d%% (%d samples), %d processor graphs, busiest %d%%\n", cpu_now, mem_now, nhist, ncpu > MAXCORE ? MAXCORE : ncpu, pk); }
            else ui_log("[taskmgr] tab %s\n", i ? "services" : "processes");
            refresh(1);
            return 0;
        }
        if (tab == 2) {
            if (m == WM_LBUTTONDOWN && pt_in(x, y, &rc_svcstart)) { if (sel_svc >= 0 && svcs[sel_svc].state == SERVICE_STOPPED) { svc_control(1); if (IsWindow(h)) refresh(1); } return 0; }
            if (m == WM_LBUTTONDOWN && pt_in(x, y, &rc_svcstop)) { if (sel_svc >= 0 && svcs[sel_svc].state == SERVICE_RUNNING) { svc_control(0); if (IsWindow(h)) refresh(1); } return 0; }
            if (x > NAV_W && y > TOP_H + HEAD_H + 4) {
                int i = svc_scroll + (y - TOP_H - HEAD_H - 4) / ROW_H;
                sel_svc = i < nsvcs ? i : -1;
                if (sel_svc >= 0) lstrcpyW(sel_svc_name, svcs[sel_svc].name); else sel_svc_name[0] = 0;
                refresh(1);
            }
            return 0;
        }
        if (tab != 0) return 0;
        if (m == WM_LBUTTONDOWN && pt_in(x, y, &rc_end)) { end_task(); refresh(1); return 0; }
        if (x > NAV_W && y >= TOP_H && y < TOP_H + HEAD_H && m == WM_LBUTTONDOWN) {
            for (int c = 0; c < 5; c++) if (x >= col_r[c].left && x < col_r[c].right) { if (sort_col == c) sort_desc = !sort_desc; else { sort_col = c; sort_desc = c >= 2; } }
            refresh(1);
            return 0;
        }
        if (x > NAV_W && y > TOP_H + HEAD_H + 4) {
            int i = scroll + (y - TOP_H - HEAD_H - 4) / ROW_H;
            sel_pid = i < nprocs ? (int)procs[order[i]].pid : -1;
            redraw();
        }
        return 0;
    }
    case WM_CONTEXTMENU:
        if (tab == 2 && sel_svc >= 0 && sel_svc < nsvcs) {
            HMENU mn = CreatePopupMenu();
            AppendMenuW(mn, MF_STRING | (svcs[sel_svc].state == SERVICE_STOPPED ? 0 : MF_GRAYED), 1, L"Start");
            AppendMenuW(mn, MF_STRING | (svcs[sel_svc].state == SERVICE_RUNNING ? 0 : MF_GRAYED), 2, L"Stop");
            int c = TrackPopupMenu(mn, TPM_RETURNCMD | TPM_RIGHTBUTTON, (short)LOWORD(l), (short)HIWORD(l), 0, h, NULL);
            DestroyMenu(mn);
            if (c) { svc_control(c == 1); if (IsWindow(h)) refresh(1); }
        }
        if (tab == 0 && sel_pid >= 0) {
            HMENU mn = CreatePopupMenu();
            AppendMenuW(mn, MF_STRING, 1, L"End task");
            int c = TrackPopupMenu(mn, TPM_RETURNCMD | TPM_RIGHTBUTTON, (short)LOWORD(l), (short)HIWORD(l), 0, h, NULL);
            DestroyMenu(mn);
            if (c == 1) { end_task(); refresh(1); }
        }
        return 0;
    case WM_KEYDOWN:
        if (w == VK_F5) {                                  /* refresh now; the log gets every process's CPU time so far */
            refresh(1);
            for (int i = 0; i < nprocs; i++) ui_log("[taskmgr] cpu %s pid %u total %u ms\n", u8(procs[order[i]].name), (unsigned)procs[order[i]].pid, (unsigned)(procs[order[i]].cpu_100ns / 10000));
            ui_log("[taskmgr] cpu listed at %u ms\n", (unsigned)GetTickCount());
        }
        else if (w == VK_DELETE && tab == 0) { end_task(); refresh(1); }
        else if ((w == VK_DOWN || w == VK_UP) && tab == 0 && nprocs) {
            int at = -1;
            for (int i = 0; i < nprocs; i++) if ((int)procs[order[i]].pid == sel_pid) at = i;
            at += w == VK_DOWN ? 1 : -1;
            if (at < 0) at = 0;
            if (at >= nprocs) at = nprocs - 1;
            sel_pid = (int)procs[order[at]].pid;
            if (at < scroll) scroll = at;
            if (at >= scroll + rows_vis()) scroll = at - rows_vis() + 1;
            redraw();
        }
        return 0;
    case WM_MOUSEWHEEL:
        if (tab == 2) {
            svc_scroll -= (short)HIWORD(w) / 120 * 3;
            if (svc_scroll > nsvcs - svc_rows()) svc_scroll = nsvcs - svc_rows();
            if (svc_scroll < 0) svc_scroll = 0;
            refresh(0);
            return 0;
        }
        scroll -= (short)HIWORD(w) / 120 * 3;
        if (scroll > nprocs - rows_vis()) scroll = nprocs - rows_vis();
        if (scroll < 0) scroll = 0;
        refresh(0);
        return 0;
    case WM_SETTINGCHANGE: theme_load(); redraw(); return 0;
    case WM_GETMINMAXINFO: ((MINMAXINFO *)l)->ptMinTrackSize.x = 640; ((MINMAXINFO *)l)->ptMinTrackSize.y = 420; return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show)
{
    (void)prev; (void)show;
    HWND other = FindWindowW(L"PortalsTaskManager", NULL);       /* one Task Manager: bring it to the front */
    if (other && GetPropW(other, L"PortalsLeaving")) { for (int i = 0; i < 40 && IsWindow(other); i++) Sleep(50); other = FindWindowW(L"PortalsTaskManager", NULL); }
    if (other) { SwitchToThisWindow(other, TRUE); return 0; }
    if (cmdl && strstr(cmdl, "/services")) tab = 2;
    if (cmdl && strstr(cmdl, "/performance")) tab = 1;
    theme_load();
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    ncpu = si.dwNumberOfProcessors ? (int)si.dwNumberOfProcessors : 1;
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = MainProc; wc.hInstance = inst; wc.lpszClassName = L"PortalsTaskManager";
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    cv_size(&cv, 8, 8);
    hMain = CreateWindowExW(0, L"PortalsTaskManager", L"Task Manager", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 880, 640, NULL, NULL, inst, NULL);
    sample();
    ShowWindow(hMain, SW_SHOW);
    RECT wr;
    GetWindowRect(hMain, &wr);
    ui_log("[taskmgr] window %p at %d,%d size %dx%d%s\n", hMain, (int)wr.left, (int)wr.top, (int)(wr.right - wr.left), (int)(wr.bottom - wr.top), IsUserAnAdmin() ? " (elevated)" : "");
    refresh(1);
    SetTimer(hMain, 1, 1000, NULL);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
