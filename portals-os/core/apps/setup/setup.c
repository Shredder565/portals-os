/*
 * setup.c - "Install Portals" (portals-setup.exe): puts Portals on a built-in disk of this
 * computer, repairs its start-up, or takes it off again.
 *
 * The pages: what to do -> which disk (by name, size and what is on it) -> all of
 * it or its free space -> exactly what will be erased, with a box to tick -> the
 * work -> done. The rules that keep other people's data safe are enforced by the
 * kernel (drivers/setup/README.md); this program shows what it says, word for word,
 * and copies the files: the new partitions already have drive letters then, and
 * the disk's partition table changes only after everything is there.
 *
 * What is copied: C:\PORTALS\APPS, SYSTEM, FONTS and SYSWOW64 (from the installation stick), the
 * kernel and the Portals Boot Manager to Portals' own EFI system partition. Settings, accounts
 * and files of the stick stay on the stick: the first start asks for an account.
 *
 * It needs an administrator and asks for one ("runas"). The kernel log gets every
 * page and where its buttons are (tests/setup reads them).
 */
#include "ui.h"
#include <shellapi.h>
#include <shlobj.h>
#include "../../drivers/setup/setup_abi.h"

/* setup.h (kernel): what is in a partition */
#define PC_WINDOWS 1
#define PC_CRYPT   4
#define PC_PORTALS 32
#define PC_ESP     64

#define W 860
#define H 620
#define SIDE 210

static su64 sys(su64 op, su64 arg, void *buf, su64 size)
{
    register su64 r10 __asm__("r10") = op, rdx __asm__("rdx") = arg, r8 __asm__("r8") = (su64)buf, r9 __asm__("r9") = size, rax __asm__("rax") = SETUP_SYS;
    __asm__ volatile("syscall" : "+r"(rax), "+r"(r10), "+r"(rdx), "+r"(r8), "+r"(r9) : : "rcx", "r11", "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5");
    return rax;
}

/* ---- state -------------------------------------------------------------------------- */
enum { P_HOME, P_DISK, P_HOW, P_CONFIRM, P_RUN, P_DONE, P_FAIL };
static const char *page_id[] = { "home", "disk", "how", "confirm", "run", "done", "fail" };
enum { DO_INSTALL, DO_REPAIR, DO_REMOVE };
enum { H_DO = 1, H_DISKSEL, H_HOWSEL, H_NEXT, H_BACK, H_TICK, H_CANCEL, H_RESTART, H_CLOSE, H_RESCAN };

typedef struct { RECT r; int id, arg, on; char name[40]; } Hit;
static Hit hits[40];
static int nhits, hot = -1, focus = -1;
static HWND win;
static Canvas cv;
static int page, job, how, sel = -1, tick, scroll, seen_all, list_h, list_view, first_disk;
#define DISKS_SEEN 4                                       /* cards that fit; the wheel or the arrow keys show the others */
static su_info info;
static struct { su_disk d; int no; } disks[16];
static int ndisks;
static su_plan plan;
static su64 need;                                          /* bytes to copy */
static WCHAR fail_text[400], step_text[120], note_text[500];
static volatile LONG cancel, running, permille;

static void wide(const char *s, WCHAR *o, int n) { if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, o, n)) o[0] = 0; }
static const char *utf8(const WCHAR *s) { static char b[4][400]; static int k; k = (k + 1) & 3; if (!WideCharToMultiByte(CP_UTF8, 0, s, -1, b[k], 400, NULL, NULL)) b[k][0] = 0; return b[k]; }

static void hit(int x, int y, int w, int h, int id, int arg, int on, const char *name)
{
    if (nhits >= 40) return;
    Hit *p = &hits[nhits++];
    SetRect(&p->r, x, y, x + w, y + h);
    p->id = id; p->arg = arg; p->on = on;
    lstrcpynA(p->name, name, sizeof p->name);
}
static int lit(void) { return hot == nhits - 1 && hits[nhits - 1].on; }
static void ring(int x, int y, int w, int h, float r) { if (focus == nhits - 1) cv_round_line(&cv, (float)x - 3, (float)y - 3, (float)w + 6, (float)h + 6, r + 3, 2, T.accent, 255); }

