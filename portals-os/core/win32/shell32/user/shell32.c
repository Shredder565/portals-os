/*
 * shell32.c - shell32.dll (and a few shlwapi.dll path helpers) inside
 * portals.dll:
 *
 *   Known folders: SHGetFolderPathW/A, SHGetSpecialFolderPathW/A,
 *     SHGetKnownFolderPath (FOLDERID_*), SHGetSpecialFolderLocation +
 *     SHGetPathFromIDListW/A, from the registry's User Shell Folders / Shell
 *     Folders (HKCU, HKLM for the common ones), CSIDL_FLAG_CREATE.
 *   ShellExecuteW/A, ShellExecuteExW/A, FindExecutableW: programs are started
 *     directly; documents through their file type in HKEY_CLASSES_ROOT
 *     (.ext -> ProgID -> shell\<verb>\command with %1, %L, %*).
 *   CommandLineToArgvW (Windows' quoting rules), SHFileOperationW/A (copy,
 *     move, delete, rename; wildcards, folders recursively; no progress UI),
 *     SHCreateDirectory(Ex)W/A, SHBrowseForFolderW/A (on comdlg32's dialog),
 *     item ID lists for paths (ILCreateFromPath, ILFree, ILClone...),
 *     SHGetFileInfoW (names and types), IsUserAnAdmin.
 *   Stubs (Shell_NotifyIcon is in ../../gui/user/shellapi.c): (no notification
 *     area yet), SHChangeNotify, SHAddToRecentDocs, recycle bin.
 * The IFileDialog COM objects are in filedialog.c.
 */
#include "../../gui/user/u.h"
#include "../../ole32/com.h"
#include "../../comdlg32/pfd.h"

typedef khandle HKEY;
#define HKCU ((HKEY)(LONG_PTR)(int)0x80000001)
#define HKLM ((HKEY)(LONG_PTR)(int)0x80000002)
#define HKCR ((HKEY)(LONG_PTR)(int)0x80000000)
typedef LONG (WINAPI *regopen_fn)(HKEY, const wchar *, u32, u32, HKEY *);
typedef LONG (WINAPI *regquery_fn)(HKEY, const wchar *, u32 *, u32 *, u8 *, u32 *);
typedef LONG (WINAPI *regclose_fn)(HKEY);
typedef u32 (WINAPI *expand_fn)(const wchar *, wchar *, u32);
typedef DWORD (WINAPI *getattr_fn)(const wchar *);
typedef BOOL (WINAPI *mkdir_fn)(const wchar *, void *);
typedef u32 (WINAPI *getenv_fn)(const wchar *, wchar *, u32);

int MessageBoxW_(HWND h, const wchar *t, const wchar *c, UINT f);
static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static void wcat(wchar *d, const wchar *s, int n) { int i = wlen(d); for (; s && *s && i < n - 1; s++) d[i++] = *s; d[i] = 0; }
static void wcata(wchar *d, const char *s, int n) { int i = wlen(d); for (; *s && i < n - 1; s++) d[i++] = (wchar)*s; d[i] = 0; }
static DWORD attr(const wchar *p) { DLLFN(f, "kernel32.dll", "GetFileAttributesW", getattr_fn); return f ? f(p) : 0xFFFFFFFF; }
static int is_dir(const wchar *p) { DWORD a = attr(p); return a != 0xFFFFFFFF && (a & 0x10); }

/* %USERPROFILE% at the start of a folder's path is the profile of the user this process runs as (its token:
 * CM_SYS_INFO), not whatever the environment block inherited from another user says. */
USER_SYSCALL(sh_cm_info, 0x1A0A);
static void user_profile_first(wchar *s, int cch)
{
    static const char var[] = "%USERPROFILE%";
    wchar prof[128], rest[1040];
    for (int i = 0; i < 13; i++) if ((s[i] | 0x20) != (wchar)(var[i] | 0x20) && s[i] != (wchar)var[i]) return;
    u32 n = (u32)KCALL(sh_cm_info, KA(2) /* CMI_PROFILE_DIR */, KA(prof), KA(128));
    if (!n || n >= 128) return;
    wcpy(rest, s + 13, 1040);
    wcpy(s, prof, cch);
    wcat(s, rest, cch);
}
static int reg_str(HKEY root, const char *sub, const wchar *name, wchar *out, int cch)
{
    DLLFN(ro, "advapi32.dll", "RegOpenKeyExW", regopen_fn);
    DLLFN(rq, "advapi32.dll", "RegQueryValueExW", regquery_fn);
    DLLFN(rc, "advapi32.dll", "RegCloseKey", regclose_fn);
    DLLFN(ex, "kernel32.dll", "ExpandEnvironmentStringsW", expand_fn);
    if (!ro || !rq || !rc) return 0;
    wchar ws[300];
    a2w(sub, ws, 300);
    HKEY k;
    if (ro(root, ws, 0, 0x20019, &k)) return 0;
    wchar tmp[1040];
    u32 type = 0, cb = sizeof tmp - 2;
    LONG e = rq(k, name, NULL, &type, (u8 *)tmp, &cb);
    rc(k);
    if (e || (type != 1 && type != 2)) return 0;
    tmp[cb / 2] = 0;
    if (type == 2) user_profile_first(tmp, 1040);
    if (type == 2 && ex) { if (!ex(tmp, out, (u32)cch)) wcpy(out, tmp, cch); }
    else wcpy(out, tmp, cch);
    return 1;
}
static int reg_strw(HKEY root, const wchar *sub, const wchar *name, wchar *out, int cch)
{
    char a[600];
    w2a(sub, a, sizeof a);
    return reg_str(root, a, name, out, cch);
}

