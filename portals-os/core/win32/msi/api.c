/*
 * api.c - msi.dll: what is installed (the registry, laid out as Windows Installer's), running a package, and the exports.
 *
 *   HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Installer\UserData\S-1-5-18      per machine
 *   HKCU\SOFTWARE\Microsoft\Installer\UserData                                       per user (Windows keeps these in HKLM too)
 *       Products\<code>\InstallProperties, Features, Usage     Components\<id>: <product> = key path     UpgradeCodes\<code>: <product>
 *   ...\Uninstall\{ProductCode}: the entry for "Installed apps"
 *   The package itself is kept (C:\Windows\Installer or %LOCALAPPDATA%\Microsoft\Installer): repair and removal run from it.
 */
#include "msi.h"
#include "engine.h"
#include <shellapi.h>
#include <shlobj.h>
#define EXP
extern UINT msi_outw(const WCHAR *s, WCHAR *o, DWORD *n); extern UINT msi_outa(const WCHAR *s, char *o, DWORD *n);
extern UINT q_reg(session *s, HKEY root, const WCHAR *key, const WCHAR *name, DWORD type, const void *d, DWORD n), q_regsz(session *s, HKEY root, const WCHAR *key, const WCHAR *name, const WCHAR *v), q_regtree(session *s, HKEY root, const WCHAR *key), q_regdel(session *s, HKEY root, const WCHAR *key, const WCHAR *name), q_copy(session *s, const WCHAR *a, const WCHAR *b), q_del(session *s, const WCHAR *a), a_icons(session *s);
extern WCHAR *s_icon(session *s, const WCHAR *key);