static void button(int x, int y, int w, const WCHAR *t, int id, int primary, int on, const char *name)
{
    hit(x, y, w, 36, id, 0, on, name);
    u32 c = primary ? T.accent : T.panel2;
    if (lit()) c = primary ? T.accent_hi : T.hover;
    cv_round(&cv, (float)x, (float)y, (float)w, 36, 6, c, on ? 255 : 90);
    if (!primary) cv_round_line(&cv, (float)x, (float)y, (float)w, 36, 6, 1, T.border, on ? 255 : 90);
    cv_text_in(&cv, ui_font(14, primary), x, y, w, 36, t, !on ? T.dim : primary ? T.accent_text : T.text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    ring(x, y, w, 36, 6);
}
static int para(HFONT f, int x, int y, int w, const WCHAR *t, u32 col)
{
    RECT r = { x, y, x + w, y + 1000 };
    HGDIOBJ o = SelectObject(cv.dc, f);
    DrawTextW(cv.dc, t, -1, &r, DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX);
    SelectObject(cv.dc, o);
    int h = r.bottom - r.top;
    cv_text_in(&cv, f, x, y, w, h + 2, t, col, DT_WORDBREAK | DT_NOPREFIX);
    return h;
}
static void card(int x, int y, int w, int h, int id, int arg, int on, int chosen, int icon, const WCHAR *title, const WCHAR *l1, const WCHAR *l2, const char *name)
{
    hit(x, y, w, h, id, arg, on, name);
    cv_round(&cv, (float)x, (float)y, (float)w, (float)h, 8, chosen ? T.sel : lit() ? T.hover : T.panel, 255);
    cv_round_line(&cv, (float)x, (float)y, (float)w, (float)h, 8, chosen ? 2 : 1, chosen ? T.accent : T.border, 255);
    ui_icon(&cv, icon, (float)(x + 18), (float)(y + h / 2 - 16), 32, on ? T.accent : T.dim, NULL);
    cv_text_in(&cv, ui_font(15, 1), x + 68, y + 12, w - 84, 22, title, on ? T.text : T.dim, DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    cv_text_in(&cv, ui_font(13, 0), x + 68, y + 36, w - 84, 18, l1, T.dim, DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    if (l2) cv_text_in(&cv, ui_font(12, 0), x + 68, y + 56, w - 84, h - 60, l2, on ? T.dim : T.text, DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);
    ring(x, y, w, h, 8);
}

/* ---- looking at the disks ------------------------------------------------------------- */
static void scan(void)
{
    ndisks = 0; sel = -1; first_disk = 0;
    for (int i = 0; i < 64 && ndisks < 16; i++) {
        su64 e = sys(SU_DISKS, (su64)i, &disks[ndisks].d, sizeof(su_disk));
        if (e) break;
        disks[ndisks].no = i;
        su_disk *d = &disks[ndisks++].d;
        ui_log("[setup] disk %s: %s %s, %u MB, %s: %s%s%s\n", d->name, d->model, d->serial, (unsigned)(d->bytes >> 20), d->table, d->what,
               d->flags & SUD_WHOLE_OK ? "; whole ok" : "", d->flags & SUD_FREE_OK ? "; free ok" : "");
        if (d->why_not_whole[0]) ui_log("[setup] disk %s, whole: %s\n", d->name, d->why_not_whole);
        if (d->why_not_free[0]) ui_log("[setup] disk %s, free: %s\n", d->name, d->why_not_free);
    }
}
static int usable(const su_disk *d)
{
    if (job == DO_INSTALL) return (d->flags & (SUD_WHOLE_OK | SUD_FREE_OK)) != 0;
    if (job == DO_REPAIR) return (d->flags & SUD_PORTALS) != 0;
    return (d->flags & SUD_PORTALS) && !(d->flags & SUD_RUNNING);
}

/* ---- the files ---------------------------------------------------------------------------- */
static const WCHAR *trees[] = { L"PORTALS\\APPS", L"PORTALS\\SYSTEM", L"PORTALS\\FONTS", L"PORTALS\\SYSWOW64" };        /* (the last only where it was built) */
static su64 copied;
static BYTE *cbuf, *vbuf;
#define CB 262144

static int fail(const WCHAR *what, DWORD e)
{
    if (!fail_text[0]) wsprintfW(fail_text, L"%s (error %u).", what, (unsigned)e);
    return 0;
}
/* Copy one file and read it back. */
static int copy_file(const WCHAR *from, const WCHAR *to)
{
    WCHAR m[MAX_PATH + 40];
    HANDLE a = CreateFileW(from, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL), b;
    if (a == INVALID_HANDLE_VALUE) { DWORD e = GetLastError(); wsprintfW(m, L"%s could not be read", from); return fail(m, e); }
    b = CreateFileW(to, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    int ok = b != INVALID_HANDLE_VALUE;
    DWORD e = ok ? 0 : GetLastError(), n = 0, k;
    while (ok && ReadFile(a, cbuf, CB, &n, NULL) && n) {
        if (!WriteFile(b, cbuf, n, &k, NULL) || k != n) { e = GetLastError(); ok = 0; }
        copied += n;
        if (need) InterlockedExchange(&permille, (LONG)(100 + copied * 800 / need));
        if (cancel) { ok = 0; e = ERROR_CANCELLED; }
    }
    if (ok) {                                             /* the same bytes? */
        SetFilePointer(a, 0, NULL, FILE_BEGIN); SetFilePointer(b, 0, NULL, FILE_BEGIN);
        for (;;) {
            DWORD n2 = 0;
            if (!ReadFile(a, cbuf, CB, &n, NULL) || !ReadFile(b, vbuf, CB, &n2, NULL) || n != n2) { ok = 0; e = ERROR_READ_FAULT; break; }
            if (!n) break;
            for (DWORD i = 0; i < n; i++) if (cbuf[i] != vbuf[i]) { ok = 0; e = ERROR_CRC; break; }
            if (!ok) break;
        }
    }
    CloseHandle(a);
    if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
    if (!ok) { wsprintfW(m, L"%s could not be written", to); return fail(m, e); }
    return 1;
}
static int walk(const WCHAR *from, const WCHAR *to, su64 *count)       /* to NULL: only add up the sizes */
{
    WCHAR p[MAX_PATH], q[MAX_PATH];
    WIN32_FIND_DATAW f;
    if (lstrlenW(from) > 200) return 1;
    if (to) CreateDirectoryW(to, NULL);
    wsprintfW(p, L"%s\\*", from);
    HANDLE h = FindFirstFileW(p, &f);
    if (h == INVALID_HANDLE_VALUE) return 1;                         /* no such folder: nothing to copy */
    int ok = 1;
    do {
        if (!lstrcmpW(f.cFileName, L".") || !lstrcmpW(f.cFileName, L"..") || lstrlenW(f.cFileName) > 50) continue;
        wsprintfW(p, L"%s\\%s", from, f.cFileName);
        if (to) wsprintfW(q, L"%s\\%s", to, f.cFileName);
        if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ok = walk(p, to ? q : NULL, count);
        else if (to) ok = copy_file(p, q);
        else *count += (su64)f.nFileSizeHigh << 32 | ((f.nFileSizeLow + 4095) & ~4095u);
    } while (ok && FindNextFileW(h, &f));
    FindClose(h);
    return ok;
}
static int put_text(const WCHAR *path, const char *t)
{
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD n = 0, k = (DWORD)lstrlenA(t);
    int ok = f != INVALID_HANDLE_VALUE && WriteFile(f, t, k, &n, NULL) && n == k;
    DWORD e = ok ? 0 : GetLastError();
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    return ok ? 1 : fail(path, e);
}
static int exists(const WCHAR *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }

/* The kernel's file: an installed Portals keeps a copy; on the stick it is what the stick starts. (On a stick with GRUB
 * \EFI\BOOT\BOOTX64.EFI is something else: look at what is in it.) */
static int is_core(const WCHAR *p)
{
    HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    DWORD n;
    int found = 0, keep = 0;
    static const char mark[] = "[portals] UEFI firmware:";
    while (!found && ReadFile(f, cbuf + keep, CB - 64, &n, NULL) && n) {
        n += (DWORD)keep;
        for (DWORD i = 0; !found && i + sizeof mark - 1 <= n; i++) { DWORD k = 0; while (k < sizeof mark - 1 && cbuf[i + k] == (BYTE)mark[k]) k++; found = k == sizeof mark - 1; }
        keep = n < 32 ? (int)n : 32;
        MoveMemory(cbuf, cbuf + n - keep, keep);
    }
    CloseHandle(f);
    return found;
}
static int find_core(WCHAR *out, char root)
{
    WCHAR p[MAX_PATH];
    if (root) { wsprintfW(p, L"%c:\\PORTALS\\SYSTEM\\core.efi", root); if (is_core(p)) { lstrcpyW(out, p); return 1; } }
    static const WCHAR *at[] = { L"C:\\PORTALS\\SYSTEM\\core.efi", L"C:\\EFI\\PortalsCore\\BOOTX64.EFI", L"C:\\EFI\\BOOT\\BOOTX64.EFI" };
    for (int i = 0; i < 3; i++) if (is_core(at[i])) { lstrcpyW(out, at[i]); return 1; }
    return 0;
}
static int find_mgr(WCHAR *out, char root)
{
    if (root) { wsprintfW(out, L"%c:\\PORTALS\\SYSTEM\\portalsboot.efi", root); if (exists(out)) return 1; }
    lstrcpyW(out, L"C:\\PORTALS\\SYSTEM\\portalsboot.efi"); if (exists(out)) return 1;
    lstrcpyW(out, L"C:\\EFI\\Portals\\portalsboot.efi"); return exists(out);
}

/* Everything the firmware needs, to Portals' EFI system partition. */
static int boot_files(char esp, char root, const char *root_guid)
{
    WCHAR core[MAX_PATH], mgr[MAX_PATH], d[MAX_PATH];
    static const WCHAR *dirs[] = { L"EFI", L"EFI\\BOOT", L"EFI\\Portals", L"EFI\\PortalsCore" };
    char cfg[160];
    if (!find_core(core, root) || !find_mgr(mgr, root)) return fail(L"The Portals kernel or the boot manager is not on the installation stick", 2);
    for (int i = 0; i < 4; i++) { wsprintfW(d, L"%c:\\%s", esp, dirs[i]); CreateDirectoryW(d, NULL); }
    wsprintfW(d, L"%c:\\EFI\\PortalsCore\\BOOTX64.EFI", esp); if (!copy_file(core, d)) return 0;
    wsprintfW(d, L"%c:\\EFI\\Portals\\portalsboot.efi", esp); if (!copy_file(mgr, d)) return 0;
    wsprintfW(d, L"%c:\\EFI\\BOOT\\BOOTX64.EFI", esp); if (!copy_file(mgr, d)) return 0;      /* where the firmware looks without a boot entry */
    wsprintfA(cfg, "# written by Portals setup: the partition Portals is on\nroot=%s\n", root_guid);
    wsprintfW(d, L"%c:\\EFI\\PortalsCore\\CORE.CFG", esp); if (!put_text(d, cfg)) return 0;
    wsprintfW(d, L"%c:\\EFI\\Portals\\entries.conf", esp);
    return put_text(d, "# written by Portals setup\ndefault portals-core\nmenu-timeout 5\nentry portals-core\n  title Portals\n  kind app\n  path \\EFI\\PortalsCore\\BOOTX64.EFI\n");
}

/* ---- the work (a thread) --------------------------------------------------------------------- */
static void say(const WCHAR *t, int pm) { lstrcpynW(step_text, t, 120); if (pm >= 0) InterlockedExchange(&permille, pm); ui_log("[setup] step: %s\n", utf8(t)); PostMessageW(win, WM_APP, 0, 0); }
static const WCHAR *explain(su64 e)
{
    static WCHAR t[120];
    switch (e) {
    case 5: return L"An administrator is needed.";
    case 19: return L"The old partition table could not be saved on the installation stick (is it write-protected or full?). Nothing was changed.";
    case 31: return L"The disk reported an error.";
    case 112: return L"There is not enough room on this disk.";
    case 170: return L"Files on this disk are open in another program. Close them and try again. Nothing was changed.";
    case 1006: return L"The disk is not as it was when you confirmed. Nothing was changed. Start again.";
    }
    wsprintfW(t, L"The kernel refused (error %u).", (unsigned)e);
    return t;
}
static void boot_entry(int disk)
{
    su_step b;
    ZeroMemory(&b, sizeof b);
    b.disk = (su32)disks[disk].no;
    su64 e = sys(SU_BOOTVAR, 1, &b, sizeof b);
    ui_log("[setup] boot entry: %s (%u)\n", e ? "not possible" : "written", (unsigned)e);
    if (e) lstrcatW(note_text, L"This computer's firmware did not take a boot entry; it will find Portals by itself, or you choose the disk in the firmware's boot menu. ");
}
static int install(int disk)
{
    su_step s;
    WCHAR a[MAX_PATH], b[MAX_PATH];
    ZeroMemory(&s, sizeof s);
    s.id = plan.id;
    say(L"Formatting the new partitions", 20);
    su64 e = sys(SU_FORMAT, 0, &s, sizeof s);
    if (e) { lstrcpyW(fail_text, explain(e)); return 0; }
    ui_log("[setup] new volumes: %c: (start-up) and %c: (Portals, %s); old table in %s\n", s.esp, s.root, s.part_text, s.backup);
    say(L"Copying Portals", 100);
    copied = 0;
    wsprintfW(b, L"%c:\\PORTALS", s.root); CreateDirectoryW(b, NULL);
    int ok = 1;
    for (int i = 0; ok && i < 4; i++) { wsprintfW(a, L"C:\\%s", trees[i]); if (i == 3 && !exists(a)) break; wsprintfW(b, L"%c:\\%s", s.root, trees[i]); ok = walk(a, b, NULL); }
    if (ok) {
        say(L"Installing the boot manager", 900);
        WCHAR core[MAX_PATH], mgr[MAX_PATH];
        ok = find_core(core, 0) && find_mgr(mgr, 0) ? 1 : fail(L"The Portals kernel or the boot manager is not on the installation stick", 2);
        if (ok) { wsprintfW(b, L"%c:\\PORTALS\\SYSTEM\\core.efi", s.root); if (lstrcmpiW(core, L"C:\\PORTALS\\SYSTEM\\core.efi")) ok = copy_file(core, b); }
        if (ok) { wsprintfW(b, L"%c:\\PORTALS\\SYSTEM\\portalsboot.efi", s.root); if (!exists(b)) ok = copy_file(mgr, b); }
        ok = ok && boot_files(s.esp, s.root, s.part_text);
        wsprintfW(b, L"%c:\\PORTALS\\SETUP", s.root); CreateDirectoryW(b, NULL);
        wide(s.backup, a, MAX_PATH);
        wsprintfW(b, L"%c:\\PORTALS\\SETUP\\old-partition-table.bak", s.root);
        ok = ok && copy_file(a, b);
        wsprintfW(b, L"%c:\\PORTALS\\STARTUP.TXT", s.root); ok = ok && put_text(b, "desktop\r\n");
        wsprintfW(b, L"%c:\\PORTALS\\OOBE.TXT", s.root); ok = ok && put_text(b, "The first start asks for the first account.\r\n");
    }
    if (!ok || cancel) {
        e = sys(SU_ABORT, 0, NULL, 0);
        ui_log("[setup] given up (%u)\n", (unsigned)e);
        return 0;
    }
    say(L"Writing the partition table", 960);
    e = sys(SU_COMMIT, 0, &s, sizeof s);
    if (e) { lstrcpyW(fail_text, explain(e)); sys(SU_ABORT, 0, NULL, 0); return 0; }
    say(L"Telling the firmware", 980);
    boot_entry(disk);
    return 1;
}
static int repair(int disk)
{
    su_part p;
    char esp = 0, root = 0, guid[40] = "";
    int have_esp = 0;
    say(L"Looking at the disk", 50);
    if (disks[disk].d.flags & SUD_DAMAGED) {
        su64 e = sys(SU_HEAL, (su64)disks[disk].no, NULL, 0);
        ui_log("[setup] partition table healed: %u\n", (unsigned)e);
        if (e) { lstrcpyW(fail_text, explain(e)); return 0; }
        lstrcatW(note_text, L"One copy of the partition table was damaged and was written again. ");
    }
    for (int i = 0; i < 200 && !sys(SU_PARTS, (su64)disks[disk].no << 16 | (su64)i, &p, sizeof p); i++) {
        if (!(p.flags & PC_PORTALS)) continue;
        if (p.flags & PC_ESP) { have_esp = 1; esp = p.letter; continue; }
        root = p.letter;
        wsprintfA(guid, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", p.guid[3], p.guid[2], p.guid[1], p.guid[0], p.guid[5], p.guid[4], p.guid[7], p.guid[6],
                  p.guid[8], p.guid[9], p.guid[10], p.guid[11], p.guid[12], p.guid[13], p.guid[14], p.guid[15]);
    }
    if (!guid[0]) { lstrcpyW(fail_text, L"The Portals partition is not on this disk any more."); return 0; }
    if (!have_esp) { lstrcpyW(fail_text, L"Portals' EFI system partition is missing. Portals has to be installed again."); return 0; }
    if (plan.mode == SUM_ESP) {                                     /* it could not be read: formatted anew, as confirmed */
        su_step s;
        ZeroMemory(&s, sizeof s);
        s.id = plan.id;
        su64 e = sys(SU_FORMAT, 0, &s, sizeof s);
        if (e) { lstrcpyW(fail_text, explain(e)); return 0; }
        esp = s.esp;
    }
    if (!esp) { lstrcpyW(fail_text, L"Portals' EFI system partition cannot be read. Choose \"Repair start-up\" again to have it formatted."); return 0; }
    say(L"Installing the boot manager", 500);
    if (!boot_files(esp, root, guid)) return 0;
    HANDLE v = CreateFileW((WCHAR[]){ (WCHAR)esp, ':', '\\', 'E', 'F', 'I', '\\', 'P', 'o', 'r', 't', 'a', 'l', 's', 'C', 'o', 'r', 'e', '\\', 'C', 'O', 'R', 'E', '.', 'C', 'F', 'G', 0 }, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (v != INVALID_HANDLE_VALUE) { FlushFileBuffers(v); CloseHandle(v); }
    say(L"Telling the firmware", 900);
    boot_entry(disk);
    return 1;
}
static int take_off(void)
{
    su_step s;
    ZeroMemory(&s, sizeof s);
    s.id = plan.id;
    say(L"Removing Portals' partitions", 300);
    su64 e = sys(SU_COMMIT, 0, &s, sizeof s);
    if (e) { lstrcpyW(fail_text, explain(e)); return 0; }
    return 1;
}
static DWORD WINAPI work(void *arg)
{
    int d = (int)(INT_PTR)arg;
    int ok = job == DO_INSTALL ? install(d) : job == DO_REPAIR ? repair(d) : take_off();
    if (!ok && cancel) lstrcpyW(fail_text, L"Cancelled. The disk's partition table was not changed.");
    PostMessageW(win, WM_APP + 1, (WPARAM)ok, 0);
    return 0;
}

/* ---- pages ------------------------------------------------------------------------------------------ */
static void redraw(void) { InvalidateRect(win, NULL, FALSE); }
static void draw(void);
static void log_page(void)
{
    POINT o = { 0, 0 };
    ClientToScreen(win, &o);
    ui_log("[setup] page %s\n", page_id[page]);
    for (int i = 0; i < nhits; i++) if (hits[i].on) ui_log("[setup] hit %s at %d,%d\n", hits[i].name, (int)(o.x + (hits[i].r.left + hits[i].r.right) / 2), (int)(o.y + (hits[i].r.top + hits[i].r.bottom) / 2));
    ui_log("[setup] page %s ready\n", page_id[page]);
}
static void refresh(void) { draw(); redraw(); log_page(); }
static void go(int p) { page = p; hot = focus = -1; scroll = 0; refresh(); }

static void do_plan(int mode)
{
    ZeroMemory(&plan, sizeof plan);
    plan.mode = (su32)mode; plan.disk = (su32)disks[sel].no; plan.need = need;
    su64 e = sys(SU_PLAN, 0, &plan, sizeof plan);
    fail_text[0] = 0; tick = 0; seen_all = 0;
    if (e) { lstrcpyW(fail_text, explain(e)); ui_log("[setup] plan refused: %u\n", (unsigned)e); go(P_FAIL); return; }
    for (su32 i = 0; i < plan.lines; i++) ui_log("[setup] shown: %s\n", plan.line[i]);
    go(P_CONFIRM);
}
static void start_work(void)
{
    if (running) return;
    running = 1; cancel = 0; permille = 0; fail_text[0] = note_text[0] = step_text[0] = 0;
    go(P_RUN);
    SetTimer(win, 1, 200, NULL);
    CloseHandle(CreateThread(NULL, 0, work, (void *)(INT_PTR)sel, 0, NULL));
}
/* Repair: a start-up partition that can be read is only written to; else it must be formatted, which is shown first. */
static void plan_repair(void)
{
    su_part p;
    int unreadable = 0, any = 0;
    for (int i = 0; i < 200 && !sys(SU_PARTS, (su64)disks[sel].no << 16 | (su64)i, &p, sizeof p); i++)
        if ((p.flags & PC_PORTALS) && (p.flags & PC_ESP)) { any = 1; unreadable = !p.letter; }
    ZeroMemory(&plan, sizeof plan);
    if (any && unreadable && !(disks[sel].d.flags & SUD_DAMAGED)) { do_plan(SUM_ESP); return; }
    /* nothing is formatted: no plan of the kernel's; say what will be written */
    lstrcpyA(plan.line[plan.lines++], "WRITTEN AGAIN: the boot manager, the kernel and their settings on Portals' own EFI system partition");
    if (disks[sel].d.flags & SUD_DAMAGED) lstrcpyA(plan.line[plan.lines++], "WRITTEN AGAIN: the damaged copy of the partition table, from the good one");
    if (info.vars) lstrcpyA(plan.line[plan.lines++], "WRITTEN AGAIN: the firmware's boot entry \"Portals\"");
    lstrcpyA(plan.line[plan.lines++], "KEPT: the Portals partition with your files, and every other partition");
    tick = 0; seen_all = 0;
    for (su32 i = 0; i < plan.lines; i++) ui_log("[setup] shown: %s\n", plan.line[i]);
    go(P_CONFIRM);
}

static void title(const WCHAR *t, const WCHAR *sub, int *y)
{
    int x = SIDE + 32, w = W - SIDE - 64;
    cv_text(&cv, ui_font(24, 1), x, 28, t, T.text);
    *y = 70 + para(ui_font(13, 0), x, 66, w, sub, T.dim) + 12;
}
static void draw(void)
{
    static const WCHAR *steps[] = { L"What to do", L"Which disk", L"How", L"Confirm", L"Working", L"Done" };
    int x = SIDE + 32, w = W - SIDE - 64, y, by = H - 60;
    WCHAR t[400], a[200], b[200], c[60];
    cv_size(&cv, W, H);
    nhits = 0;
    cv_fill(&cv, 0, 0, W, H, T.bg);
    cv_fill(&cv, 0, 0, SIDE, H, T.panel);
    cv_fill(&cv, SIDE - 1, 0, 1, H, T.border);
    ui_icon(&cv, IC_DRIVE, 28, 28, 40, T.accent, NULL);
    cv_text(&cv, ui_font(17, 1), 28, 80, L"Portals setup", T.text);
    int at = page == P_FAIL ? 5 : page;
    for (int i = 0; i < 6; i++) {
        int sy = 128 + i * 34;
        cv_circle(&cv, 38, (float)(sy + 9), 6, i <= at ? T.accent : T.border, 255);
        cv_text(&cv, ui_font(13, i == at), 58, sy, steps[i], i == at ? T.text : T.dim);
    }
    switch (page) {
    case P_HOME:
        title(L"Portals on this computer", !(info.disk_drives & 4) ? L"Portals was not started from a disk it can read (a CD, for example). To install, write Portals to a USB stick and start from that." :
              L"Nothing on any disk is changed before you have seen exactly what will happen and confirmed it.", &y);
        {
            int on = (info.disk_drives & 4) != 0;
            card(x, y, w, 84, H_DO, DO_INSTALL, on && !info.installed, 0, IC_DRIVE, L"Install Portals", info.installed ? L"This Portals is installed already." : L"On a whole disk, or in free space next to Windows or Linux", NULL, "install"); y += 98;
            card(x, y, w, 84, H_DO, DO_REPAIR, on, 0, IC_SETTINGS, L"Repair start-up", L"The computer does not start Portals any more", L"Puts the boot manager, the kernel and the firmware's entry back. Your files are not touched.", "repair"); y += 98;
            card(x, y, w, 84, H_DO, DO_REMOVE, on && !info.installed, 0, IC_DELETE, L"Remove Portals", info.installed ? L"Start from the installation stick to do this." : L"Takes Portals off a disk; everything else on it stays", NULL, "remove"); y += 98;
        }
        if (info.secure_boot) para(ui_font(13, 1), x, y + 4, w, L"Secure Boot is on. Portals is not signed: turn Secure Boot off in the firmware settings, or the installed Portals will not start.", 0xE0605A);
        button(W - 32 - 110, by, 110, L"Close", H_CLOSE, 0, 1, "close");
        break;
    case P_DISK:
        title(job == DO_INSTALL ? L"Which disk?" : job == DO_REPAIR ? L"Which Portals?" : L"Remove Portals from which disk?", L"Check the name, the size and what is on it.", &y);
        for (int i = first_disk; i < ndisks && i < first_disk + DISKS_SEEN; i++) {
            su_disk *d = &disks[i].d;
            char nm[40];
            int ok = usable(d);
            wide(d->model, a, 200); ui_fmt_size(d->bytes, c); wide(d->name, b, 200);
            wsprintfW(t, L"%s   \x2014   %s", a, c);
            WCHAR l1[300], l2[400];
            wide(d->serial, a, 60);
            wsprintfW(l1, a[0] ? L"%s, serial number %s" : L"%s", b, a);
            wide(d->what, a, 200);
            wsprintfW(l2, L"On it: %s", a[0] ? a : L"?");
            if (!ok) {
                const char *why = job == DO_REMOVE && (d->flags & SUD_RUNNING) ? "Portals is running from this disk. Start from the installation stick to remove it." : job != DO_INSTALL ? "There is no Portals on this disk." : d->why_not_whole;
                wide(why, a, 200); wsprintfW(l2 + lstrlenW(l2), L"\n%s", a);
            }
            wsprintfA(nm, "disk %s", d->name);
            card(x, y, w, 92, H_DISKSEL, i, ok, sel == i, IC_DRIVE, t, l1, l2, nm);
            y += 100;
        }
        if (ndisks > DISKS_SEEN) {
            wsprintfW(t, L"Disks %d to %d of %d (scroll for the others)", first_disk + 1, first_disk + DISKS_SEEN < ndisks ? first_disk + DISKS_SEEN : ndisks, ndisks);
            cv_text_in(&cv, ui_font(12, 0), x, H - 82, w, 16, t, T.dim, DT_RIGHT | DT_SINGLELINE);
        }
        if (!ndisks) para(ui_font(14, 0), x, y, w, L"No disk was found.", T.text);
        button(x, by, 110, L"Back", H_BACK, 0, 1, "back");
        button(x + 122, by, 130, L"Look again", H_RESCAN, 0, 1, "rescan");
        button(W - 32 - 130, by, 130, L"Next", H_NEXT, 1, sel >= 0, "next");
        break;
    case P_HOW: {
        su_disk *d = &disks[sel].d;
        wide(d->model, a, 200); ui_fmt_size(d->bytes, c);
        wsprintfW(t, L"%s, %s", a, c);
        title(L"Whole disk or free space?", t, &y);
        int f = (d->flags & SUD_FREE_OK) != 0, k = (d->flags & SUD_WHOLE_OK) != 0;
        ui_fmt_size(d->free_bytes, c);
        wsprintfW(t, f ? L"%s are free. Everything that is on the disk stays." : L"Not possible on this disk", c);
        wide(d->why_not_free, b, 200);
        card(x, y, w, 104, H_HOWSEL, SUM_FREE, f, how == SUM_FREE, IC_NEWFOLDER, L"Use the free space", t, b, "free"); y += 118;
        wide(k ? d->what : d->why_not_whole, b, 200);
        card(x, y, w, 104, H_HOWSEL, SUM_WHOLE, k, how == SUM_WHOLE, IC_DELETE, L"Erase the whole disk", k ? L"Everything on it is lost:" : L"Not possible on this disk", b, "whole"); y += 118;
        button(x, by, 110, L"Back", H_BACK, 0, 1, "back");
        button(W - 32 - 130, by, 130, L"Next", H_NEXT, 1, (how == SUM_FREE && f) || (how == SUM_WHOLE && k), "next");
        break;
    }
    case P_CONFIRM: {
        su_disk *d = &disks[sel].d;
        int er = (int)plan.erases;
        wide(d->model, a, 200); wide(d->serial, b, 60); ui_fmt_size(d->bytes, c);
        wsprintfW(t, b[0] ? L"%s, %s, serial number %s" : L"%s, %s", a, c, b);
        title(er ? L"This will be erased for good" : L"Nothing is erased", t, &y);
        int extra = (d->contents & PC_CRYPT) && (d->contents & PC_WINDOWS) && plan.mode == SUM_FREE;
        int top = y, bottom = by - 62 - (extra ? 40 : 0);
        list_view = bottom - top - 16; list_h = (int)plan.lines * 26;
        cv_round(&cv, (float)x, (float)top, (float)w, (float)(bottom - top), 8, T.panel, 255);
        cv_round_line(&cv, (float)x, (float)top, (float)w, (float)(bottom - top), 8, er ? 2 : 1, er ? 0xC0392B : T.border, 255);
        cv_clip(&cv, x + 2, top + 6, w - 4, bottom - top - 12);
        for (int i = 0; i < (int)plan.lines; i++) {
            int ly = top + 8 + i * 26 - scroll;
            wide(plan.line[i], b, 200);
            cv_text_in(&cv, ui_font(13, i < er), x + 16, ly, w - 32, 24, b, i < er ? (T.dark ? 0xFF8A80 : 0xB3261E) : T.text, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        cv_unclip(&cv);
        if (scroll + list_view >= er * 26) seen_all = 1;
        if (list_h > list_view) cv_text_in(&cv, ui_font(12, 0), x, bottom + 2, w, 16, seen_all ? L"" : L"Scroll down to see all of it.", T.dim, DT_RIGHT | DT_SINGLELINE);
        if (extra) para(ui_font(12, 0), x, bottom + 6, w, L"Windows on this disk is encrypted with BitLocker. Have its recovery key at hand: Windows may ask for it once after the start-up order changed.", T.text);
        int ty = by - 44;
        hit(x, ty, w, 28, H_TICK, 0, seen_all, "tick");
        cv_round(&cv, (float)x, (float)(ty + 4), 20, 20, 4, tick ? T.accent : T.panel2, 255);
        cv_round_line(&cv, (float)x, (float)(ty + 4), 20, 20, 4, 1, T.border, 255);
        if (tick) ui_icon(&cv, IC_CHECK, (float)(x + 2), (float)(ty + 6), 16, T.accent_text, NULL);
        cv_text_in(&cv, ui_font(14, 1), x + 32, ty, w - 32, 28, er ? L"I have read the list. Erase what it says, on this disk." : L"I have read the list. Go ahead on this disk.", seen_all ? T.text : T.dim, DT_SINGLELINE | DT_VCENTER);
        ring(x, ty, w, 28, 4);
        button(x, by, 110, L"Back", H_BACK, 0, 1, "back");
        button(W - 32 - 170, by, 170, job == DO_REMOVE ? L"Remove Portals" : job == DO_REPAIR ? L"Repair" : er ? L"Erase and install" : L"Install", H_NEXT, 1, tick && seen_all, "go");
        break;
    }
    case P_RUN:
        title(job == DO_INSTALL ? L"Installing Portals" : job == DO_REPAIR ? L"Repairing the start-up" : L"Removing Portals", job == DO_INSTALL ? L"Leave the installation stick in. The disk's partition table is changed at the very end." : L"One moment.", &y);
        cv_round(&cv, (float)x, (float)(y + 30), (float)w, 10, 5, T.panel2, 255);
        if (permille) cv_round(&cv, (float)x, (float)(y + 30), (float)(w * permille / 1000 < 10 ? 10 : w * permille / 1000), 10, 5, T.accent, 255);
        cv_text(&cv, ui_font(14, 0), x, y, step_text, T.text);
        wsprintfW(t, L"%d%%", (int)permille / 10);
        cv_text_in(&cv, ui_font(14, 0), x, y, w, 20, t, T.dim, DT_RIGHT | DT_SINGLELINE);
        if (job == DO_INSTALL) button(W - 32 - 110, by, 110, L"Cancel", H_CANCEL, 0, !cancel && permille < 900, "cancel");
        break;
    case P_DONE:
        title(job == DO_INSTALL ? L"Portals is installed" : job == DO_REPAIR ? L"Repaired" : L"Portals is removed",
              job == DO_INSTALL ? L"Take the installation stick out and restart. The first start asks for your name and password." :
              job == DO_REPAIR ? L"The boot manager, the kernel and the start-up settings are in place again." : L"Its space on the disk is free now; everything else is as it was.", &y);
        if (note_text[0]) y += para(ui_font(13, 0), x, y, w, note_text, T.text) + 10;
        if (info.secure_boot && job != DO_REMOVE) para(ui_font(13, 1), x, y, w, L"Turn Secure Boot off in the firmware settings, or Portals will not start.", T.dark ? 0xFF8A80 : 0xB3261E);
        button(x, by, 110, L"Close", H_CLOSE, 0, 1, "close");
        if (job != DO_REMOVE) button(W - 32 - 150, by, 150, L"Restart now", H_RESTART, 1, 1, "restart");
        break;
    case P_FAIL:
        title(L"That did not work", L"What went wrong:", &y);
        para(ui_font(15, 0), x, y, w, fail_text, T.text);
        button(x, by, 130, L"Start again", H_BACK, 0, 1, "again");
        button(W - 32 - 110, by, 110, L"Close", H_CLOSE, 1, 1, "close");
        break;
    }
}

static void click(int i)
{
    if (i < 0 || i >= nhits || !hits[i].on) return;
    Hit h = hits[i];
    switch (h.id) {
    case H_DO: job = h.arg; how = 0; scan(); go(P_DISK); break;
    case H_RESCAN: scan(); go(P_DISK); break;
    case H_DISKSEL: sel = h.arg; refresh(); break;
    case H_HOWSEL: how = h.arg; refresh(); break;
    case H_TICK: tick = !tick; refresh(); break;
    case H_BACK:
        if (page == P_CONFIRM) sys(SU_ABORT, 0, NULL, 0);
        if (page == P_CONFIRM && job == DO_INSTALL) go(P_HOW);
        else if (page == P_HOW || page == P_CONFIRM) go(P_DISK);
        else { sys(SU_INFO, 0, &info, sizeof info); go(P_HOME); }
        break;
    case H_NEXT:
        if (page == P_DISK) {
            if (job == DO_INSTALL) { how = disks[sel].d.flags & SUD_FREE_OK ? SUM_FREE : 0; go(P_HOW); }
            else if (job == DO_REMOVE) do_plan(SUM_REMOVE);
            else plan_repair();
        } else if (page == P_HOW) do_plan(how);
        else if (page == P_CONFIRM && tick && seen_all) start_work();
        break;
    case H_CANCEL: InterlockedExchange(&cancel, 1); refresh(); break;
    case H_RESTART: ui_power(1); break;
    case H_CLOSE: DestroyWindow(win); break;
    }
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); cv_show(&cv, dc, 0, 0); EndPaint(h, &ps); return 0; }
    case WM_MOUSEMOVE: {
        int k = -1;
        for (int i = 0; i < nhits; i++) if (pt_in((short)LOWORD(lp), (short)HIWORD(lp), &hits[i].r)) k = i;
        if (k != hot) { hot = k; draw(); redraw(); }
        return 0;
    }
    case WM_LBUTTONUP: for (int i = nhits - 1; i >= 0; i--) if (pt_in((short)LOWORD(lp), (short)HIWORD(lp), &hits[i].r)) { click(i); break; } return 0;
    case WM_MOUSEWHEEL:
        if (page == P_DISK && ndisks > DISKS_SEEN) {
            int n = first_disk + ((short)HIWORD(wp) < 0 ? 1 : -1);
            if (n >= 0 && n + DISKS_SEEN <= ndisks) { first_disk = n; focus = -1; refresh(); }
        }
        if (page == P_CONFIRM && list_h > list_view) {
            scroll -= (short)HIWORD(wp) / 3;
            if (scroll > list_h - list_view) scroll = list_h - list_view;
            if (scroll < 0) scroll = 0;
            draw(); redraw();
        }
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_TAB && nhits) { int d = GetKeyState(VK_SHIFT) < 0 ? nhits - 1 : 1, k = focus < 0 ? (d == 1 ? nhits - 1 : 0) : focus; for (int i = 0; i < nhits; i++) { k = (k + d) % nhits; if (hits[k].on) break; } focus = k; draw(); redraw(); }
        else if (wp == VK_SPACE || wp == VK_RETURN) click(focus);              /* nothing starts by just pressing Enter: a button must be chosen */
        else if (wp == VK_DOWN || wp == VK_NEXT) SendMessageW(h, WM_MOUSEWHEEL, MAKEWPARAM(0, (WORD)-120), 0);
        else if (wp == VK_UP || wp == VK_PRIOR) SendMessageW(h, WM_MOUSEWHEEL, MAKEWPARAM(0, 120), 0);
        return 0;
    case WM_TIMER: if (page == P_RUN) { draw(); redraw(); } return 0;
    case WM_SETTINGCHANGE: theme_load(); draw(); redraw(); return 0;
    case WM_APP: if (page == P_RUN) refresh(); return 0;
    case WM_APP + 1:
        KillTimer(h, 1);
        running = 0; permille = 1000;
        ui_log("[setup] %s %s%s\n", job == DO_INSTALL ? "install" : job == DO_REPAIR ? "repair" : "remove", wp ? "DONE" : "FAILED: ", wp ? "" : utf8(fail_text));
        go(wp ? P_DONE : P_FAIL);
        return 0;
    case WM_CLOSE:
        if (running) { if (job == DO_INSTALL && permille < 900) cancel = 1; return 0; }      /* not in the middle of it */
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show)
{
    (void)prev; (void)show;
    if (!IsUserAnAdmin()) {
        WCHAR me[MAX_PATH];
        GetModuleFileNameW(NULL, me, MAX_PATH);
        if (cmdl && !lstrcmpiA(cmdl, "elevated")) return 1;                 /* asked once already */
        ui_log("[setup] asking for an administrator\n");
        ShellExecuteW(NULL, L"runas", me, L"elevated", NULL, SW_SHOWNORMAL);
        return 0;
    }
    cbuf = HeapAlloc(GetProcessHeap(), 0, CB); vbuf = HeapAlloc(GetProcessHeap(), 0, CB);
    if (!cbuf || !vbuf) return 1;
    theme_load();
    sys(SU_INFO, 0, &info, sizeof info);
    for (int i = 0; i < 4; i++) { WCHAR p[60]; wsprintfW(p, L"C:\\%s", trees[i]); walk(p, NULL, &need); }
    ui_log("[setup] %u MB to copy; firmware variables %s, Secure Boot %s%s\n", (unsigned)(need >> 20), info.vars ? "yes" : "no", info.secure_boot ? "on" : "off", info.installed ? ", installed system" : "");
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"PortalsSetup"; wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    RECT r = { 0, 0, W, H };
    DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, st, FALSE);
    int ww = r.right - r.left, wh = r.bottom - r.top, x = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, y = (GetSystemMetrics(SM_CYSCREEN) - 48 - wh) / 2;
    win = CreateWindowExW(0, L"PortalsSetup", L"Install Portals", st, x > 0 ? x : 0, y > 0 ? y : 0, ww, wh, NULL, NULL, inst, NULL);
    draw();
    ShowWindow(win, SW_SHOW);
    SetForegroundWindow(win);
    go(P_HOME);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    if (page == P_CONFIRM) sys(SU_ABORT, 0, NULL, 0);
    return 0;
}