/* ==== known folders ======================================================================= */
#define CSIDL_FLAG_CREATE 0x8000
#define CSIDL_FLAG_MASK 0xFF00
static const struct { int csidl; const char *value; int common; const char *fixed; } folders[] = {
    { 0x00, "Desktop", 0, NULL }, { 0x02, "Programs", 0, NULL }, { 0x05, "Personal", 0, NULL }, { 0x06, "Favorites", 0, NULL },
    { 0x07, "Startup", 0, NULL }, { 0x08, "Recent", 0, NULL }, { 0x09, "SendTo", 0, NULL }, { 0x0B, "Start Menu", 0, NULL },
    { 0x0D, "My Music", 0, NULL }, { 0x0E, "My Video", 0, NULL }, { 0x10, "Desktop", 0, NULL }, { 0x15, "Templates", 0, NULL },
    { 0x16, "Common Start Menu", 1, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu" },
    { 0x17, "Common Programs", 1, "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs" },
    { 0x19, "Common Desktop", 1, "C:\\Users\\Public\\Desktop" }, { 0x1A, "AppData", 0, NULL }, { 0x1C, "Local AppData", 0, NULL },
    { 0x20, "Cache", 0, NULL }, { 0x21, "Cookies", 0, NULL }, { 0x22, "History", 0, NULL },
    { 0x23, "Common AppData", 1, "C:\\ProgramData" }, { 0x24, NULL, 0, "C:\\PORTALS" }, { 0x25, NULL, 0, "C:\\PORTALS\\SYSTEM" },
    { 0x26, NULL, 0, ON64("C:\\Program Files", "C:\\Program Files (x86)") }, { 0x27, "My Pictures", 0, NULL }, { 0x28, NULL, 0, "%USERPROFILE%" },
    { 0x29, NULL, 0, "C:\\PORTALS\\SYSWOW64" }, { 0x2A, NULL, 0, "C:\\Program Files (x86)" }, { 0x2B, NULL, 0, ON64("C:\\Program Files\\Common Files", "C:\\Program Files (x86)\\Common Files") },
    { 0x2C, NULL, 0, "C:\\Program Files (x86)\\Common Files" }, { 0x2E, "Common Documents", 1, "C:\\Users\\Public\\Documents" },
    { 0x14, NULL, 0, "C:\\PORTALS\\Fonts" }, { 0x30, NULL, 0, "%USERPROFILE%\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools" },
    { 0x3B, NULL, 0, "%USERPROFILE%\\AppData\\Local\\Microsoft\\Windows\\Burn\\Burn" },
    { 0x7F01, "{374DE290-123F-4565-9164-39C4925E467B}", 0, NULL },          /* private: Downloads (no CSIDL) */
    { 0x7F05, NULL, 0, "C:\\Program Files" }, { 0x7F02, NULL, 0, "%USERPROFILE%\\AppData\\LocalLow" }, { 0x7F03, NULL, 0, "C:\\Users" }, { 0x7F04, NULL, 0, "C:\\Users\\Public" },
};
static int create_tree(const wchar *path);
static HRESULT folder_path(int csidl, wchar *out)
{
    int want_create = (csidl & CSIDL_FLAG_CREATE) != 0;
    csidl &= ~CSIDL_FLAG_MASK | 0x7F00;
    if ((csidl & 0xFF00) && (csidl & 0xFF00) != 0x7F00) csidl &= 0xFF;
    out[0] = 0;
    for (size_t i = 0; i < sizeof folders / sizeof folders[0]; i++) {
        if (folders[i].csidl != csidl) continue;
        wchar v[64];
        int ok = 0;
        if (folders[i].value) {
            a2w(folders[i].value, v, 64);
            const char *base = "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\";
            char k[120];
            HKEY root = folders[i].common ? HKLM : HKCU;
            fmt_snprintf(k, sizeof k, "%sUser Shell Folders", base);
            ok = reg_str(root, k, v, out, 260);
            if (!ok) { fmt_snprintf(k, sizeof k, "%sShell Folders", base); ok = reg_str(root, k, v, out, 260); }
        }
        if (!ok && folders[i].fixed) {
            wchar f[260];
            a2w(folders[i].fixed, f, 260);
            user_profile_first(f, 260);
            DLLFN(ex, "kernel32.dll", "ExpandEnvironmentStringsW", expand_fn);
            if (!ex || !ex(f, out, 260)) wcpy(out, f, 260);
            ok = 1;
        }
        if (!ok) return E_FAIL;
        if (want_create && !is_dir(out)) create_tree(out);
        if (!is_dir(out) && csidl != 0x14) return HRESULT_FROM_WIN32(3);    /* ERROR_PATH_NOT_FOUND */
        return S_OK;
    }
    return E_INVALIDARG;
}
static HRESULT WINAPI SHGetFolderPathW(HWND h, int csidl, void *token, DWORD flags, wchar *out)
{
    (void)h; (void)token; (void)flags;
    if (!out) return E_INVALIDARG;
    HRESULT r = folder_path(csidl, out);
    if (FAILED(r)) out[0] = 0;
    return r;
}
static HRESULT WINAPI SHGetFolderPathA(HWND h, int csidl, void *token, DWORD flags, char *out)
{
    wchar w[260];
    HRESULT r = SHGetFolderPathW(h, csidl, token, flags, w);
    if (out) w2a(SUCCEEDED(r) ? w : (const wchar *)L"", out, 260);
    return r;
}
static HRESULT WINAPI SHGetFolderPathAndSubDirW(HWND h, int csidl, void *token, DWORD flags, const wchar *sub, wchar *out)
{
    HRESULT r = SHGetFolderPathW(h, csidl, token, flags, out);
    if (FAILED(r) || !sub || !*sub) return r;
    if (out[wlen(out) - 1] != '\\') wcata(out, "\\", 260);
    wcat(out, sub, 260);
    if ((csidl & CSIDL_FLAG_CREATE) && !is_dir(out)) create_tree(out);
    return is_dir(out) ? S_OK : HRESULT_FROM_WIN32(3);
}
static BOOL WINAPI SHGetSpecialFolderPathW(HWND h, wchar *out, int csidl, BOOL create)
{
    return SUCCEEDED(SHGetFolderPathW(h, csidl | (create ? CSIDL_FLAG_CREATE : 0), NULL, 0, out));
}
static BOOL WINAPI SHGetSpecialFolderPathA(HWND h, char *out, int csidl, BOOL create)
{
    return SUCCEEDED(SHGetFolderPathA(h, csidl | (create ? CSIDL_FLAG_CREATE : 0), NULL, 0, out));
}

/* FOLDERID_* -> CSIDL */
static const struct { GUID id; int csidl; } kfids[] = {
    { { 0xB4BFCC3A, 0xDB2C, 0x424C, { 0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41 } }, 0x10 },   /* Desktop */
    { { 0xFDD39AD0, 0x238F, 0x46AF, { 0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7 } }, 0x05 },   /* Documents */
    { { 0x374DE290, 0x123F, 0x4565, { 0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B } }, 0x7F01 }, /* Downloads */
    { { 0x33E28130, 0x4E1E, 0x4676, { 0x83, 0x5A, 0x98, 0x39, 0x5C, 0x3B, 0xC3, 0xBB } }, 0x27 },   /* Pictures */
    { { 0x4BD8D571, 0x6D19, 0x48D3, { 0xBE, 0x97, 0x42, 0x22, 0x20, 0x08, 0x0E, 0x43 } }, 0x0D },   /* Music */
    { { 0x18989B1D, 0x99B5, 0x455B, { 0x84, 0x1C, 0xAB, 0x7C, 0x74, 0xE4, 0xDD, 0xFC } }, 0x0E },   /* Videos */
    { { 0x3EB685DB, 0x65F9, 0x4CF6, { 0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D } }, 0x1A },   /* RoamingAppData */
    { { 0xF1B32785, 0x6FBA, 0x4FCF, { 0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91 } }, 0x1C },   /* LocalAppData */
    { { 0xA520A1A4, 0x1780, 0x4FF6, { 0xBD, 0x18, 0x16, 0x73, 0x43, 0xC5, 0xAF, 0x16 } }, 0x7F02 }, /* LocalAppDataLow */
    { { 0x62AB5D82, 0xFDC1, 0x4DC3, { 0xA9, 0xDD, 0x07, 0x0D, 0x1D, 0x49, 0x5D, 0x97 } }, 0x23 },   /* ProgramData */
    { { 0x905E63B6, 0xC1BF, 0x494E, { 0xB2, 0x9C, 0x65, 0xB7, 0x32, 0xD3, 0xD2, 0x1A } }, 0x26 },   /* ProgramFiles */
    { { 0x6D809377, 0x6AF0, 0x444B, { 0x89, 0x57, 0xA3, 0x77, 0x3F, 0x02, 0x20, 0x0E } }, 0x7F05 },   /* ProgramFilesX64 */
    { { 0x7C5A40EF, 0xA0FB, 0x4BFC, { 0x87, 0x4A, 0xC0, 0xF2, 0xE0, 0xB9, 0xFA, 0x8E } }, 0x2A },   /* ProgramFilesX86 */
    { { 0xF7F1ED05, 0x9F6D, 0x47A2, { 0xAA, 0xAE, 0x29, 0xD3, 0x17, 0xC6, 0xF0, 0x66 } }, 0x2B },   /* ProgramFilesCommon */
    { { 0xF38BF404, 0x1D43, 0x42F2, { 0x93, 0x05, 0x67, 0xDE, 0x0B, 0x28, 0xFC, 0x23 } }, 0x24 },   /* Windows */
    { { 0x1AC14E77, 0x02E7, 0x4E5D, { 0xB7, 0x44, 0x2E, 0xB1, 0xAE, 0x51, 0x98, 0xB7 } }, 0x25 },   /* System */
    { { 0xD65231B0, 0xB2F1, 0x4857, { 0xA4, 0xCE, 0xA8, 0xE7, 0xC6, 0xEA, 0x7D, 0x27 } }, 0x29 },   /* SystemX86 */
    { { 0x5E6C858F, 0x0E22, 0x4760, { 0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6, 0x71, 0x73 } }, 0x28 },   /* Profile */
    { { 0x1777F761, 0x68AD, 0x4D8A, { 0x87, 0xBD, 0x30, 0xB7, 0x59, 0xFA, 0x33, 0xDD } }, 0x06 },   /* Favorites */
    { { 0xB97D20BB, 0xF46A, 0x4C97, { 0xBA, 0x10, 0x5E, 0x36, 0x08, 0x43, 0x08, 0x54 } }, 0x07 },   /* Startup */
    { { 0x625B53C3, 0xAB48, 0x4EC1, { 0xBA, 0x1F, 0xA1, 0xEF, 0x41, 0x46, 0xFC, 0x19 } }, 0x0B },   /* StartMenu */
    { { 0xA77F5D77, 0x2E2B, 0x44C3, { 0xA6, 0xA2, 0xAB, 0xA6, 0x01, 0x05, 0x4A, 0x51 } }, 0x02 },   /* Programs */
    { { 0xAE50C081, 0xEBD2, 0x438A, { 0x86, 0x55, 0x8A, 0x09, 0x2E, 0x34, 0x98, 0x7A } }, 0x08 },   /* Recent */
    { { 0x8983036C, 0x27C0, 0x404B, { 0x8F, 0x08, 0x10, 0x2D, 0x10, 0xDC, 0xFD, 0x74 } }, 0x09 },   /* SendTo */
    { { 0xA63293E8, 0x664E, 0x48DB, { 0xA0, 0x79, 0xDF, 0x75, 0x9E, 0x05, 0x09, 0xF7 } }, 0x15 },   /* Templates */
    { { 0xED4824AF, 0xDCE4, 0x45A8, { 0x81, 0xE2, 0xFC, 0x79, 0x65, 0x08, 0x36, 0x34 } }, 0x2E },   /* PublicDocuments */
    { { 0xC4AA340D, 0xF20F, 0x4863, { 0xAF, 0xEF, 0xF8, 0x7E, 0xF2, 0xE6, 0xBA, 0x25 } }, 0x19 },   /* PublicDesktop */
    { { 0xDFDF76A2, 0xC82A, 0x4D63, { 0x90, 0x6A, 0x56, 0x44, 0xAC, 0x45, 0x73, 0x85 } }, 0x7F04 }, /* Public */
    { { 0x0762D272, 0xC50A, 0x4BB0, { 0xA3, 0x82, 0x69, 0x7D, 0xCD, 0x72, 0x9B, 0x80 } }, 0x7F03 }, /* UserProfiles */
    { { 0xFD228CB7, 0xAE11, 0x4AE3, { 0x86, 0x4C, 0x16, 0xF3, 0x91, 0x0A, 0xB8, 0xFE } }, 0x14 },   /* Fonts */
    { { 0x352481E8, 0x33BE, 0x4251, { 0xBA, 0x85, 0x60, 0x07, 0xCA, 0xED, 0xCF, 0x9D } }, 0x20 },   /* InternetCache */
    { { 0x2B0F765D, 0xC0E9, 0x4171, { 0x90, 0x8E, 0x08, 0xA6, 0x11, 0xB8, 0x4F, 0xF6 } }, 0x21 },   /* Cookies */
    { { 0xD9DC8A3B, 0xB784, 0x432E, { 0xA7, 0x81, 0x5A, 0x11, 0x30, 0xA7, 0x59, 0x63 } }, 0x22 },   /* History */
    { { 0x82A74AEB, 0xAEB4, 0x465C, { 0xA0, 0x14, 0xD0, 0x97, 0xEE, 0x34, 0x6D, 0x63 } }, 0x23 },   /* ControlPanel ->ProgramData (unused) */
};
static int kf_csidl(const GUID *id)
{
    for (size_t i = 0; i < sizeof kfids / sizeof kfids[0]; i++) if (guid_eq(&kfids[i].id, id)) return kfids[i].csidl;
    return -1;
}
#define KF_FLAG_CREATE 0x8000
static HRESULT WINAPI SHGetKnownFolderPath(const GUID *id, DWORD flags, void *token, wchar **out)
{
    (void)token;
    if (!out) return E_INVALIDARG;
    *out = NULL;
    int c = id ? kf_csidl(id) : -1;
    if (c < 0) return HRESULT_FROM_WIN32(2);                      /* E_FILE_NOT_FOUND: an unknown folder */
    wchar p[260];
    HRESULT r = folder_path(c | ((flags & KF_FLAG_CREATE) ? CSIDL_FLAG_CREATE : 0), p);
    if (FAILED(r)) return r;
    int n = wlen(p);
    *out = CoTaskMemAlloc((size_t)n * 2 + 2);
    if (!*out) return E_OUTOFMEMORY;
    memcpy(*out, p, (size_t)n * 2 + 2);
    return S_OK;
}
static HRESULT WINAPI SHGetKnownFolderPath_Wrap(const GUID *id, DWORD flags, void *token, wchar **out) { return SHGetKnownFolderPath(id, flags, token, out); }

/* ==== item ID lists: one item that carries the path ==================================================== */
/* ITEMIDLIST = SHITEMID { u16 cb; u8 data[cb - 2] } ... { 0 }. Ours: cb, "PTL" + 0, the UTF-16 path. */
static void *pidl_from_path(const wchar *path)
{
    int n = wlen(path);
    int cb = 2 + 4 + (n + 1) * 2;
    u8 *p = CoTaskMemAlloc((size_t)cb + 2);
    if (!p) return NULL;
    memset(p, 0, (size_t)cb + 2);
    p[0] = (u8)cb; p[1] = (u8)(cb >> 8);
    p[2] = 'P'; p[3] = 'T'; p[4] = 'L'; p[5] = 0;
    memcpy(p + 6, path, (size_t)n * 2);
    return p;
}
static int pidl_path(const void *pidl, wchar *out, int cch)
{
    const u8 *p = pidl;
    out[0] = 0;
    if (!p) return 0;
    u16 cb = (u16)(p[0] | p[1] << 8);
    if (!cb) { folder_path(0x10, out); return out[0] != 0; }      /* the empty list: the desktop */
    if (cb < 8 || p[2] != 'P' || p[3] != 'T' || p[4] != 'L') return 0;
    wcpy(out, (const wchar *)(p + 6), cch);
    return 1;
}
static u32 WINAPI ILGetSize(const void *pidl)
{
    const u8 *p = pidl;
    if (!p) return 0;
    u32 n = 0;
    while (p[n] | p[n + 1] << 8) n += (u32)(p[n] | p[n + 1] << 8);
    return n + 2;
}
static void WINAPI ILFree(void *pidl) { CoTaskMemFree(pidl); }
static void *WINAPI ILClone(const void *pidl)
{
    u32 n = ILGetSize(pidl);
    if (!n) return NULL;
    void *c = CoTaskMemAlloc(n);
    if (c) memcpy(c, pidl, n);
    return c;
}
static void *WINAPI ILCreateFromPathW(const wchar *path) { return path ? pidl_from_path(path) : NULL; }
static void *WINAPI ILCreateFromPathA(const char *path) { wchar w[520]; if (!path) return NULL; a2w(path, w, 520); return pidl_from_path(w); }
static BOOL WINAPI ILIsEqual(const void *a, const void *b) { wchar x[520], y[520]; return pidl_path(a, x, 520) && pidl_path(b, y, 520) && !wicmp(x, y); }
static void *WINAPI ILFindLastID(const void *pidl) { return (void *)pidl; }
static BOOL WINAPI ILRemoveLastID(void *pidl)
{
    wchar p[520];
    if (!pidl_path(pidl, p, 520)) return FALSE;
    int n = wlen(p);
    while (n > 0 && p[n - 1] != '\\') n--;
    if (n <= 0) return FALSE;
    if (n > 3) n--;
    p[n] = 0;
    u8 *q = pidl;
    int cb = 2 + 4 + (n + 1) * 2;
    q[0] = (u8)cb; q[1] = (u8)(cb >> 8);
    memcpy(q + 6, p, (size_t)(n + 1) * 2);
    q[cb] = 0; q[cb + 1] = 0;
    return TRUE;
}
static BOOL WINAPI SHGetPathFromIDListW(const void *pidl, wchar *out) { if (!out) return FALSE; return pidl_path(pidl, out, 260); }
static BOOL WINAPI SHGetPathFromIDListA(const void *pidl, char *out)
{
    wchar w[260];
    if (!out || !pidl_path(pidl, w, 260)) { if (out) out[0] = 0; return FALSE; }
    w2a(w, out, 260);
    return TRUE;
}
static BOOL WINAPI SHGetPathFromIDListEx(const void *pidl, wchar *out, DWORD cch, int flags) { (void)flags; return out && pidl_path(pidl, out, (int)cch); }
static HRESULT WINAPI SHGetSpecialFolderLocation(HWND h, int csidl, void **out)
{
    (void)h;
    if (!out) return E_INVALIDARG;
    *out = NULL;
    wchar p[260];
    HRESULT r = folder_path(csidl, p);
    if (FAILED(r)) return r;
    *out = pidl_from_path(p);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI SHGetFolderLocation(HWND h, int csidl, void *token, DWORD res, void **out) { (void)token; (void)res; return SHGetSpecialFolderLocation(h, csidl, out); }
static HRESULT WINAPI SHGetKnownFolderIDList(const GUID *id, DWORD flags, void *token, void **out)
{
    wchar *p = NULL;
    HRESULT r = SHGetKnownFolderPath(id, flags, token, &p);
    if (FAILED(r)) { if (out) *out = NULL; return r; }
    *out = pidl_from_path(p);
    CoTaskMemFree(p);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI SHParseDisplayName(const wchar *name, void *bc, void **out, u32 sfgao, u32 *got)
{
    (void)bc; (void)sfgao;
    if (got) *got = 0;
    if (!name || !out) return E_INVALIDARG;
    if (attr(name) == 0xFFFFFFFF) { *out = NULL; return HRESULT_FROM_WIN32(2); }
    *out = pidl_from_path(name);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI SHGetMalloc(void **out) { typedef HRESULT (WINAPI *gm_fn)(u32, void **); DLLFN(f, "ole32.dll", "CoGetMalloc", gm_fn); return f ? f(1, out) : E_FAIL; }

/* ==== directories ======================================================================================= */
static int create_tree(const wchar *path)
{
    DLLFN(md, "kernel32.dll", "CreateDirectoryW", mkdir_fn);
    if (!md) return 0;
    wchar p[520];
    wcpy(p, path, 520);
    int n = wlen(p);
    for (int i = 0; i < n; i++) if (p[i] == '/') p[i] = '\\';
    for (int i = 3; i <= n; i++) {
        if (p[i] != '\\' && p[i]) continue;
        wchar c = p[i];
        p[i] = 0;
        if (!is_dir(p)) md(p, NULL);
        p[i] = c;
    }
    return is_dir(path);
}
static int WINAPI SHCreateDirectoryExW(HWND h, const wchar *path, void *sa)
{
    (void)h; (void)sa;
    if (!path || !*path) return 87;                                /* ERROR_INVALID_PARAMETER */
    if (!(path[0] && path[1] == ':') && !(path[0] == '\\' && path[1] == '\\')) return 161;   /* ERROR_BAD_PATHNAME: must be full */
    if (is_dir(path)) return 183;                                  /* ERROR_ALREADY_EXISTS */
    if (attr(path) != 0xFFFFFFFF) return 80;                       /* ERROR_FILE_EXISTS */
    return create_tree(path) ? 0 : 3;
}
static int WINAPI SHCreateDirectoryExA(HWND h, const char *path, void *sa) { wchar w[520]; if (!path) return 87; a2w(path, w, 520); return SHCreateDirectoryExW(h, w, sa); }
static int WINAPI SHCreateDirectory(HWND h, const wchar *path) { return SHCreateDirectoryExW(h, path, NULL); }

/* ==== CommandLineToArgvW ================================================================================= */
typedef void *(WINAPI *localalloc_fn)(u32, size_t);
static wchar **WINAPI CommandLineToArgvW(const wchar *cmd, int *argc)
{
    if (!argc) { set_err(87); return NULL; }
    DLLFN(la, "kernel32.dll", "LocalAlloc", localalloc_fn);
    if (!la) return NULL;
    if (!cmd || !*cmd) {                                            /* the program's own path */
        wchar **v = la(0x40, 2 * sizeof(wchar *) + 520);
        if (!v) return NULL;
        wchar *s = (wchar *)(v + 2);
        typedef u32 (WINAPI *gmf_fn)(void *, wchar *, u32);
        DLLFN(gmf, "kernel32.dll", "GetModuleFileNameW", gmf_fn);
        if (gmf) gmf(NULL, s, 259); else s[0] = 0;
        v[0] = s; v[1] = NULL; *argc = 1;
        return v;
    }
    /* count first (upper bound), then split into one block */
    int n = wlen(cmd), maxargs = n / 2 + 2;
    wchar **v = la(0x40, (size_t)(maxargs + 1) * sizeof(wchar *) + (size_t)(n + maxargs + 1) * 2);
    if (!v) return NULL;
    wchar *out = (wchar *)(v + maxargs + 1);
    int k = 0, a = 0;
    const wchar *p = cmd;
    /* the program name: everything up to the next space, quotes only group (no backslash rules) */
    v[a++] = out + k;
    if (*p == '"') { p++; while (*p && *p != '"') out[k++] = *p++; if (*p == '"') p++; }
    else while (*p && *p != ' ' && *p != '\t') out[k++] = *p++;
    out[k++] = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        v[a++] = out + k;
        int inq = 0;
        while (*p && (inq || (*p != ' ' && *p != '\t'))) {
            int bs = 0;
            while (*p == '\\') { bs++; p++; }
            if (*p == '"') {
                for (int i = 0; i < bs / 2; i++) out[k++] = '\\';
                if (bs & 1) { out[k++] = '"'; p++; }
                else if (inq && p[1] == '"') { out[k++] = '"'; p += 2; }  /* "" inside quotes */
                else { inq = !inq; p++; }
            } else { for (int i = 0; i < bs; i++) out[k++] = '\\'; if (*p && (inq || (*p != ' ' && *p != '\t'))) out[k++] = *p++; }
        }
        out[k++] = 0;
    }
    v[a] = NULL;
    *argc = a;
    return v;
}

/* ==== ShellExecute ======================================================================================== */
typedef struct { DWORD cb; void *r1, *desk, *title; DWORD x, y, w, h, xc, yc, fill, flags; u16 show, r2; void *r3, *in, *out, *err; } STARTUPINFOW_;
typedef struct { HANDLE hProcess, hThread; DWORD pid, tid; } PROCINFO_;
typedef BOOL (WINAPI *createproc_fn)(const wchar *, wchar *, void *, void *, BOOL, DWORD, void *, const wchar *, void *, PROCINFO_ *);
typedef BOOL (WINAPI *closeh_fn)(HANDLE);
#define SE_ERR_FNF 2
#define SE_ERR_PNF 3
#define SE_ERR_NOASSOC 31
static int find_file(const wchar *file, const wchar *dir, wchar *out)
{
    wchar t[520];
    if ((file[0] && file[1] == ':') || file[0] == '\\') { wcpy(out, file, 520); return attr(out) != 0xFFFFFFFF; }
    static const char *const where[] = { NULL, "", "C:\\PORTALS\\APPS\\", "C:\\PORTALS\\SYSTEM\\", "C:\\PORTALS\\" };
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < 5; i++) {
            if (i == 0) { if (!dir || !*dir) continue; wcpy(t, dir, 520); if (t[wlen(t) - 1] != '\\') wcata(t, "\\", 520); }
            else { t[0] = 0; wcata(t, where[i], 520); }
            wcat(t, file, 520);
            if (pass) wcata(t, ".exe", 520);
            if (attr(t) != 0xFFFFFFFF && !is_dir(t)) {
                typedef u32 (WINAPI *gfp_fn)(const wchar *, u32, wchar *, wchar **);
                DLLFN(gfp, "kernel32.dll", "GetFullPathNameW", gfp_fn);
                if (!gfp || !gfp(t, 520, out, NULL)) wcpy(out, t, 520);
                return 1;
            }
        }
    wcpy(out, file, 520);
    return 0;
}
static const wchar *ext_of(const wchar *p)
{
    const wchar *dot = NULL;
    for (const wchar *q = p; *q; q++) { if (*q == '.') dot = q; if (*q == '\\' || *q == '/') dot = NULL; }
    return dot;
}
/* the command template for a file type and verb, from HKCR */
static int assoc_command(const wchar *path, const wchar *verb, wchar *cmd, int cch, wchar *progid_out)
{
    const wchar *e = ext_of(path);
    wchar progid[260], key[600];
    if (e) { if (!reg_strw(HKCR, e, NULL, progid, 260) || !progid[0]) wcpy(progid, e, 260); }
    else if (path[0] && path[1] != ':' && path[0] != '\\') {        /* "http:..." style protocols */
        int k = 0;
        while (path[k] && path[k] != ':' && k < 63) k++;
        if (path[k] != ':') return 0;
        wcpy(progid, path, k + 1);
    } else return 0;
    if (progid_out) wcpy(progid_out, progid, 260);
    wchar v[64];
    if (verb && *verb) wcpy(v, verb, 64);
    else {
        wcpy(key, progid, 600); wcata(key, "\\shell", 600);
        if (!reg_strw(HKCR, key, NULL, v, 64) || !v[0]) wcpy(v, (const wchar *)L"open", 64);
    }
    wcpy(key, progid, 600); wcata(key, "\\shell\\", 600); wcat(key, v, 600); wcata(key, "\\command", 600);
    return reg_strw(HKCR, key, NULL, cmd, cch) && cmd[0];
}
/* put the file and parameters into a command template */
static void expand_command(const wchar *tmpl, const wchar *file, const wchar *params, wchar *out, int cch)
{
    int k = 0, used = 0;
    for (const wchar *t = tmpl; *t && k < cch - 1; t++) {
        if (*t == '%' && (t[1] == '1' || t[1] == 'L' || t[1] == 'l')) { for (const wchar *f = file; *f && k < cch - 1; f++) out[k++] = *f; t++; used = 1; }
        else if (*t == '%' && t[1] == '*') { for (const wchar *f = params ? params : (const wchar *)L""; *f && k < cch - 1; f++) out[k++] = *f; t++; }
        else if (*t == '%' && t[1] >= '2' && t[1] <= '9') t++;
        else out[k++] = *t;
    }
    out[k] = 0;
    if (!used) { wcata(out, " \"", cch); wcat(out, file, cch); wcata(out, "\"", cch); }
}
/* elevate = 1: the "runas" verb. A program whose manifest asks for an administrator
 * (CreateProcess fails with ERROR_ELEVATION_REQUIRED) goes the same way: the kernel shows the
 * User Account Control prompt on the secure desktop and starts it elevated (src/se.c). */
static int run_as(wchar *cmdline, const wchar *dir, HANDLE *proc, int elevate);
static int run(wchar *cmdline, const wchar *dir, HANDLE *proc) { return run_as(cmdline, dir, proc, 0); }
typedef BOOL (WINAPI *elevate_fn)(const wchar *, void *);
typedef u32 (WINAPI *gle_fn)(void);
static int run_as(wchar *cmdline, const wchar *dir, HANDLE *proc, int elevate)
{
    DLLFN(cp, "kernel32.dll", "CreateProcessW", createproc_fn);
    DLLFN(ch, "kernel32.dll", "CloseHandle", closeh_fn);
    if (!cp) return 0;
    STARTUPINFOW_ si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    PROCINFO_ pi;
    memset(&pi, 0, sizeof pi);
    char a[600];
    w2a(cmdline, a, sizeof a);
    DLLFN(el, "advapi32.dll", "PortalsCreateProcessElevated", elevate_fn);
    DLLFN(gle, "kernel32.dll", "GetLastError", gle_fn);
    int started = !elevate && cp(NULL, cmdline, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi);
    if (!started && el && (elevate || (gle && gle() == 740))) {
        gui_log("[shell] ShellExecute: %s needs an administrator: asking\n", a);
        started = el(cmdline, &pi);
        if (!started) { gui_log("[shell] ShellExecute: elevation of %s refused or failed (error %u)\n", a, gle ? gle() : 0); return 0; }
    }
    if (!started) { gui_log("[shell] ShellExecute: cannot start %s\n", a); return 0; }
    gui_log("[shell] ShellExecute started %s (process %u)\n", a, pi.pid);
    if (ch) ch(pi.hThread);
    if (proc) *proc = pi.hProcess; else if (ch) ch(pi.hProcess);
    return 1;
}
/* returns > 32 on success, SE_ERR_* otherwise */
static int shell_execute(const wchar *verb, const wchar *file, const wchar *params, const wchar *dir, HANDLE *proc, const wchar *cls)
{
    if (!file || !*file) return SE_ERR_FNF;
    wchar path[520], tmpl[1040], cmd[1600];
    int found = find_file(file, dir, path);
    const wchar *e = ext_of(path);
    int is_url = !found && !e && file[1] != ':' && ext_of(file) == NULL;
    for (const wchar *q = file; *q; q++) if (*q == ':' && q - file > 1) is_url = 1;
    if (!found && !is_url) { set_err(2); return SE_ERR_FNF; }
    if (found && is_dir(path)) {                                   /* a folder: in the file manager (core/shell/files) */
        cmd[0] = 0;
        wcata(cmd, "explorer.exe \"", 1600); wcat(cmd, path, 1600); wcata(cmd, "\"", 1600);
        if (run(cmd, dir, proc)) return 42;
        set_err(1155);
        return SE_ERR_NOASSOC;
    }
    int is_exe = e && (!wicmp(e, (const wchar *)L".exe") || !wicmp(e, (const wchar *)L".com"));
    if (is_exe && (!verb || !*verb || !wicmp(verb, (const wchar *)L"open") || !wicmp(verb, (const wchar *)L"runas"))) {
        cmd[0] = 0;
        wcata(cmd, "\"", 1600); wcat(cmd, path, 1600); wcata(cmd, "\"", 1600);
        if (params && *params) { wcata(cmd, " ", 1600); wcat(cmd, params, 1600); }
        if (run_as(cmd, dir, proc, verb && !wicmp(verb, (const wchar *)L"runas"))) return 42;
        DLLFN(gle, "kernel32.dll", "GetLastError", gle_fn);
        return gle && gle() == 1223 ? 5 : SE_ERR_FNF;                 /* refused: SE_ERR_ACCESSDENIED, ERROR_CANCELLED */
    }
    int ok;
    if (cls && *cls) {                                             /* SEE_MASK_CLASSNAME */
        wchar key[600], v[64];
        wcpy(v, verb && *verb ? verb : (const wchar *)L"open", 64);
        wcpy(key, cls, 600); wcata(key, "\\shell\\", 600); wcat(key, v, 600); wcata(key, "\\command", 600);
        ok = reg_strw(HKCR, key, NULL, tmpl, 1040);
    } else ok = assoc_command(found ? path : file, verb, tmpl, 1040, NULL);
    if (!ok) {
        char a[300];
        w2a(path, a, sizeof a);
        gui_log("[shell] ShellExecute %s: no program for this file type\n", a);
        set_err(1155);
        return SE_ERR_NOASSOC;
    }
    expand_command(tmpl, found ? path : file, params, cmd, 1600);
    return run(cmd, dir, proc) ? 42 : SE_ERR_FNF;
}
static HINSTANCE WINAPI ShellExecuteW(HWND h, const wchar *verb, const wchar *file, const wchar *params, const wchar *dir, int show)
{
    (void)h; (void)show;
    return (HINSTANCE)(ULONG_PTR)shell_execute(verb, file, params, dir, NULL, NULL);
}
static HINSTANCE WINAPI ShellExecuteA(HWND h, const char *verb, const char *file, const char *params, const char *dir, int show)
{
    wchar *v = verb ? a2w_dup(verb) : NULL, *f = file ? a2w_dup(file) : NULL, *p = params ? a2w_dup(params) : NULL, *d = dir ? a2w_dup(dir) : NULL;
    HINSTANCE r = ShellExecuteW(h, v, f, p, d, show);
    proc_free(v); proc_free(f); proc_free(p); proc_free(d);
    return r;
}
typedef struct { DWORD cbSize, fMask; HWND hwnd; const void *lpVerb, *lpFile, *lpParameters, *lpDirectory; int nShow; HINSTANCE hInstApp;
                 void *lpIDList; const void *lpClass; HKEY hkeyClass; DWORD dwHotKey; HANDLE hIcon; HANDLE hProcess; } SHELLEXECUTEINFO_;
#define SEE_MASK_CLASSNAME 1
#define SEE_MASK_IDLIST 4
#define SEE_MASK_NOCLOSEPROCESS 0x40
static BOOL sh_exec_ex(SHELLEXECUTEINFO_ *s, int ansi)
{
    if (!s || s->cbSize < sizeof *s) { set_err(87); return FALSE; }
    wchar *v = NULL, *f = NULL, *p = NULL, *d = NULL, *c = NULL;
    if (ansi) {
        v = s->lpVerb ? a2w_dup(s->lpVerb) : NULL; f = s->lpFile ? a2w_dup(s->lpFile) : NULL; p = s->lpParameters ? a2w_dup(s->lpParameters) : NULL;
        d = s->lpDirectory ? a2w_dup(s->lpDirectory) : NULL; c = (s->fMask & SEE_MASK_CLASSNAME) && s->lpClass ? a2w_dup(s->lpClass) : NULL;
    }
    const wchar *file = ansi ? f : s->lpFile;
    wchar idpath[260];
    if (!file && (s->fMask & SEE_MASK_IDLIST) && pidl_path(s->lpIDList, idpath, 260)) file = idpath;
    HANDLE hp = NULL;
    int r = shell_execute(ansi ? v : s->lpVerb, file, ansi ? p : s->lpParameters, ansi ? d : s->lpDirectory,
                          (s->fMask & SEE_MASK_NOCLOSEPROCESS) ? &hp : NULL, (s->fMask & SEE_MASK_CLASSNAME) ? (ansi ? c : s->lpClass) : NULL);
    s->hInstApp = (HINSTANCE)(ULONG_PTR)r;
    s->hProcess = hp;
    proc_free(v); proc_free(f); proc_free(p); proc_free(d); proc_free(c);
    return r > 32;
}
static BOOL WINAPI ShellExecuteExW(void *s) { return sh_exec_ex(s, 0); }
static BOOL WINAPI ShellExecuteExA(void *s) { return sh_exec_ex(s, 1); }
static HINSTANCE WINAPI FindExecutableW(const wchar *file, const wchar *dir, wchar *out)
{
    wchar path[520], tmpl[1040];
    if (!out) return (HINSTANCE)(ULONG_PTR)SE_ERR_FNF;
    out[0] = 0;
    if (!file || !find_file(file, dir, path)) return (HINSTANCE)(ULONG_PTR)SE_ERR_FNF;
    const wchar *e = ext_of(path);
    if (e && !wicmp(e, (const wchar *)L".exe")) { wcpy(out, path, 260); return (HINSTANCE)42; }
    if (!assoc_command(path, NULL, tmpl, 1040, NULL)) return (HINSTANCE)(ULONG_PTR)SE_ERR_NOASSOC;
    const wchar *t = tmpl;
    int k = 0;
    if (*t == '"') { t++; while (*t && *t != '"' && k < 259) out[k++] = *t++; }
    else while (*t && *t != ' ' && k < 259) out[k++] = *t++;
    out[k] = 0;
    return (HINSTANCE)42;
}

/* ==== SHFileOperation ==================================================================================== */
typedef struct PACKED86 { HWND hwnd; UINT wFunc; const void *pFrom, *pTo; u16 fFlags; BOOL fAnyOperationsAborted; void *hNameMappings; const void *lpszProgressTitle; } SHFILEOPSTRUCT_;
#define FO_MOVE 1
#define FO_COPY 2
#define FO_DELETE 3
#define FO_RENAME 4
#define FOF_MULTIDESTFILES 1
#define FOF_FILESONLY 0x80
typedef struct { u32 attrs; u32 ctime[2], atime[2], mtime[2]; u32 size_hi, size_lo, r0, r1; wchar name[260]; wchar alt[14]; u8 pad[64]; } FINDDATA;   /* WIN32_FIND_DATAW */
typedef void *(WINAPI *findfirst_fn)(const wchar *, FINDDATA *);
typedef BOOL (WINAPI *findnext_fn)(void *, FINDDATA *);
typedef BOOL (WINAPI *findclose_fn)(void *);
typedef BOOL (WINAPI *copyfile_fn)(const wchar *, const wchar *, BOOL);
typedef BOOL (WINAPI *movefile_fn)(const wchar *, const wchar *, DWORD);
typedef BOOL (WINAPI *delfile_fn)(const wchar *);
typedef u32 (WINAPI *lasterr_fn)(void);
static u32 last_err(void) { DLLFN(f, "kernel32.dll", "GetLastError", lasterr_fn); u32 e = f ? f() : 0; return e ? e : 1117; }
static u32 copy_tree(const wchar *from, const wchar *to)
{
    if (!is_dir(from)) { DLLFN(cf, "kernel32.dll", "CopyFileW", copyfile_fn); return cf && cf(from, to, FALSE) ? 0 : last_err(); }
    if (!is_dir(to) && !create_tree(to)) return last_err();
    DLLFN(ff, "kernel32.dll", "FindFirstFileW", findfirst_fn);
    DLLFN(fn, "kernel32.dll", "FindNextFileW", findnext_fn);
    DLLFN(fc, "kernel32.dll", "FindClose", findclose_fn);
    wchar q[540];
    wcpy(q, from, 520); wcata(q, "\\*", 540);
    FINDDATA fd;
    void *h = ff ? ff(q, &fd) : (void *)-1;
    u32 r = 0;
    if (h == (void *)-1 || !h) return 0;
    do {
        if (fd.name[0] == '.' && (!fd.name[1] || (fd.name[1] == '.' && !fd.name[2]))) continue;
        wchar a[540], b[540];
        wcpy(a, from, 520); wcata(a, "\\", 540); wcat(a, fd.name, 540);
        wcpy(b, to, 520); wcata(b, "\\", 540); wcat(b, fd.name, 540);
        r = copy_tree(a, b);
    } while (!r && fn && fn(h, &fd));
    if (fc) fc(h);
    return r;
}
static u32 delete_tree(const wchar *p)
{
    if (!is_dir(p)) { DLLFN(df, "kernel32.dll", "DeleteFileW", delfile_fn); return df && df(p) ? 0 : last_err(); }
    DLLFN(ff, "kernel32.dll", "FindFirstFileW", findfirst_fn);
    DLLFN(fn, "kernel32.dll", "FindNextFileW", findnext_fn);
    DLLFN(fc, "kernel32.dll", "FindClose", findclose_fn);
    DLLFN(rd, "kernel32.dll", "RemoveDirectoryW", delfile_fn);
    wchar q[540];
    wcpy(q, p, 520); wcata(q, "\\*", 540);
    FINDDATA fd;
    void *h = ff ? ff(q, &fd) : (void *)-1;
    u32 r = 0;
    if (h != (void *)-1 && h) {
        do {
            if (fd.name[0] == '.' && (!fd.name[1] || (fd.name[1] == '.' && !fd.name[2]))) continue;
            wchar a[540];
            wcpy(a, p, 520); wcata(a, "\\", 540); wcat(a, fd.name, 540);
            r = delete_tree(a);
        } while (!r && fn && fn(h, &fd));
        if (fc) fc(h);
    }
    if (r) return r;
    return rd && rd(p) ? 0 : last_err();
}
static int has_wild(const wchar *s) { for (; *s; s++) if (*s == '*' || *s == '?') return 1; return 0; }
static const wchar *base_name(const wchar *p) { const wchar *b = p; for (; *p; p++) if (*p == '\\' || *p == '/') b = p + 1; return b; }
static u32 one_op(UINT op, const wchar *src, const wchar *dst, u16 flags)
{
    wchar target[540];
    if (op == FO_DELETE) return delete_tree(src);
    if (!dst || !*dst) return 1223;
    if (is_dir(dst) && op != FO_RENAME) { wcpy(target, dst, 520); if (target[wlen(target) - 1] != '\\') wcata(target, "\\", 540); wcat(target, base_name(src), 540); }
    else wcpy(target, dst, 540);
    (void)flags;
    if (op == FO_COPY) return copy_tree(src, target);
    DLLFN(mf, "kernel32.dll", "MoveFileExW", movefile_fn);
    if (mf && mf(src, target, 2 | 1)) return 0;                     /* MOVEFILE_COPY_ALLOWED | REPLACE_EXISTING */
    u32 r = copy_tree(src, target);
    return r ? r : delete_tree(src);
}
static int file_op(SHFILEOPSTRUCT_ *s, int ansi)
{
    if (!s || !s->pFrom) return 87;
    s->fAnyOperationsAborted = FALSE;
    /* the lists as W */
    const void *lists[2] = { s->pFrom, s->pTo };
    wchar *w[2] = { NULL, NULL };
    for (int k = 0; k < 2; k++) {
        if (!lists[k]) continue;
        if (!ansi) { w[k] = (wchar *)lists[k]; continue; }
        const char *a = lists[k];
        int n = 0;
        while (a[n] || a[n + 1]) n++;
        w[k] = proc_alloc((size_t)(n + 2) * 2 * 2);
        if (!w[k]) return 8;
        int o = 0;
        for (const char *q = a; *q; q += strlen(q) + 1) { a2w(q, w[k] + o, n + 2); o += wlen(w[k] + o) + 1; }
        w[k][o] = 0;
    }
    u32 r = 0;
    const wchar *to = w[1];
    for (const wchar *f = w[0]; *f && !r; f += wlen(f) + 1) {
        const wchar *dst = to;
        if ((s->fFlags & FOF_MULTIDESTFILES) && to && *to) to += wlen(to) + 1;
        if (has_wild(f)) {
            wchar dir[520];
            wcpy(dir, f, 520);
            int k = wlen(dir);
            while (k > 0 && dir[k - 1] != '\\') k--;
            dir[k] = 0;
            DLLFN(ff, "kernel32.dll", "FindFirstFileW", findfirst_fn);
            DLLFN(fn, "kernel32.dll", "FindNextFileW", findnext_fn);
            DLLFN(fc, "kernel32.dll", "FindClose", findclose_fn);
            FINDDATA fd;
            void *h = ff ? ff(f, &fd) : (void *)-1;
            if (h == (void *)-1 || !h) continue;
            do {
                if (fd.name[0] == '.' && (!fd.name[1] || (fd.name[1] == '.' && !fd.name[2]))) continue;
                if ((s->fFlags & FOF_FILESONLY) && (fd.attrs & 0x10)) continue;
                wchar one[540];
                wcpy(one, dir, 520); wcat(one, fd.name, 540);
                r = one_op(s->wFunc, one, dst, s->fFlags);
            } while (!r && fn && fn(h, &fd));
            if (fc) fc(h);
        } else {
            if (attr(f) == 0xFFFFFFFF) { r = 2; break; }           /* ERROR_FILE_NOT_FOUND */
            r = one_op(s->wFunc, f, dst, s->fFlags);
        }
    }
    if (ansi) { proc_free(w[0]); proc_free(w[1]); }
    char a[80];
    fmt_snprintf(a, sizeof a, "[shell] SHFileOperation %s: %s\n", s->wFunc == FO_COPY ? "copy" : s->wFunc == FO_MOVE ? "move" : s->wFunc == FO_DELETE ? "delete" : "rename", r ? "failed" : "done");
    sys_debug(a);
    return (int)r;
}
static int WINAPI SHFileOperationW(void *s) { return file_op(s, 0); }
static int WINAPI SHFileOperationA(void *s) { return file_op(s, 1); }

/* ==== SHBrowseForFolder ================================================================================ */
typedef struct { HWND hwndOwner; const void *pidlRoot; void *pszDisplayName; const void *lpszTitle; UINT ulFlags; void *lpfn; LPARAM lParam; int iImage; } BROWSEINFO_;
static void *browse(BROWSEINFO_ *bi, int ansi)
{
    if (!bi || !portals_file_dialog) return NULL;
    pfd_params p;
    memset(&p, 0, sizeof p);
    wchar res[520], title[260], root[260];
    p.owner = bi->hwndOwner; p.folders = 1; p.result = res; p.result_cch = 520;
    if (bi->lpszTitle) { if (ansi) a2w(bi->lpszTitle, title, 260); else wcpy(title, bi->lpszTitle, 260); p.title = title; }
    if (bi->pidlRoot && pidl_path(bi->pidlRoot, root, 260)) p.initial_dir = root;
    if (portals_file_dialog(&p) != 1) return NULL;
    if (bi->pszDisplayName) {
        const wchar *b = base_name(res);
        if (!*b) b = res;
        if (ansi) w2a(b, bi->pszDisplayName, 260); else wcpy(bi->pszDisplayName, b, 260);
    }
    return pidl_from_path(res);
}
static void *WINAPI SHBrowseForFolderW(void *bi) { return browse(bi, 0); }
static void *WINAPI SHBrowseForFolderA(void *bi) { return browse(bi, 1); }

/* ==== file info ========================================================================================= */
typedef struct { HICON hIcon; int iIcon; DWORD dwAttributes; wchar szDisplayName[260]; wchar szTypeName[80]; } SHFILEINFOW_;
#define SHGFI_ICON 0x100
#define SHGFI_DISPLAYNAME 0x200
#define SHGFI_TYPENAME 0x400
#define SHGFI_ATTRIBUTES 0x800
#define SHGFI_USEFILEATTRIBUTES 0x10
#define SHGFI_PIDL 0x8
HICON shell_file_icon(const wchar *path, DWORD attr, int small);
static ULONG_PTR WINAPI SHGetFileInfoW(const wchar *path, DWORD fattr, SHFILEINFOW_ *out, UINT cb, UINT flags)
{
    (void)cb;
    wchar p[520];
    if (flags & SHGFI_PIDL) { if (!pidl_path(path, p, 520)) return 0; } else wcpy(p, path ? path : (const wchar *)L"", 520);
    DWORD a = (flags & SHGFI_USEFILEATTRIBUTES) ? fattr : attr(p);
    if (a == 0xFFFFFFFF) return 0;
    if (!out) return 1;
    memset(out, 0, sizeof *out);
    if (flags & SHGFI_DISPLAYNAME) { const wchar *b = base_name(p); wcpy(out->szDisplayName, *b ? b : p, 260); }
    if (flags & SHGFI_TYPENAME) {
        if (a & 0x10) wcpy(out->szTypeName, (const wchar *)L"File folder", 80);
        else {
            const wchar *e = ext_of(p);
            wchar progid[260], desc[80];
            if (e && reg_strw(HKCR, e, NULL, progid, 260) && reg_strw(HKCR, progid, NULL, desc, 80) && desc[0]) wcpy(out->szTypeName, desc, 80);
            else if (e) { int k = 0; for (const wchar *q = e + 1; *q && k < 60; q++) out->szTypeName[k++] = (*q >= 'a' && *q <= 'z') ? (wchar)(*q - 32) : *q; out->szTypeName[k] = 0; wcata(out->szTypeName, " File", 80); }
            else wcpy(out->szTypeName, (const wchar *)L"File", 80);
        }
    }
    if (flags & SHGFI_ATTRIBUTES) out->dwAttributes = (a & 0x10) ? 0x20000000 | 0x40000000 : 0x40000000;   /* SFGAO_FOLDER, SFGAO_FILESYSTEM */
    if (flags & SHGFI_ICON) out->hIcon = shell_file_icon(p, a, flags & 1);                               /* shmore.c */
    return 1;
}

/* ==== stubs: notification area, change notifications (drag and drop of files: drop.c) ====================== */
/* Shell_NotifyIcon and SHAppBarMessage: ../../gui/user/shellapi.c (the notification area lives in win32k) */
static void WINAPI SHChangeNotify(long ev, UINT flags, const void *a, const void *b) { (void)ev; (void)flags; (void)a; (void)b; }
static void WINAPI SHAddToRecentDocs(UINT flags, const void *pv) { (void)flags; (void)pv; }
static HRESULT WINAPI SHEmptyRecycleBinW(HWND h, const wchar *root, DWORD flags) { (void)h; (void)root; (void)flags; return S_OK; }
static HRESULT WINAPI SHQueryRecycleBinW(const wchar *root, void *info) { (void)root; if (info) memset((u8 *)info + 8, 0, 16); return S_OK; }
typedef BOOL (WINAPI *isadmin_fn)(void);
static BOOL WINAPI IsUserAnAdmin(void) { DLLFN(f, "advpack.dll", "IsUserAnAdmin", isadmin_fn); return f ? f() : FALSE; }   /* src/user/security.c: the token */
static int WINAPI ShellAboutW(HWND h, const wchar *app, const wchar *other, HICON icon)
{
    (void)icon;
    wchar t[600];
    t[0] = 0;
    wcata(t, "Portals ", 600); wcata(t, PORTALS_VERSION, 600); wcata(t, " (Windows 11 compatible, 10.0.22631)\n", 600);
    if (other) wcat(t, other, 600);
    return MessageBoxW_(h, t, app ? app : (const wchar *)L"About", 0x40);
}
int MessageBoxW_(HWND h, const wchar *t, const wchar *c, UINT f) { typedef int (WINAPI *mb_fn)(HWND, const wchar *, const wchar *, UINT); DLLFN(mb, "user32.dll", "MessageBoxW", mb_fn); return mb ? mb(h, t, c, f) : 0; }
static HRESULT WINAPI SHGetDesktopFolder(void **out) { if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI SHGetStockIconInfo(int id, UINT flags, void *info) { (void)id; (void)flags; (void)info; return E_NOTIMPL; }
static HRESULT WINAPI SetCurrentProcessExplicitAppUserModelID(const wchar *id) { (void)id; return S_OK; }

/* ==== shlwapi: path helpers ============================================================================== */
static BOOL WINAPI PathFileExistsW(const wchar *p) { return p && attr(p) != 0xFFFFFFFF; }
static BOOL WINAPI PathFileExistsA(const char *p) { wchar w[520]; if (!p) return FALSE; a2w(p, w, 520); return PathFileExistsW(w); }
static BOOL WINAPI PathIsDirectoryW(const wchar *p) { return p && is_dir(p) ? 0x10 : FALSE; }
static wchar *WINAPI PathFindFileNameW(const wchar *p) { return (wchar *)base_name(p ? p : (const wchar *)L""); }
static wchar *WINAPI PathFindExtensionW(const wchar *p) { if (!p) return NULL; const wchar *e = ext_of(p); return (wchar *)(e ? e : p + wlen(p)); }
static BOOL WINAPI PathRemoveFileSpecW(wchar *p)
{
    if (!p) return FALSE;
    int n = wlen(p), k = n;
    while (k > 0 && p[k - 1] != '\\' && p[k - 1] != '/') k--;
    if (k == 0) { if (n) { p[0] = 0; return TRUE; } return FALSE; }
    if (k == 3 && p[1] == ':') { if (n > 3) { p[3] = 0; return TRUE; } return FALSE; }
    if (k == 1) { p[1] = 0; return n > 1; }
    p[k - 1] = 0;
    return TRUE;
}
static wchar *WINAPI PathAddBackslashW(wchar *p) { if (!p) return NULL; int n = wlen(p); if (n && p[n - 1] != '\\' && n < 259) { p[n] = '\\'; p[n + 1] = 0; n++; } return p + n; }
static wchar *WINAPI PathCombineW(wchar *out, const wchar *dir, const wchar *file)
{
    if (!out) return NULL;
    wchar t[520];
    if (file && ((file[0] && file[1] == ':') || file[0] == '\\')) wcpy(t, file, 520);
    else { wcpy(t, dir ? dir : (const wchar *)L"", 520); if (file && *file) { if (t[0] && t[wlen(t) - 1] != '\\') wcata(t, "\\", 520); wcat(t, file, 520); } }
    wcpy(out, t, 260);
    return out;
}
static BOOL WINAPI PathAppendW(wchar *p, const wchar *more) { if (!p) return FALSE; wchar t[260]; PathCombineW(t, p, more && (more[0] == '\\') ? more + 1 : more); wcpy(p, t, 260); return TRUE; }
static void WINAPI PathStripPathW(wchar *p) { if (p) { const wchar *b = base_name(p); memmove(p, b, (size_t)(wlen(b) + 1) * 2); } }
static void WINAPI PathRemoveExtensionW(wchar *p) { if (p) { wchar *e = (wchar *)ext_of(p); if (e) *e = 0; } }
static BOOL WINAPI PathRenameExtensionW(wchar *p, const wchar *ext) { if (!p) return FALSE; PathRemoveExtensionW(p); wcat(p, ext, 260); return TRUE; }
static BOOL WINAPI PathIsRelativeW(const wchar *p) { return !p || !((p[0] && p[1] == ':') || p[0] == '\\'); }
static void WINAPI PathRemoveBlanksW(wchar *p) { if (!p) return; int s = 0; while (p[s] == ' ') s++; int n = wlen(p + s); memmove(p, p + s, (size_t)(n + 1) * 2); while (n && p[n - 1] == ' ') p[--n] = 0; }
static void WINAPI PathQuoteSpacesW(wchar *p) { if (!p) return; int sp = 0; for (wchar *q = p; *q; q++) if (*q == ' ') sp = 1; if (!sp) return; int n = wlen(p); if (n > 256) return; memmove(p + 1, p, (size_t)(n + 1) * 2); p[0] = '"'; p[n + 1] = '"'; p[n + 2] = 0; }
static void WINAPI PathUnquoteSpacesW(wchar *p) { if (!p) return; int n = wlen(p); if (n >= 2 && p[0] == '"' && p[n - 1] == '"') { memmove(p, p + 1, (size_t)(n - 2) * 2); p[n - 2] = 0; } }
static int WINAPI StrCmpIW(const wchar *a, const wchar *b) { return wicmp(a ? a : (const wchar *)L"", b ? b : (const wchar *)L""); }
static wchar *WINAPI StrStrIW(const wchar *h, const wchar *n)
{
    if (!h || !n) return NULL;
    int ln = wlen(n);
    for (; *h; h++) { int k = 0; while (k < ln && h[k] && ((h[k] | 32) == (n[k] | 32))) k++; if (k == ln) return (wchar *)h; }
    return NULL;
}

extern HRESULT WINAPI SHCreateItemFromParsingName(const wchar *path, void *bc, const IID *iid, void **out);
#define E(n) { #n, (void *)n }
static const export_t shell32_exports[] = {
    E(CommandLineToArgvW),
    E(FindExecutableW), E(ILClone), E(ILCreateFromPathA), E(ILCreateFromPathW), { "ILCreateFromPath", (void *)ILCreateFromPathW },
    E(ILFindLastID), E(ILFree), E(ILGetSize), E(ILIsEqual), E(ILRemoveLastID), E(IsUserAnAdmin), E(SHAddToRecentDocs),
    E(SHBrowseForFolderA), E(SHBrowseForFolderW), { "SHBrowseForFolder", (void *)SHBrowseForFolderA }, E(SHChangeNotify),
    E(SHCreateDirectory), E(SHCreateDirectoryExA), E(SHCreateDirectoryExW), E(SHCreateItemFromParsingName),
    E(SHEmptyRecycleBinW), E(SHFileOperationA), E(SHFileOperationW), { "SHFileOperation", (void *)SHFileOperationA },
    E(SHGetDesktopFolder), E(SHGetFileInfoW), E(SHGetFolderLocation), E(SHGetFolderPathA), E(SHGetFolderPathAndSubDirW),
    E(SHGetFolderPathW), E(SHGetKnownFolderIDList), E(SHGetKnownFolderPath), E(SHGetMalloc), E(SHGetPathFromIDListA),
    E(SHGetPathFromIDListEx), E(SHGetPathFromIDListW), { "SHGetPathFromIDList", (void *)SHGetPathFromIDListA },
    E(SHGetSpecialFolderLocation), E(SHGetSpecialFolderPathA), E(SHGetSpecialFolderPathW), E(SHGetStockIconInfo),
    E(SHParseDisplayName), E(SHQueryRecycleBinW), E(SetCurrentProcessExplicitAppUserModelID), E(ShellAboutW),
    E(ShellExecuteA), E(ShellExecuteExA), E(ShellExecuteExW), E(ShellExecuteW), { "ShellExecuteEx", (void *)ShellExecuteExA },

    { NULL, NULL }
};
USER_DLL(shell32, "shell32.dll", shell32_exports);
static const export_t shlwapi_exports[] = {
    E(PathAddBackslashW), E(PathAppendW), E(PathCombineW), E(PathFileExistsA), E(PathFileExistsW), E(PathFindExtensionW),
    E(PathFindFileNameW), E(PathIsDirectoryW), E(PathIsRelativeW), E(PathQuoteSpacesW), E(PathRemoveBlanksW),
    E(PathRemoveExtensionW), E(PathRemoveFileSpecW), E(PathRenameExtensionW), E(PathStripPathW), E(PathUnquoteSpacesW),
    E(StrCmpIW), E(StrStrIW),
    { NULL, NULL }
};
USER_DLL(shlwapi, "shlwapi.dll", shlwapi_exports);
/* api-ms-win-shcore-* -> shcore.dll: the known-folder path wrapper lives there on Windows too */
static const export_t shcore_exports[] = { { "SHGetKnownFolderPath", (void *)SHGetKnownFolderPath_Wrap }, { NULL, NULL } };
USER_DLL(shcore_sh, "shcore.dll", shcore_exports);

/* shfolder.dll: what setup programs brought along for Windows 95, and load from the system folder ever since */
static const export_t shfolder_exports[] = { E(SHGetFolderPathA), E(SHGetFolderPathW), { NULL, NULL } };
USER_DLL(shfolder, "shfolder.dll", shfolder_exports);
