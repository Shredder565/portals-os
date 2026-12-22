/*
 * fonts.c - gdi32's font list functions over the kernel's TrueType faces
 * (kernel/font.c): EnumFontFamilies(Ex)(A/W), EnumFonts(A/W),
 * AddFontResource(Ex)(A/W), RemoveFontResource(Ex)(A/W), GetKerningPairs,
 * GetFontUnicodeRanges (approximate), and the font substitutes:
 * HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\FontSubstitutes is
 * completed with Portals' defaults where it has no value yet ("Segoe UI",
 * "Arial", "Tahoma" -> Liberation Sans; "Courier New", "Consolas" -> DejaVu
 * Sans Mono; "MS Gothic", "SimSun"... -> the CJK subset) the first time a
 * program creates a font, and its values are handed to the kernel, which
 * follows them (chains too: "MS Shell Dlg" -> "Microsoft Sans Serif" ->
 * Liberation Sans) when it matches a LOGFONT's face name. HKLM\...\Fonts
 * gets an entry per loaded face ("Liberation Sans (TrueType)" = file).
 */
#include "u.h"

GUI_SYSCALL(NtFont, 0x10D2);
enum { FONT_ADD, FONT_REMOVE, FONT_ENUM, FONT_SUBST_STATE, FONT_SUBST_DEFAULT, FONT_SUBST_SET, FONT_KERN, FONT_WAIT };
typedef struct { wchar family[32], style[32], full[64], file[64]; int weight, italic, fixed, kind, upem, asc, desc, avg, maxw, glyphs; } font_desc;

typedef void *HKEY;
typedef long (WINAPI *regcreate_fn)(HKEY, const wchar *, DWORD, wchar *, DWORD, DWORD, void *, HKEY *, DWORD *);
typedef long (WINAPI *regenum_fn)(HKEY, DWORD, wchar *, DWORD *, DWORD *, DWORD *, BYTE *, DWORD *);
typedef long (WINAPI *regset_fn)(HKEY, const wchar *, DWORD, DWORD, const BYTE *, DWORD);
typedef long (WINAPI *regclose_fn)(HKEY);
static void *afn(const char *n) { return find_export(find_dll("advapi32.dll"), n); }

/* the family's own spelling of a lower-case name ("dejavu sans mono" -> "DejaVu Sans Mono") */
static void proper_name(const char *lc, wchar *out, int n)
{
    font_desc fd;
    for (int i = 0; SYS(NtFont, FONT_ENUM, i, &fd); i++) {
        char a[64];
        w2a(fd.family, a, sizeof a);
        int same = 1;
        for (int k = 0; same && (a[k] || lc[k]); k++) {
            char c = a[k] >= 'A' && a[k] <= 'Z' ? (char)(a[k] + 32) : a[k];
            if (c != lc[k]) same = 0;
        }
        if (same) { wcpy(out, fd.family, n); return; }
    }
    char t[64];
    int up = 1, k = 0;
    for (; lc[k] && k < 63; k++) { t[k] = (up && lc[k] >= 'a' && lc[k] <= 'z') ? (char)(lc[k] - 32) : lc[k]; up = lc[k] == ' '; }
    t[k] = 0;
    a2w(t, out, n);
}