/* ==== names ===================================================================== */
static const signed char order[32] = { 7, 6, 5, 4, 3, 2, 1, 0, 11, 10, 9, 8, 15, 14, 13, 12, 17, 16, 19, 18, 21, 20, 23, 22, 25, 24, 27, 26, 29, 28, 31, 30 };
void squash(const WCHAR *g, WCHAR o[33]) { WCHAR d[33]; int n = 0; for (; *g && n < 32; g++) if (iswxdigit(*g)) d[n++] = towupper(*g); while (n < 32) d[n++] = '0'; for (int i = 0; i < 32; i++) o[i] = d[order[i]]; o[32] = 0; }
int unsquash(const WCHAR *in, WCHAR o[39])
{
    WCHAR d[33]; if (wcslen(in) != 32) return 0;
    for (int i = 0; i < 32; i++) { if (!iswxdigit(in[i])) return 0; d[order[i]] = in[i]; } d[32] = 0;
    int k = 0; o[k++] = '{'; for (int i = 0; i < 32; i++) { if (i == 8 || i == 12 || i == 16 || i == 20) o[k++] = '-'; o[k++] = d[i]; } o[k++] = '}'; o[k] = 0;
    return 1;
}
static const WCHAR *base(int machine) { return machine ? L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Installer\\UserData\\S-1-5-18" : L"SOFTWARE\\Microsoft\\Installer\\UserData"; }
static HKEY hive(int machine) { return machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER; }
int product_key(const WCHAR *code, int machine, WCHAR *o, int n) { WCHAR q[40]; squash(code, q); return _snwprintf(o, (size_t)n, L"%ls\\Products\\%ls\\InstallProperties", base(machine), q); }
void comp_key(const WCHAR *g, int machine, WCHAR *o, int n) { WCHAR q[40]; squash(g, q); _snwprintf(o, (size_t)n, L"%ls\\Components\\%ls", base(machine), q); }
static WCHAR *up_key(const WCHAR *g, int machine) { WCHAR q[40]; squash(g, q); return wfmt(L"%s\\UpgradeCodes\\%s", base(machine), q); }
static WCHAR *arp_key(const session *s) { return key32(hive(s->machine), wfmt(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\%s", s->code), s->x64); }
void cache_dir(int machine, WCHAR *o)
{
    if (machine) { if (!GetWindowsDirectoryW(o, MAX_PATH - 20)) wcscpy(o, L"C:\\Windows"); wcscat(o, L"\\Installer\\"); }
    else { if (SHGetFolderPathW(NULL, 0x1C, NULL, 0, o) != S_OK) wcscpy(o, L"C:\\"); wcscat(o, L"\\Microsoft\\Installer\\"); }
}
static WCHAR *rd(HKEY root, const WCHAR *key, const WCHAR *name)
{
    HKEY h; DWORD t, z = 0; WCHAR *r = NULL;
    if (RegOpenKeyExW(root, key, 0, KEY_READ, &h)) return NULL;
    if (!RegQueryValueExW(h, name, NULL, &t, NULL, &z)) { BYTE *b = calloc(z + 4, 1); if (b && !RegQueryValueExW(h, name, NULL, &t, b, &z)) r = t == REG_DWORD ? wfmt(L"%u", *(unsigned *)b) : t == REG_SZ || t == REG_EXPAND_SZ ? wd((WCHAR *)b) : NULL; free(b); }
    RegCloseKey(h);
    return r;
}
int product_state(const WCHAR *code, int *machine)
{
    WCHAR k[400];
    for (int m = 1; m >= 0; m--) { product_key(code, m, k, 400); HKEY h; if (!RegOpenKeyExW(hive(m), k, 0, KEY_READ, &h)) { RegCloseKey(h); if (machine) *machine = m; return 1; } }
    return 0;
}
WCHAR *product_info(const WCHAR *code, const WCHAR *n) { int m; WCHAR k[400]; if (!product_state(code, &m)) return NULL; product_key(code, m, k, 400); return rd(hive(m), k, n); }
static int nth_value(HKEY root, const WCHAR *key, int i, WCHAR *o, DWORD n) { HKEY h; if (RegOpenKeyExW(root, key, 0, KEY_READ, &h)) return 0; const LONG e = RegEnumValueW(h, (DWORD)i, o, &n, NULL, NULL, NULL, NULL); RegCloseKey(h); return !e; }
int related(const WCHAR *up, int i, WCHAR code[40])
{
    for (int m = 1; m >= 0; m--) { WCHAR *k = up_key(up, m), v[64]; int c = 0; while (nth_value(hive(m), k, c, v, 64)) { if (i == c && unsquash(v, code)) { free(k); return 1; } c++; } free(k); i -= c; if (i < 0) return 0; }
    return 0;
}
int comp_clients(const WCHAR *g, int machine) { WCHAR k[400], v[64]; int n = 0; comp_key(g, machine, k, 400); while (nth_value(hive(machine), k, n, v, 64)) n++; return n; }
WCHAR *comp_path(const WCHAR *g, const WCHAR *product)
{
    WCHAR k[400], v[64], q[40]; if (product) squash(product, q);
    for (int m = 1; m >= 0; m--) { comp_key(g, m, k, 400); if (product) { WCHAR *r = rd(hive(m), k, q); if (r) return r; } else if (nth_value(hive(m), k, 0, v, 64)) return rd(hive(m), k, v); }
    return NULL;
}

/* ==== the actions that write this down ============================================ */
UINT a_components(session *s)
{
    UINT e = 0; WCHAR k[400], q[40]; const HKEY root = hive(s->machine);
    squash(s->code, q);
    for (int i = 0; i < s->ncomp && !e; i++) {
        comp_t *c = &s->comp[i]; if (!c->guid[0]) continue;
        comp_key(c->guid, s->machine, k, 400);
        if (c->act == ST_LOCAL) {
            const file_t *f = c->attr & 0x24 ? NULL : s_file(s, c->keypath); const dir_t *d = s_dir(s, c->dir); WCHAR *kp = f && f->dest ? wd(f->dest) : c->attr & 4 && c->keypath[0] ? wfmt(L"02:%s", c->keypath) : wd(d && d->path ? d->path : L"?");
            e = q_regsz(s, root, k, q, kp); free(kp);
        } else if (c->act == ST_ABSENT) e = q_regdel(s, root, k, q);
    }
    return e;
}
UINT a_features(session *s)
{
    WCHAR q[40]; UINT e = 0; squash(s->code, q); WCHAR *k = wfmt(L"%s\\Products\\%s\\Features", base(s->machine), q);
    if (!s->uninstalling) for (int i = 0; i < s->nfeat && !e; i++) { const feat_t *f = &s->feat[i]; if (f->act == ST_LOCAL) e = q_regsz(s, hive(s->machine), k, f->key, f->parent); else if (f->act == ST_ABSENT) e = q_regdel(s, hive(s->machine), k, f->key); }
    free(k);
    return e;
}
UINT a_product(session *s)                                     /* PublishProduct: icons, the upgrade code */
{
    WCHAR q[40]; UINT e = 0; const WCHAR *up = p_get(s, L"UpgradeCode");
    if (s->uninstalling || s->installed) return 0;
    squash(s->code, q);
    if (up[0]) { WCHAR *k = up_key(up, s->machine); e = q_regsz(s, hive(s->machine), k, q, L""); free(k); }
    return e ? e : a_icons(s);
}
UINT a_regproduct(session *s)                                  /* RegisterProduct: the properties, the kept package, the entry in "Installed apps" */
{
    WCHAR k[400], dir[MAX_PATH], t[600], q[40]; UINT e = 0; const HKEY root = hive(s->machine);
    if (s->uninstalling) return 0;
    product_key(s->code, s->machine, k, 400); squash(s->code, q); cache_dir(s->machine, dir);
    WCHAR *kept = wfmt(L"%s%s.msi", dir, q), *arp = arp_key(s);
    if (s->machine) { WCHAR *d = wd(dir); d[wcslen(d) - 1] = 0; lock_dir(d, 1); free(d); }       /* a removal runs what lies there, elevated */
    if (_wcsicmp(kept, s->db->path)) e = q_copy(s, s->db->path, kept);
    SYSTEMTIME st; GetLocalTime(&st); WCHAR date[16]; swprintf(date, 16, L"%04d%02d%02d", st.wYear, st.wMonth, st.wDay);
    unsigned long long size = 0; for (int i = 0; i < s->nfile; i++) if (s->file[i].c->act == ST_LOCAL || (s->file[i].c->inst == ST_LOCAL && s->file[i].c->act != ST_ABSENT)) size += s->file[i].size;
    const WCHAR *ver = p_get(s, L"ProductVersion"); int a = 0, b = 0, c = 0; swscanf(ver, L"%d.%d.%d", &a, &b, &c); const DWORD v = (DWORD)a << 24 | (DWORD)(b & 255) << 16 | (DWORD)(c & 0xFFFF), kb = (DWORD)(size >> 10), one = 1, mj = (DWORD)a, mn = (DWORD)b, lang = (DWORD)_wtoi(p_get(s, L"ProductLanguage"));
    swprintf(t, 600, L"MsiExec.exe /X%ls", s->code); WCHAR *mod = wfmt(L"MsiExec.exe /I%s", s->code), *ic = s_icon(s, p_get(s, L"ARPPRODUCTICON"));
    const WCHAR *const both[2] = { k, arp };
    for (int i = 0; i < 2 && !e; i++) {
        const struct { const WCHAR *n, *v; } sz[] = { { L"DisplayName", p_get(s, L"ProductName") }, { L"DisplayVersion", ver }, { L"Publisher", p_get(s, L"Manufacturer") }, { L"InstallDate", date }, { L"InstallLocation", p_get(s, L"ARPINSTALLLOCATION") }, { L"InstallSource", p_get(s, L"SourceDir") }, { L"Comments", p_get(s, L"ARPCOMMENTS") }, { L"Contact", p_get(s, L"ARPCONTACT") }, { L"HelpLink", p_get(s, L"ARPHELPLINK") }, { L"HelpTelephone", p_get(s, L"ARPHELPTELEPHONE") }, { L"URLInfoAbout", p_get(s, L"ARPURLINFOABOUT") }, { L"URLUpdateInfo", p_get(s, L"ARPURLUPDATEINFO") }, { L"Readme", p_get(s, L"ARPREADME") }, { L"Size", p_get(s, L"ARPSIZE") }, { L"UninstallString", t }, { L"ModifyPath", mod }, { L"DisplayIcon", ic } };
        for (unsigned j = 0; j < sizeof sz / sizeof *sz && !e; j++) if (sz[j].v[0] || j == 2) e = q_regsz(s, root, both[i], sz[j].n, sz[j].v);
        const struct { const WCHAR *n; DWORD v; int on; } dw[] = { { L"WindowsInstaller", one, 1 }, { L"Version", v, 1 }, { L"VersionMajor", mj, 1 }, { L"VersionMinor", mn, 1 }, { L"EstimatedSize", kb, 1 }, { L"Language", lang, 1 }, { L"NoModify", one, p_get(s, L"ARPNOMODIFY")[0] != 0 }, { L"NoRepair", one, p_get(s, L"ARPNOREPAIR")[0] != 0 }, { L"NoRemove", one, p_get(s, L"ARPNOREMOVE")[0] != 0 }, { L"SystemComponent", one, p_get(s, L"ARPSYSTEMCOMPONENT")[0] != 0 } };
        for (unsigned j = 0; j < sizeof dw / sizeof *dw && !e; j++) if (dw[j].on) e = q_reg(s, root, both[i], dw[j].n, REG_DWORD, &dw[j].v, 4);
    }
    if (!e) e = q_regsz(s, root, k, L"LocalPackage", kept);
    WCHAR *pc = sum_str(s->db, 9); if (!e && pc) e = q_regsz(s, root, k, L"PackageCode", pc); if (!e) e = q_regsz(s, root, k, L"UpgradeCode", p_get(s, L"UpgradeCode"));
    WCHAR *fn = wcsrchr(s->db->path, '\\'); if (!e) e = q_regsz(s, root, k, L"PackageName", fn ? fn + 1 : s->db->path);
    free(pc); free(mod); free(ic); free(kept); free(arp);
    return e;
}
UINT unpublish(session *s)                                     /* the last step of a removal */
{
    WCHAR k[400], q[40], dir[MAX_PATH]; UINT e = 0; const HKEY root = hive(s->machine); const WCHAR *up = p_get(s, L"UpgradeCode");
    squash(s->code, q); cache_dir(s->machine, dir);
    /* components of the package that never were a feature's, or that stay (permanent): the product no longer has them */
    for (int i = 0; i < s->ncomp && !e; i++) if (s->comp[i].guid[0] && s->comp[i].inst == ST_LOCAL) { comp_key(s->comp[i].guid, s->machine, k, 400); e = q_regdel(s, root, k, q); }
    if (up[0] && !e) { WCHAR *u = up_key(up, s->machine); e = q_regdel(s, root, u, q); free(u); }
    WCHAR *arp = arp_key(s), *pk = wfmt(L"%s\\Products\\%s", base(s->machine), q), *kept = wfmt(L"%s%s.msi", dir, q);
    if (!e) e = q_regtree(s, root, arp);
    if (!e) e = q_regtree(s, root, pk);
    if (!e) e = q_del(s, kept);
    db_table *t = db_get(&s->db->d, "Icon"); ROWS(t, r) { WCHAR *f = s_icon(s, w_cell(s->db, t, r, "Name")); if (!e && f[0]) e = q_del(s, f); free(f); }
    free(arp); free(pk); free(kept);
    return e;
}

/* ==== running a package ================================================================ */
static UINT elevate(const WCHAR *args)                         /* msiexec.exe behind the consent prompt */
{
    WCHAR exe[MAX_PATH]; GetSystemDirectoryW(exe, MAX_PATH - 16); wcscat(exe, L"\\msiexec.exe");
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) wcscpy(exe, L"msiexec.exe");
    SHELLEXECUTEINFOW x = { .cbSize = sizeof x, .fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI, .lpVerb = L"runas", .lpFile = exe, .lpParameters = args, .nShow = SW_SHOWNORMAL }; DWORD c = ERROR_INSTALL_FAILURE;
    mlog(L"This needs an administrator: asking for consent");
    if (!ShellExecuteExW(&x) || !x.hProcess) { const DWORD e = GetLastError(); return e == ERROR_CANCELLED ? ERROR_INSTALL_USEREXIT : e ? e : ERROR_ACCESS_DENIED; }
    WaitForSingleObject(x.hProcess, INFINITE); GetExitCodeProcess(x.hProcess, &c); CloseHandle(x.hProcess);
    return c;
}
UINT run_package(const WCHAR *path, const WCHAR *cl, int ui, txn *tx, int nested)
{
    static LONG busy; UINT e; WCHAR full[MAX_PATH * 2];
    if (!GetFullPathNameW(path, MAX_PATH * 2, full, NULL)) return ERROR_INSTALL_PACKAGE_OPEN_FAILED;
    if (!nested && InterlockedExchange(&busy, 1)) return ERROR_INSTALL_ALREADY_RUNNING;
    mlog(L"=== Package %s, command line %s", full, cl ? cl : L"");
    wdb *db = wdb_open(full, &e); session *s = db ? s_new(db, cl, &e) : NULL;
    if (!s) { mlog(L"The package cannot be opened: %d", (int)e); if (!nested) { if ((ui & 7) > 2) MessageBoxW(g_owner, e == ERROR_INSTALL_PACKAGE_INVALID ? L"This is not a Windows Installer package, or it is damaged." : L"This package cannot be opened. Check that the file exists.", L"Windows Installer", MB_ICONERROR); InterlockedExchange(&busy, 0); } return e; }
    s->ui = ui & 7; s->nested = nested; s->tx = tx;
    if (!e && !s->installed && !wcscmp(p_get(s, L"REMOVE"), L"ALL")) e = ERROR_UNKNOWN_PRODUCT;
    if (!e && s->machine && !is_admin() && !nested) {
        WCHAR *a = wfmt(L"%s \"%s\"%s %s", L"/i", full, (ui & 7) <= 2 ? L" /qn" : (ui & 7) == 3 ? L" /qb" : L"", cl ? cl : L"");
        e = elevate(a); free(a); o_drop(s); InterlockedExchange(&busy, 0);
        return e;
    }
    if (!nested) ui_open(s);
    if (!e && !nested && !ui_welcome(s)) e = ERROR_INSTALL_USEREXIT;
    if (!e) e = s_action(s, L"ExecuteAction");
    if (e && s->own_tx) tx_rollback(s);
    if (e && e != ERROR_INSTALL_USEREXIT && e != ERROR_INSTALL_FAILURE && e != ERROR_SUCCESS_REBOOT_REQUIRED && !s->errtext && e < 1600) e = ERROR_INSTALL_FAILURE;
    if (!e && !nested && s->reboot && _wcsicmp(p_get(s, L"REBOOT"), L"R") ) e = ERROR_SUCCESS_REBOOT_REQUIRED;       /* 3010; the computer is never restarted from here */
    mlog(L"=== Result: %d", (int)e);
    if (!nested) { own_temp_done(); ui_finish(s, e); ui_close(); InterlockedExchange(&busy, 0); }
    if (s->own_tx) { tx_free(s->tx); s->tx = NULL; }
    o_drop(s);
    return e;
}
UINT remove_nested(session *s, const WCHAR *code)               /* RemoveExistingProducts: the old product goes within the same transaction */
{
    WCHAR *p = product_info(code, L"LocalPackage"), *cl = wfmt(L"REMOVE=ALL UPGRADINGPRODUCTCODE=%s", s->code); UINT e = 0;
    if (p) { txn *t = s->tx, *q = tx_new(); e = run_package(p, cl, 2, q, 1); tx_join(t, q); } else mlog(L"The old product %s has no package any more", code);
    free(p); free(cl);
    return e == ERROR_UNKNOWN_PRODUCT ? 0 : e;
}

/* ==== the exports ============================================================================ */
EXP UINT WINAPI MsiInstallProductW(const WCHAR *p, const WCHAR *cl) { return p ? run_package(p, cl, g_ui, NULL, 0) : ERROR_INVALID_PARAMETER; }
EXP UINT WINAPI MsiInstallProductA(const char *p, const char *cl) { WCHAR *a = a2wd(p), *b = a2wd(cl); const UINT r = MsiInstallProductW(a, b); free(a); free(b); return r; }
EXP UINT WINAPI MsiConfigureProductExW(const WCHAR *code, int lvl, int st, const WCHAR *cl)
{
    (void)lvl; if (!code) return ERROR_INVALID_PARAMETER;
    WCHAR *p = product_info(code, L"LocalPackage"); if (!p) return ERROR_UNKNOWN_PRODUCT;
    WCHAR *c = wfmt(L"%s%s", st == ST_ABSENT ? L"REMOVE=ALL " : L"", cl ? cl : L""); const UINT r = run_package(p, c, g_ui, NULL, 0);
    free(p); free(c);
    return r;
}
EXP UINT WINAPI MsiConfigureProductExA(const char *code, int lvl, int st, const char *cl) { WCHAR *a = a2wd(code), *b = a2wd(cl); const UINT r = MsiConfigureProductExW(a, lvl, st, b); free(a); free(b); return r; }
EXP UINT WINAPI MsiConfigureProductW(const WCHAR *code, int lvl, int st) { return MsiConfigureProductExW(code, lvl, st, NULL); }
EXP UINT WINAPI MsiConfigureProductA(const char *code, int lvl, int st) { return MsiConfigureProductExA(code, lvl, st, NULL); }
EXP UINT WINAPI MsiReinstallProductW(const WCHAR *code, DWORD m) { WCHAR *c = wfmt(L"REINSTALL=ALL REINSTALLMODE=%s", m & 0x80 ? L"amus" : L"omus"); const UINT r = MsiConfigureProductExW(code, 0, ST_DEFAULT, c); free(c); return r; }
EXP UINT WINAPI MsiReinstallProductA(const char *code, DWORD m) { WCHAR *a = a2wd(code); const UINT r = MsiReinstallProductW(a, m); free(a); return r; }
EXP int WINAPI MsiQueryProductStateW(const WCHAR *c) { return !c || wcslen(c) != 38 ? -2 : product_state(c, NULL) ? ST_DEFAULT : ST_UNKNOWN; }
EXP int WINAPI MsiQueryProductStateA(const char *c) { WCHAR *w = a2wd(c); const int r = MsiQueryProductStateW(w); free(w); return r; }
static UINT nth_product(DWORD i, WCHAR *o)
{
    for (int m = 1; m >= 0; m--) { HKEY h; WCHAR *k = wfmt(L"%s\\Products", base(m)), n[64]; DWORD c = 0, z = 64; if (!RegOpenKeyExW(hive(m), k, 0, KEY_READ, &h)) { for (; !RegEnumKeyExW(h, c, n, &z, NULL, NULL, NULL, NULL); c++, z = 64) if (c == i) { RegCloseKey(h); free(k); return unsquash(n, o) ? 0 : ERROR_BAD_CONFIGURATION; } RegCloseKey(h); i -= c; } free(k); }
    return ERROR_NO_MORE_ITEMS;
}
EXP UINT WINAPI MsiEnumProductsW(DWORD i, WCHAR *o) { return o ? nth_product(i, o) : ERROR_INVALID_PARAMETER; }
EXP UINT WINAPI MsiEnumProductsA(DWORD i, char *o) { WCHAR w[40]; const UINT r = nth_product(i, w); if (!r) { char *a = w2ad(w, CP_ACP); strcpy(o, a); free(a); } return r; }
EXP UINT WINAPI MsiEnumRelatedProductsW(const WCHAR *up, DWORD res, DWORD i, WCHAR *o) { (void)res; WCHAR c[40]; if (!up || !o) return ERROR_INVALID_PARAMETER; if (!related(up, (int)i, c)) return ERROR_NO_MORE_ITEMS; wcscpy(o, c); return 0; }
EXP UINT WINAPI MsiEnumRelatedProductsA(const char *up, DWORD res, DWORD i, char *o) { WCHAR *w = a2wd(up), c[40]; const UINT r = MsiEnumRelatedProductsW(w, res, i, c); free(w); if (!r) { char *a = w2ad(c, CP_ACP); strcpy(o, a); free(a); } return r; }
static WCHAR *info(const WCHAR *c, const WCHAR *n)
{
    static const WCHAR *const m[][2] = { { L"ProductName", L"DisplayName" }, { L"InstalledProductName", L"DisplayName" }, { L"VersionString", L"DisplayVersion" }, { L"State", NULL }, { L"AssignmentType", NULL } }; int mach;
    if (!product_state(c, &mach)) return NULL;
    if (!wcscmp(n, L"State")) return wd(L"5");
    if (!wcscmp(n, L"AssignmentType")) return wd(mach ? L"1" : L"0");
    for (int i = 0; i < 3; i++) if (!wcscmp(n, m[i][0])) n = m[i][1];
    WCHAR *r = product_info(c, n);
    return r ? r : wd(L"");
}
EXP UINT WINAPI MsiGetProductInfoW(const WCHAR *c, const WCHAR *n, WCHAR *o, DWORD *z) { if (!c || !n) return ERROR_INVALID_PARAMETER; WCHAR *v = info(c, n); if (!v) return ERROR_UNKNOWN_PRODUCT; const UINT r = msi_outw(v, o, z); free(v); return r; }
EXP UINT WINAPI MsiGetProductInfoA(const char *c, const char *n, char *o, DWORD *z) { WCHAR *a = a2wd(c), *b = a2wd(n), *v = info(a, b); const UINT r = v ? msi_outa(v, o, z) : ERROR_UNKNOWN_PRODUCT; free(a); free(b); free(v); return r; }
EXP int WINAPI MsiGetComponentPathW(const WCHAR *pr, const WCHAR *g, WCHAR *o, DWORD *z) { if (!pr || !g) return -2; WCHAR *p = comp_path(g, pr); if (!p) return ST_UNKNOWN; const UINT e = msi_outw(p, o, z); const int st = wcsncmp(p, L"02:", 3) && GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES ? ST_ABSENT : ST_LOCAL; free(p); return e ? -3 : st; }
EXP int WINAPI MsiGetComponentPathA(const char *pr, const char *g, char *o, DWORD *z) { WCHAR *a = a2wd(pr), *b = a2wd(g), *p = comp_path(b, a); free(a); free(b); if (!p) return ST_UNKNOWN; const UINT e = msi_outa(p, o, z); free(p); return e ? -3 : ST_LOCAL; }
EXP int WINAPI MsiLocateComponentW(const WCHAR *g, WCHAR *o, DWORD *z) { WCHAR *p = g ? comp_path(g, NULL) : NULL; if (!p) return ST_UNKNOWN; const UINT e = msi_outw(p, o, z); free(p); return e ? -3 : ST_LOCAL; }
EXP int WINAPI MsiQueryFeatureStateW(const WCHAR *c, const WCHAR *f) { int m; WCHAR q[40]; if (!c || !f) return -2; if (!product_state(c, &m)) return ST_UNKNOWN; squash(c, q); WCHAR *k = wfmt(L"%s\\Products\\%s\\Features", base(m), q), *v = rd(hive(m), k, f); free(k); const int r = v ? ST_LOCAL : ST_ABSENT; free(v); return r; }
EXP UINT WINAPI MsiGetProductCodeW(const WCHAR *g, WCHAR *o) { WCHAR k[400], v[64]; for (int m = 1; m >= 0; m--) { comp_key(g, m, k, 400); if (nth_value(hive(m), k, 0, v, 64) && unsquash(v, o)) return 0; } return ERROR_UNKNOWN_COMPONENT; }
EXP UINT WINAPI MsiIsProductElevatedW(const WCHAR *c, BOOL *e) { int m; if (!product_state(c, &m)) return ERROR_UNKNOWN_PRODUCT; if (e) *e = m; return 0; }
EXP UINT WINAPI MsiVerifyPackageW(const WCHAR *p) { UINT e; wdb *w = wdb_open(p, &e); if (w) o_drop(w); return e; }
EXP UINT WINAPI MsiVerifyPackageA(const char *p) { WCHAR *w = a2wd(p); const UINT r = MsiVerifyPackageW(w); free(w); return r; }
extern int file_version(const WCHAR *p, WCHAR *o);
EXP UINT WINAPI MsiGetFileVersionW(const WCHAR *p, WCHAR *v, DWORD *nv, WCHAR *l, DWORD *nl) { WCHAR b[64]; if (GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) return ERROR_FILE_NOT_FOUND; if (!file_version(p, b)) return ERROR_FILE_INVALID; if (l || nl) msi_outw(L"1033", l, nl); return msi_outw(b, v, nv); }

EXP int WINAPI MsiSetInternalUI(int lvl, HWND *w) { const int o = g_ui; HWND ow = g_owner; if (w) { g_owner = *w; *w = ow; } if (lvl) g_ui = lvl == 1 ? 5 : lvl; return o; }
typedef int (WINAPI *HW)(void *, UINT, const WCHAR *); typedef int (WINAPI *HA)(void *, UINT, const char *);
EXP HW WINAPI MsiSetExternalUIW(HW f, DWORD m, void *c) { HW o = g_extw; g_extw = f; g_exta = NULL; g_extmask = f ? m : 0; g_extctx = c; return o; }
EXP HA WINAPI MsiSetExternalUIA(HA f, DWORD m, void *c) { HA o = g_exta; g_exta = f; g_extw = NULL; g_extmask = f ? m : 0; g_extctx = c; return o; }
EXP UINT WINAPI MsiEnableLogW(DWORD mode, const WCHAR *f, DWORD at) { if (g_log) { fclose(g_log); g_log = NULL; } (void)mode; if (!f) return 0; if (!(g_log = _wfopen(f, at & 1 ? L"ab" : L"wb"))) return ERROR_OPEN_FAILED; if (!(at & 1)) { const WCHAR bom = 0xFEFF; fwrite(&bom, 2, 1, g_log); } return 0; }
EXP UINT WINAPI MsiEnableLogA(DWORD mode, const char *f, DWORD at) { WCHAR *w = f ? a2wd(f) : NULL; const UINT r = MsiEnableLogW(mode, w, at); free(w); return r; }

/* ---- a package opened by a program, or an installation seen from a custom action ---- */
EXP UINT WINAPI MsiOpenPackageExW(const WCHAR *p, DWORD o, MSIHANDLE *h) { UINT e; if (!p || !h) return ERROR_INVALID_PARAMETER; (void)o; *h = 0; wdb *w = wdb_open(p, &e); if (!w) return e; session *s = s_new(w, L"", &e); if (e) { o_drop(s); return e; } *h = h_new(&s->o); return 0; }
EXP UINT WINAPI MsiOpenPackageW(const WCHAR *p, MSIHANDLE *h) { return MsiOpenPackageExW(p, 0, h); }
EXP UINT WINAPI MsiOpenPackageA(const char *p, MSIHANDLE *h) { WCHAR *w = a2wd(p); const UINT r = MsiOpenPackageExW(w, 0, h); free(w); return r; }
EXP UINT WINAPI MsiOpenPackageExA(const char *p, DWORD o, MSIHANDLE *h) { WCHAR *w = a2wd(p); const UINT r = MsiOpenPackageExW(w, o, h); free(w); return r; }
EXP UINT WINAPI MsiOpenProductW(const WCHAR *c, MSIHANDLE *h) { WCHAR *p = product_info(c, L"LocalPackage"); if (!p) return ERROR_UNKNOWN_PRODUCT; const UINT r = MsiOpenPackageExW(p, 0, h); free(p); return r; }
EXP UINT WINAPI MsiGetProductPropertyW(MSIHANDLE h, const WCHAR *n, WCHAR *o, DWORD *z) { session *s = h_get(h, K_SESSION); return s && n ? msi_outw(p_get(s, n), o, z) : ERROR_INVALID_HANDLE; }
EXP MSIHANDLE WINAPI MsiGetActiveDatabase(MSIHANDLE h) { session *s = h_get(h, K_SESSION); if (!s) return 0; o_ref(s->db); return h_new(&s->db->o); }
static const WCHAR *seen(session *s, const WCHAR *n)            /* what a custom action may see */
{
    if (!s->onlydata) return p_get(s, n);
    return !wcscmp(n, L"CustomActionData") ? s->onlydata : !wcscmp(n, L"ProductCode") || !wcscmp(n, L"UserSID") ? p_get(s, n) : L"";
}
EXP UINT WINAPI MsiGetPropertyW(MSIHANDLE h, const WCHAR *n, WCHAR *o, DWORD *z) { session *s = h_get(h, K_SESSION); return !s ? ERROR_INVALID_HANDLE : n ? msi_outw(seen(s, n), o, z) : ERROR_INVALID_PARAMETER; }
EXP UINT WINAPI MsiGetPropertyA(MSIHANDLE h, const char *n, char *o, DWORD *z) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; WCHAR *w = a2wd(n); const UINT r = msi_outa(seen(s, w), o, z); free(w); return r; }
EXP UINT WINAPI MsiSetPropertyW(MSIHANDLE h, const WCHAR *n, const WCHAR *v) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; if (!n) return ERROR_INVALID_PARAMETER; if (!n[0]) return v && v[0] ? ERROR_FUNCTION_FAILED : 0; p_set(s, n, v); return 0; }
EXP UINT WINAPI MsiSetPropertyA(MSIHANDLE h, const char *n, const char *v) { WCHAR *a = a2wd(n), *b = v ? a2wd(v) : NULL; const UINT r = MsiSetPropertyW(h, a, b); free(a); free(b); return r; }
EXP UINT WINAPI MsiFormatRecordW(MSIHANDLE h, MSIHANDLE hr, WCHAR *o, DWORD *z)
{
    session *s = h_get(h, K_SESSION); rec *r = h_get(hr, K_REC); if (!r) return ERROR_INVALID_HANDLE;
    WCHAR *f = rec_get(r, 0), *t; if (!f[0]) for (int i = 1; i <= r->n; i++) wset(&f, wfmt(L"%s%d: [%d] ", f, i, i));
    if (s) t = s_format(s, f, r); else { session *q = calloc(1, sizeof *q); if (!q) abort(); t = s_format(q, f, r); free(q); }
    const UINT e = msi_outw(t, o, z); free(f); free(t);
    return e;
}
EXP UINT WINAPI MsiFormatRecordA(MSIHANDLE h, MSIHANDLE hr, char *o, DWORD *z) { DWORD n = 0; UINT e = MsiFormatRecordW(h, hr, NULL, &n); if (e) return e; WCHAR *w = calloc((size_t)n + 1, 2); n++; MsiFormatRecordW(h, hr, w, &n); e = msi_outa(w, o, z); free(w); return e; }
EXP int WINAPI MsiProcessMessage(MSIHANDLE h, int type, MSIHANDLE hr) { session *s = h_get(h, K_SESSION); return s ? s_message(s, type, h_get(hr, K_REC)) : -1; }
EXP UINT WINAPI MsiDoActionW(MSIHANDLE h, const WCHAR *a) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; return a ? s_action(s, a) : ERROR_INVALID_PARAMETER; }
EXP UINT WINAPI MsiDoActionA(MSIHANDLE h, const char *a) { WCHAR *w = a2wd(a); const UINT r = MsiDoActionW(h, w); free(w); return r; }
EXP UINT WINAPI MsiSequenceW(MSIHANDLE h, const WCHAR *t, int m) { session *s = h_get(h, K_SESSION); (void)m; if (!s) return ERROR_INVALID_HANDLE; char *a = w2ad(t, CP_UTF8); const UINT r = s_sequence(s, a); free(a); return r; }
EXP int WINAPI MsiEvaluateConditionW(MSIHANDLE h, const WCHAR *c) { session *s = h_get(h, K_SESSION); if (!s) return 3; if (!c || !c[0]) return 2; const int r = s_cond(s, c); return r < 0 ? 3 : r; }          /* MSICONDITION_ERROR 3, NONE 2 */
EXP int WINAPI MsiEvaluateConditionA(MSIHANDLE h, const char *c) { WCHAR *w = c ? a2wd(c) : NULL; const int r = MsiEvaluateConditionW(h, w); free(w); return r; }
EXP UINT WINAPI MsiGetTargetPathW(MSIHANDLE h, const WCHAR *f, WCHAR *o, DWORD *z) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; const dir_t *d = f ? s_dir(s, f) : NULL; return d && d->path ? msi_outw(d->path, o, z) : ERROR_DIRECTORY; }
EXP UINT WINAPI MsiGetTargetPathA(MSIHANDLE h, const char *f, char *o, DWORD *z) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; WCHAR *w = a2wd(f); const dir_t *d = s_dir(s, w); free(w); return d && d->path ? msi_outa(d->path, o, z) : ERROR_DIRECTORY; }
EXP UINT WINAPI MsiGetSourcePathW(MSIHANDLE h, const WCHAR *f, WCHAR *o, DWORD *z) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; const dir_t *d = f ? s_dir(s, f) : NULL; return d && d->src ? msi_outw(d->src, o, z) : ERROR_DIRECTORY; }
EXP UINT WINAPI MsiSetTargetPathW(MSIHANDLE h, const WCHAR *f, const WCHAR *p) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; return f && p ? s_set_dir(s, f, p) : ERROR_INVALID_PARAMETER; }
EXP UINT WINAPI MsiSetTargetPathA(MSIHANDLE h, const char *f, const char *p) { WCHAR *a = a2wd(f), *b = a2wd(p); const UINT r = MsiSetTargetPathW(h, a, b); free(a); free(b); return r; }
EXP UINT WINAPI MsiGetFeatureStateW(MSIHANDLE h, const WCHAR *n, int *i, int *a) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; const feat_t *f = n ? s_feat(s, n) : NULL; if (!f) return ERROR_UNKNOWN_FEATURE; if (i) *i = f->inst; if (a) *a = f->act; return 0; }
EXP UINT WINAPI MsiGetFeatureStateA(MSIHANDLE h, const char *n, int *i, int *a) { WCHAR *w = a2wd(n); const UINT r = MsiGetFeatureStateW(h, w, i, a); free(w); return r; }
EXP UINT WINAPI MsiSetFeatureStateW(MSIHANDLE h, const WCHAR *n, int st) { session *s = h_get(h, K_SESSION); return s && n ? s_feature(s, n, st) : ERROR_INVALID_HANDLE; }
EXP UINT WINAPI MsiSetFeatureStateA(MSIHANDLE h, const char *n, int st) { WCHAR *w = a2wd(n); const UINT r = MsiSetFeatureStateW(h, w, st); free(w); return r; }
EXP UINT WINAPI MsiGetComponentStateW(MSIHANDLE h, const WCHAR *n, int *i, int *a) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; const comp_t *c = n ? s_comp(s, n) : NULL; if (!c) return ERROR_UNKNOWN_COMPONENT; if (i) *i = c->inst; if (a) *a = c->act; return 0; }
EXP UINT WINAPI MsiGetComponentStateA(MSIHANDLE h, const char *n, int *i, int *a) { WCHAR *w = a2wd(n); const UINT r = MsiGetComponentStateW(h, w, i, a); free(w); return r; }
EXP UINT WINAPI MsiSetInstallLevel(MSIHANDLE h, int l) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; WCHAR b[12]; swprintf(b, 12, L"%d", l ? l : 32767); p_set(s, L"INSTALLLEVEL", b); if (s->costed) s_select(s); return 0; }
EXP BOOL WINAPI MsiGetMode(MSIHANDLE h, int m) { session *s = h_get(h, K_SESSION); if (!s) return FALSE; switch (m) { case 5: return FALSE; case 6: return s->reboot; case 9: return g_log != NULL; case 16: return s->onlydata != NULL; default: return FALSE; } }
EXP UINT WINAPI MsiSetMode(MSIHANDLE h, int m, BOOL v) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; if (m != 6 && m != 7) return ERROR_ACCESS_DENIED; s->reboot = v != 0; return 0; }
EXP WORD WINAPI MsiGetLanguage(MSIHANDLE h) { session *s = h_get(h, K_SESSION); return s ? (WORD)_wtoi(p_get(s, L"ProductLanguage")) : 0; }
EXP UINT WINAPI MsiSetComponentStateW(MSIHANDLE h, const WCHAR *n, int st) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; comp_t *c = n ? s_comp(s, n) : NULL; if (!c) return ERROR_UNKNOWN_COMPONENT; c->act = st; return 0; }
EXP UINT WINAPI MsiSetComponentStateA(MSIHANDLE h, const char *n, int st) { WCHAR *w = a2wd(n); const UINT r = MsiSetComponentStateW(h, w, st); free(w); return r; }
EXP UINT WINAPI MsiSequenceA(MSIHANDLE h, const char *t, int m) { WCHAR *w = a2wd(t); const UINT r = MsiSequenceW(h, w, m); free(w); return r; }
EXP UINT WINAPI MsiGetSourcePathA(MSIHANDLE h, const char *f, char *o, DWORD *z) { session *s = h_get(h, K_SESSION); if (!s) return ERROR_INVALID_HANDLE; WCHAR *w = a2wd(f); const dir_t *d = s_dir(s, w); free(w); return d && d->src ? msi_outa(d->src, o, z) : ERROR_DIRECTORY; }
EXP UINT WINAPI MsiOpenProductA(const char *c, MSIHANDLE *h) { WCHAR *w = a2wd(c); const UINT r = MsiOpenProductW(w, h); free(w); return r; }
EXP int WINAPI MsiQueryFeatureStateA(const char *c, const char *f) { WCHAR *a = a2wd(c), *b = a2wd(f); const int r = MsiQueryFeatureStateW(a, b); free(a); free(b); return r; }
EXP UINT WINAPI MsiVerifyDiskSpace(MSIHANDLE h) { return h_get(h, K_SESSION) ? 0 : ERROR_INVALID_HANDLE; }
EXP UINT WINAPI msi_not_here(void) { return ERROR_CALL_NOT_IMPLEMENTED; }                /* the functions that msi.def maps to this one: patches, transforms, source lists, advertising */
EXP MSIHANDLE WINAPI MsiGetLastErrorRecord(void) { return 0; }
EXP HRESULT WINAPI DllGetVersion(DWORD *v) { if (!v || v[0] < 20) return E_INVALIDARG; v[1] = 5; v[2] = 0; v[3] = 10011; v[4] = 1; return S_OK; }