void font_subst_sync(void)
{
    static int done;
    if (done) return;
    done = 1;
    if (SYS(NtFont, FONT_SUBST_STATE)) return;               /* another program did it already */
    regcreate_fn create = (regcreate_fn)afn("RegCreateKeyExW");
    regenum_fn en = (regenum_fn)afn("RegEnumValueW");
    regset_fn set = (regset_fn)afn("RegSetValueExW");
    regclose_fn close = (regclose_fn)afn("RegCloseKey");
    if (!create || !en || !set || !close) return;
    HKEY k = NULL;
    DWORD disp = 0;
    if (create((HKEY)(ULONG_PTR)0x80000002, (const wchar *)L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes",
               0, NULL, 0, 0x2001F /* KEY_READ | KEY_WRITE: all a program that is not elevated gets here */, NULL, &k, &disp) != 0) return;
    wchar name[64]; BYTE data[160]; DWORD nl = 64, dl = sizeof data, type = 0;
    typedef long (WINAPI *regquery_fn)(HKEY, const wchar *, DWORD *, DWORD *, BYTE *, DWORD *);
    regquery_fn query = (regquery_fn)afn("RegQueryValueExW");
    char pair[80];
    for (int i = 0; query && SYS(NtFont, FONT_SUBST_DEFAULT, i, pair); i++) {     /* Portals' defaults where the key has no value yet */
        wchar from[40], to[40];
        proper_name(pair, from, 40);
        proper_name(pair + 40, to, 40);
        static const char *const nice[][2] = { { "ms shell dlg", "MS Shell Dlg" }, { "ms shell dlg 2", "MS Shell Dlg 2" },
            { "ms sans serif", "MS Sans Serif" }, { "ms gothic", "MS Gothic" }, { "ms ui gothic", "MS UI Gothic" },
            { "ms mincho", "MS Mincho" }, { "simsun", "SimSun" }, { "microsoft yahei", "Microsoft YaHei" } };
        for (int j = 0; j < (int)(sizeof nice / sizeof nice[0]); j++) if (!strcmp(nice[j][0], pair)) a2w(nice[j][1], from, 40);
        dl = sizeof data;
        if (query(k, from, NULL, &type, data, &dl) != 0) set(k, from, 0, 1, (const BYTE *)to, (DWORD)(wlen(to) + 1) * 2);
    }
    static struct { char from[40], to[40]; } list[64];
    int n = 0;
    for (DWORD i = 0; n < 64; i++) {
        nl = 64; dl = sizeof data - 2;
        if (en(k, i, name, &nl, NULL, &type, data, &dl) != 0) break;
        if (type != 1) continue;                                     /* REG_SZ */
        data[dl] = data[dl + 1] = 0;
        name[nl < 63 ? nl : 63] = 0;
        w2a(name, list[n].from, 40);
        w2a((const wchar *)data, list[n].to, 40);
        char *c = strchr(list[n].to, ',');                           /* "Arial,0": the charset part */
        if (c) *c = 0;
        n++;
    }
    close(k);
    SYS(NtFont, FONT_SUBST_SET, list, n);
    /* HKLM\...\Fonts: the faces that are really there ("Liberation Sans (TrueType)" = "LiberationSans-Regular.ttf") */
    if (create((HKEY)(ULONG_PTR)0x80000002, (const wchar *)L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", 0, NULL, 0, 0x2001F /* KEY_READ | KEY_WRITE: all a program that is not elevated gets here */, NULL, &k, &disp) == 0) {
        font_desc fd;
        for (int i = 0; SYS(NtFont, FONT_ENUM, i, &fd); i++) {
            wchar v[96];
            int l = wlen(fd.full);
            wcpy(v, fd.full, 64);
            a2w(" (TrueType)", v + l, 96 - l);
            set(k, v, 0, 1, (const BYTE *)fd.file, (DWORD)(wlen(fd.file) + 1) * 2);
        }
        close(k);
    }
}

/* ==== enumeration ========================================================= */
typedef struct { LOGFONTW lf; wchar full[64], style[32], script[32]; } ENUMLOGFONTEXW_;
typedef struct { TEXTMETRICW tm; DWORD flags; UINT size_em, cell_h, avg_w; DWORD sig[6]; } NEWTEXTMETRICEXW_;
typedef int (WINAPI *FONTENUMPROCW_)(const void *lf, const void *tm, DWORD type, LPARAM lp);

static void fill(const font_desc *fd, ENUMLOGFONTEXW_ *e, NEWTEXTMETRICEXW_ *t)
{
    memset(e, 0, sizeof *e);
    memset(t, 0, sizeof *t);
    int em = 16, cell = fd->asc + fd->desc;
    e->lf.lfHeight = cell > 0 ? cell * em / fd->upem : em;
    e->lf.lfWidth = fd->avg * em / (fd->upem ? fd->upem : 1);
    e->lf.lfWeight = fd->weight; e->lf.lfItalic = (BYTE)fd->italic;
    e->lf.lfCharSet = 0; e->lf.lfOutPrecision = 3; e->lf.lfClipPrecision = 2; e->lf.lfQuality = 1;
    e->lf.lfPitchAndFamily = (BYTE)(fd->fixed ? 0x31 : 0x22);
    wcpy(e->lf.lfFaceName, fd->family, 32);
    wcpy(e->full, fd->full, 64); wcpy(e->style, fd->style, 32);
    a2w(fd->kind == 3 ? "Japanese" : "Western", e->script, 32);
    TEXTMETRICW *tm = &t->tm;
    tm->tmHeight = e->lf.lfHeight; tm->tmAscent = fd->asc * em / fd->upem; tm->tmDescent = tm->tmHeight - tm->tmAscent;
    tm->tmInternalLeading = tm->tmHeight - em; tm->tmAveCharWidth = e->lf.lfWidth; tm->tmMaxCharWidth = fd->maxw * em / fd->upem;
    tm->tmWeight = fd->weight; tm->tmDigitizedAspectX = tm->tmDigitizedAspectY = 96;
    tm->tmFirstChar = 32; tm->tmLastChar = 0xFFFC; tm->tmDefaultChar = 0x25A1; tm->tmBreakChar = 32;
    tm->tmItalic = (BYTE)fd->italic; tm->tmPitchAndFamily = (BYTE)((fd->fixed ? 0 : 1) | 2 | 4 | (fd->fixed ? 0x30 : 0x20));
    t->flags = (fd->italic ? 1 : 0) | (fd->weight >= 600 ? 0x20 : 0) | (!fd->italic && fd->weight < 600 ? 0x40 : 0) | 0x40000;   /* NTM_ITALIC/BOLD/REGULAR, NTM_TT_OPENTYPE */
    t->size_em = (UINT)fd->upem; t->cell_h = (UINT)cell; t->avg_w = (UINT)fd->avg;
    t->sig[0] = 0x00000003; t->sig[4] = 1;                          /* Latin-1, Latin Ext-A; code page 1252 */
}

/* lf: lfFaceName "" = one entry per family, a name = every style of that family */
static int WINAPI EnumFontFamiliesExW(HDC dc, const LOGFONTW *lf, FONTENUMPROCW_ proc, LPARAM lp, DWORD flags)
{
    (void)dc; (void)flags;
    if (!proc) return 0;
    SYS(NtFont, FONT_WAIT, 3000);
    font_desc fd, prev[32];
    int np = 0, r = 1;
    for (int i = 0; SYS(NtFont, FONT_ENUM, i, &fd); i++) {
        int named = lf && lf->lfFaceName[0];
        if (named && wicmp(lf->lfFaceName, fd.family)) continue;
        if (!named) {
            int seen = 0;
            for (int k = 0; k < np; k++) if (!wicmp(prev[k].family, fd.family)) seen = 1;
            if (seen) continue;
            if (np < 32) prev[np++] = fd;
        }
        ENUMLOGFONTEXW_ e; NEWTEXTMETRICEXW_ t;
        fill(&fd, &e, &t);
        r = proc(&e, &t, 4, lp);                                     /* TRUETYPE_FONTTYPE */
        if (!r) break;
    }
    return r;
}
static int WINAPI EnumFontFamiliesW(HDC dc, const wchar *family, FONTENUMPROCW_ proc, LPARAM lp)
{
    LOGFONTW lf;
    memset(&lf, 0, sizeof lf);
    if (family) wcpy(lf.lfFaceName, family, 32);
    return EnumFontFamiliesExW(dc, &lf, proc, lp, 0);
}
static int WINAPI EnumFontsW(HDC dc, const wchar *face, FONTENUMPROCW_ proc, LPARAM lp) { return EnumFontFamiliesW(dc, face, proc, lp); }

/* the A versions: the callback gets ENUMLOGFONTEXA / NEWTEXTMETRICEXA */
typedef struct { FONTENUMPROCW_ proc; LPARAM lp; } enum_a_ctx;
static int WINAPI enum_a_thunk(const void *lfw, const void *tmw, DWORD type, LPARAM lp)
{
    const ENUMLOGFONTEXW_ *e = lfw;
    const NEWTEXTMETRICEXW_ *t = tmw;
    enum_a_ctx *c = (enum_a_ctx *)lp;
    struct { LOGFONTA lf; char full[64], style[32], script[32]; } ea;
    memcpy(&ea.lf, &e->lf, 28);
    w2a(e->lf.lfFaceName, ea.lf.lfFaceName, 32);
    w2a(e->full, ea.full, 64); w2a(e->style, ea.style, 32); w2a(e->script, ea.script, 32);
    u8 ta[100];
    memset(ta, 0, sizeof ta);
    memcpy(ta, &t->tm, 44);
    ta[44] = 32; ta[45] = 255; ta[46] = '?'; ta[47] = ' ';
    ta[48] = t->tm.tmItalic; ta[49] = t->tm.tmUnderlined; ta[50] = t->tm.tmStruckOut; ta[51] = t->tm.tmPitchAndFamily; ta[52] = 0;
    memcpy(ta + 56, &t->flags, 16);
    memcpy(ta + 72, t->sig, 24);
    return c->proc(&ea, ta, type, c->lp);
}
static int WINAPI EnumFontFamiliesExA(HDC dc, const LOGFONTA *lf, FONTENUMPROCW_ proc, LPARAM lp, DWORD flags)
{
    LOGFONTW w;
    memset(&w, 0, sizeof w);
    if (lf) { memcpy(&w, lf, 28); a2w(lf->lfFaceName, w.lfFaceName, 32); }
    enum_a_ctx c = { proc, lp };
    return EnumFontFamiliesExW(dc, &w, enum_a_thunk, (LPARAM)&c, flags);
}
static int WINAPI EnumFontFamiliesA(HDC dc, const char *family, FONTENUMPROCW_ proc, LPARAM lp)
{
    LOGFONTA lf;
    memset(&lf, 0, sizeof lf);
    if (family) { int i = 0; for (; family[i] && i < 31; i++) lf.lfFaceName[i] = family[i]; }
    return EnumFontFamiliesExA(dc, &lf, proc, lp, 0);
}
static int WINAPI EnumFontsA(HDC dc, const char *face, FONTENUMPROCW_ proc, LPARAM lp) { return EnumFontFamiliesA(dc, face, proc, lp); }

/* ==== adding fonts ======================================================== */
typedef DWORD (WINAPI *fullpath_fn)(const wchar *, DWORD, wchar *, wchar **);
static int WINAPI AddFontResourceExW(const wchar *name, DWORD fl, void *res)
{
    (void)fl; (void)res;                                               /* FR_PRIVATE / FR_NOT_ENUM: the faces are shared */
    if (!name) return 0;
    wchar full[260];
    fullpath_fn fp = (fullpath_fn)find_export(find_dll("kernel32.dll"), "GetFullPathNameW");
    if (!fp || !fp(name, 260, full, NULL)) wcpy(full, name, 260);
    int n = (int)SYS(NtFont, FONT_ADD, full);
    if (!n) {                                                          /* a bare name: C:\PORTALS\FONTS\name */
        wchar p[260];
        a2w("C:\\PORTALS\\FONTS\\", p, 260);
        int k = wlen(p);
        wcpy(p + k, name, 260 - k);
        n = (int)SYS(NtFont, FONT_ADD, p);
    }
    return n;
}
static int WINAPI AddFontResourceW(const wchar *name) { return AddFontResourceExW(name, 0, NULL); }
static int WINAPI AddFontResourceExA(const char *name, DWORD fl, void *res) { wchar w[260]; a2w(name, w, 260); return AddFontResourceExW(w, fl, res); }
static int WINAPI AddFontResourceA(const char *name) { return AddFontResourceExA(name, 0, NULL); }
static BOOL WINAPI RemoveFontResourceExW(const wchar *name, DWORD fl, void *res) { (void)fl; (void)res; return name && SYS(NtFont, FONT_REMOVE, name) != 0; }
static BOOL WINAPI RemoveFontResourceW(const wchar *name) { return RemoveFontResourceExW(name, 0, NULL); }
static BOOL WINAPI RemoveFontResourceA(const char *name) { wchar w[260]; a2w(name, w, 260); return RemoveFontResourceExW(w, 0, NULL); }

/* KERNINGPAIR { WORD first, second; int amount; } */
static DWORD WINAPI GetKerningPairsW(HDC dc, DWORD n, void *out)
{
    if (!out) return (DWORD)SYS(NtFont, FONT_KERN, dc, 0, 0);
    if (!n) return 0;
    u32 *tmp = proc_alloc((size_t)n * 12);
    if (!tmp) return 0;
    DWORD got = (DWORD)SYS(NtFont, FONT_KERN, dc, tmp, n);
    struct { u16 a, b; int v; } *kp = out;
    for (DWORD i = 0; i < got; i++) { kp[i].a = (u16)tmp[3 * i]; kp[i].b = (u16)tmp[3 * i + 1]; kp[i].v = (int)tmp[3 * i + 2]; }
    proc_free(tmp);
    return got;
}

/* GLYPHSET with the ranges the font has (one range per run of present code points in the BMP; approximate: asks the widths) */
static DWORD WINAPI GetFontUnicodeRanges(HDC dc, void *gs)
{
    (void)dc;
    /* Basic Latin .. Latin Extended-B and General Punctuation: what every shipped face has */
    static const u16 ranges[][2] = { { 0x20, 0x7E }, { 0xA0, 0x24F }, { 0x2010, 0x205E } };
    DWORD n = 3, size = 16 + n * 4, total = 0;
    for (DWORD i = 0; i < n; i++) total += ranges[i][1] - ranges[i][0] + 1u;
    if (!gs) return size;
    DWORD *g = gs;
    g[0] = size; g[1] = 0; g[2] = total; g[3] = n;
    u16 *r = (u16 *)(g + 4);
    for (DWORD i = 0; i < n; i++) { r[2 * i] = ranges[i][0]; r[2 * i + 1] = (u16)(ranges[i][1] - ranges[i][0] + 1); }
    return size;
}

#define E(n) { #n, (void *)n }
static const export_t gdi32_font_exports[] = {
    E(AddFontResourceA), E(AddFontResourceExA), E(AddFontResourceExW), E(AddFontResourceW), E(EnumFontFamiliesA),
    E(EnumFontFamiliesExA), E(EnumFontFamiliesExW), E(EnumFontFamiliesW), E(EnumFontsA), E(EnumFontsW),
    { "GetKerningPairs", (void *)GetKerningPairsW }, { "GetKerningPairsA", (void *)GetKerningPairsW }, E(GetKerningPairsW),
    E(GetFontUnicodeRanges), E(RemoveFontResourceA), { "RemoveFontResourceExA", (void *)RemoveFontResourceExW },
    E(RemoveFontResourceExW), E(RemoveFontResourceW),
    { NULL, NULL }
};
USER_DLL(gdi32fonts, "gdi32.dll", gdi32_font_exports);
