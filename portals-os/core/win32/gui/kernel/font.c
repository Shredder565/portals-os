/*
 * font.c - TrueType text for the GUI: the font files, face matching, the
 * glyph cache, drawing and measuring (UTF-16 with surrogate pairs), font
 * fallback, and the NR_Font system call (AddFontResourceEx,
 * EnumFontFamiliesEx, font substitutes, kerning pairs).
 *
 * The rasteriser is ../font/ttf.c (our own: glyf outlines, anti-aliased
 * coverage, no hinting). Fonts are the .ttf/.ttc files in
 * C:\PORTALS\FONTS, loaded by the "gui-fonts" kernel thread when the GUI is
 * first wanted (the desktop waits for it), plus AddFontResourceEx.
 *
 * A gfont (gui.h) is a request: face name, height, weight, italic. It is
 * resolved here into an instance (face + pixel size + synthetic bold/
 * italic) and the resolution is cached in the gfont until the font set
 * changes (font_gen). Without any TrueType font every request falls back
 * to the 8x16 bitmap font (gfx.c).
 *
 * Text layout is the simple GDI one: one glyph per code point, integer
 * pixel advances (round(advance * size / unitsPerEm), as GDI's), no
 * kerning in TextOut (GetKerningPairs reports the pairs). Text with
 * right-to-left letters or combining marks goes through textlay.h instead
 * (bidirectional algorithm, itemising, OpenType shaping; the scripts that
 * need reordering - Indic, Khmer, Myanmar - are not shaped).
 * A code point that the chosen face lacks is taken from the fallback
 * faces (UI sans, mono with symbols, CJK); if none has it, the face's
 * .notdef box is drawn.
 *
 * Locking: everything except the file loading runs under w32_lock.
 */
#include "gui.h"

#define TTF_ALLOC(n) kmalloc(n)
#define TTF_FREE(p) kfree(p)
#include "../font/ttf.c"
#define BIDI_ALLOC(n) kmalloc(n)
#define BIDI_FREE(p) kfree(p)
#include "../font/bidi.c"
#include "../font/shape.c"

/* ---- the VFS (fs/vfs.h; declared here so a change in progress there does
 * not keep the GUI from compiling - only these functions are used) ---- */
struct vfs_file; struct vfs_dir;
int  vfs_open(const char *path, int access, int disposition, u32 attr, struct vfs_file **out);
int  vfs_read(struct vfs_file *f, void *buf, u32 len, u32 *done);
int  vfs_close(struct vfs_file *f);
int  vfs_opendir(const char *path, struct vfs_dir **out);
int  vfs_readdir(struct vfs_dir *d, void *info);      /* vfs_info: the UTF-8 name comes first */
void vfs_closedir(struct vfs_dir *d);

#define FONT_DIR "C:\\PORTALS\\FONTS"
#define MAXFACES 32
#define MAXINST 96
#define UI_EM 13                   /* the default UI font: 13 px em (Liberation Sans: 15 px line) */

typedef struct kface {
    ttf_face tt;
    u8   *data; u32 size;
    char  file[96];
    char  family[64];              /* lower case, for matching */
    int   weight, italic, fixed, removed, kind;    /* kind: FK_* fallback role */
    u32   priv;                                    /* AddFontMemResourceEx: only this process sees it; 0 = everybody */
} kface;
enum { FK_OTHER, FK_SANS, FK_MONO, FK_CJK, FK_RTL };             /* FK_RTL: made for Arabic and Hebrew */

struct finst {
    kface *face;
    int   em, synth_bold, synth_italic;
    float scale, embolden, shear;
    int   asc, desc, height, ext_lead, avg_w, max_w, ul_pos, ul_th, st_pos;
    int   weight, italic;
    s16   adv[128];                /* ASCII advances, -1 = not known yet */
};

static kface *faces[MAXFACES];
static int nfaces;
static finst insts[MAXINST];
static int ninst;
u32 font_gen = 1;                  /* bumped when faces come or go: gfonts resolve again */
static kevent_t fonts_ready;
static int fonts_done;
static u8 gamma_dark[256];         /* coverage -> alpha for dark text on light ground (a little bolder) */

/* ---- font substitutes (HKLM\...\FontSubstitutes; user32 syncs the registry) ---- */
typedef struct { char from[40], to[40]; } subst_t;
static subst_t subst[64];
static int nsubst, subst_synced;
static const char *const default_subst[][2] = {
    { "segoe ui", "liberation sans" }, { "segoe ui variable", "liberation sans" }, { "arial", "liberation sans" },
    { "tahoma", "liberation sans" }, { "ms shell dlg", "liberation sans" }, { "ms shell dlg 2", "liberation sans" },
    { "microsoft sans serif", "liberation sans" }, { "ms sans serif", "liberation sans" }, { "helvetica", "liberation sans" },
    { "verdana", "liberation sans" }, { "calibri", "liberation sans" }, { "system", "liberation sans" },
    { "times new roman", "liberation sans" }, { "georgia", "liberation sans" }, { "cambria", "liberation sans" },
    { "courier new", "dejavu sans mono" }, { "courier", "dejavu sans mono" }, { "consolas", "dejavu sans mono" },
    { "lucida console", "dejavu sans mono" }, { "cascadia mono", "dejavu sans mono" }, { "cascadia code", "dejavu sans mono" },
    { "terminal", "dejavu sans mono" }, { "fixedsys", "dejavu sans mono" },
    { "ms gothic", "noto sans cjk jp subset" }, { "ms ui gothic", "noto sans cjk jp subset" }, { "meiryo", "noto sans cjk jp subset" },
    { "yu gothic", "noto sans cjk jp subset" }, { "ms mincho", "noto sans cjk jp subset" }, { "simsun", "noto sans cjk jp subset" },
    { "microsoft yahei", "noto sans cjk jp subset" }, { "malgun gothic", "noto sans cjk jp subset" },
    { "arabic typesetting", "dejavu sans arabichebrew" }, { "traditional arabic", "dejavu sans arabichebrew" }, { "simplified arabic", "dejavu sans arabichebrew" },
    { "sakkal majalla", "dejavu sans arabichebrew" }, { "david", "dejavu sans arabichebrew" }, { "miriam", "dejavu sans arabichebrew" }, { "frankruehl", "dejavu sans arabichebrew" },
};
#define NDEFSUBST ((int)(sizeof default_subst / sizeof default_subst[0]))

static void lower_copy(char *d, const char *s, int n)
{
    int i = 0;
    for (; s[i] && i < n - 1; i++) d[i] = (char)tolower_(s[i]);
    d[i] = 0;
}

static void subst_defaults(void)
{
    if (nsubst) return;
    for (int i = 0; i < NDEFSUBST && i < 64; i++) {
        strncpy(subst[i].from, default_subst[i][0], 39);
        strncpy(subst[i].to, default_subst[i][1], 39);
    }
    nsubst = NDEFSUBST;
}

static const char *subst_of(const char *lc)
{
    subst_defaults();
    for (int i = 0; i < nsubst; i++) if (!strcmp(subst[i].from, lc)) return subst[i].to;
    return NULL;
}

/* ---- loading -------------------------------------------------------------- */
static int ends_with_i(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !stricmp_(s + a - b, suf);
}

static int face_kind(kface *k)
{
    if (k->fixed) return FK_MONO;
    if (ttf_glyph(&k->tt, 0x65E5) && ttf_glyph(&k->tt, 0x3042)) return FK_CJK;
    if (ttf_glyph(&k->tt, 0x628) && ttf_glyph(&k->tt, 0x5D0)) return FK_RTL;
    if (ttf_glyph(&k->tt, 'A')) return FK_SANS;
    return FK_OTHER;
}

/* data: the whole file (kmalloc'd); takes ownership. Returns faces added. Lock held. */
static int add_font_data(u8 *data, u32 size, const char *file)
{
    int n = ttf_face_count(data, size), added = 0;
    for (int i = 0; i < n && nfaces < MAXFACES; i++) {
        kface *k = kzalloc(sizeof *k);
        if (!k) break;
        if (ttf_load(&k->tt, data, size, i) != 0) { kfree(k); continue; }
        k->data = data; k->size = size;
        strncpy(k->file, file, sizeof k->file - 1);
        lower_copy(k->family, k->tt.family, sizeof k->family);
        k->weight = k->tt.weight ? k->tt.weight : 400;
        k->italic = (k->tt.fs_selection & 1) || (k->tt.mac_style & 2);
        k->fixed = k->tt.is_fixed_pitch || k->tt.panose_proportion == 9;
        k->kind = face_kind(k);
        faces[nfaces++] = k;
        added++;
    }
    if (!added) kfree(data);
    else font_gen++;
    return added;
}

static u8 *read_file(const char *path, u32 *size)
{
    struct vfs_file *f;
    if (vfs_open(path, 1, 3, 0, &f) != 0) return NULL;
    u32 cap = 1u << 20, n = 0;
    u8 *buf = kmalloc(cap);
    while (buf) {
        if (n == cap) {
            if (cap >= (32u << 20)) { kfree(buf); buf = NULL; break; }     /* fonts over 32 MB: no */
            u8 *nb = kmalloc(cap * 2);
            if (!nb) { kfree(buf); buf = NULL; break; }
            memcpy(nb, buf, n); kfree(buf); buf = nb; cap *= 2;
        }
        u32 done = 0;
        if (vfs_read(f, buf + n, cap - n, &done) != 0 || !done) break;
        n += done;
    }
    vfs_close(f);
    if (buf && n < 12) { kfree(buf); buf = NULL; }
    if (buf && cap - n > 64 * 1024) {                  /* keep only what the file needs */
        u8 *fit = kmalloc(n);
        if (fit) { memcpy(fit, buf, n); kfree(buf); buf = fit; }
    }
    *size = n;
    return buf;
}

/* AddFontResourceEx and the loader thread: read outside the lock, add inside */
static int load_font_file(const char *path)
{
    u32 size;
    u8 *data = read_file(path, &size);
    if (!data) return 0;
    const char *base = path + strlen(path);
    while (base > path && base[-1] != '\\' && base[-1] != '/') base--;
    W32_LOCK();
    for (int i = 0; i < nfaces; i++)                   /* the same file again: show it again */
        if (!stricmp_(faces[i]->file, base)) {
            int again = faces[i]->removed;
            for (int j = i; j < nfaces; j++) if (!stricmp_(faces[j]->file, base)) faces[j]->removed = 0;
            if (again) font_gen++;
            W32_UNLOCK();
            kfree(data);
            return 1;
        }
    int n = add_font_data(data, size, base);
    W32_UNLOCK();
    return n;
}

void wm_fonts_changed(void);

static void fonts_thread(void *arg)
{
    (void)arg;
    struct vfs_dir *d = NULL;
    for (int tries = 0; tries < 120 && vfs_opendir(FONT_DIR, &d) != 0; tries++) {
        struct vfs_dir *c = NULL;
        d = NULL;
        if (vfs_opendir("C:\\", &c) == 0) { vfs_closedir(c); break; }      /* the disk is there, a folder with fonts is not: no use in waiting */
        sleep_ms(250);
    }
    int files = 0, nf = 0;
    if (d) {
        static char info[4096];                        /* a vfs_info (name first); generous for later fields */
        char names[24][96];
        int nn = 0;
        while (nn < 24 && vfs_readdir(d, info) == 0) {
            info[767] = 0;
            if ((ends_with_i(info, ".ttf") || ends_with_i(info, ".ttc")) && strlen(info) < 80) strcpy(names[nn++], info);
        }
        vfs_closedir(d);
        for (int i = 0; i < nn; i++) {                  /* a stable order: by name */
            for (int j = i + 1; j < nn; j++) if (stricmp_(names[j], names[i]) < 0) { char t[96]; strcpy(t, names[i]); strcpy(names[i], names[j]); strcpy(names[j], t); }
            char path[200];
            fmt_snprintf(path, sizeof path, "%s\\%s", FONT_DIR, names[i]);
            int k = load_font_file(path);
            if (k) { files++; nf += k; }
        }
    }
    u64 total = 0;
    W32_LOCK();
    for (int i = 0; i < nfaces; i++) if (i == 0 || faces[i]->data != faces[i - 1]->data) total += faces[i]->size;
    fonts_done = 1;
    W32_UNLOCK();
    kevent_set(&fonts_ready);
    if (nf) {
        kg_log("[gui] fonts: %d TrueType faces from %d files in %s (%u KB):", nf, files, FONT_DIR, (u32)(total / 1024));
        for (int i = 0; i < nfaces; i++) kg_log(" %s%s", faces[i]->tt.full, i + 1 < nfaces ? "," : "\n");
        W32_LOCK();
        if (g_gui_active) wm_fonts_changed();
        W32_UNLOCK();
    } else kg_log("[gui] fonts: no TrueType fonts in %s; using the bitmap font\n", FONT_DIR);
}

void font_init(void)
{
    kevent_init(&fonts_ready, 1, 0);
    for (int v = 0; v < 256; v++) {                   /* about gamma 0.8: dark text keeps its weight when anti-aliased */
        float x = v / 255.0f, s = __builtin_sqrtf(x);
        float y = 0.55f * x + 0.45f * s;
        gamma_dark[v] = (u8)(y * 255.0f + 0.5f);
    }
}

/* The fonts are read when the GUI is first wanted (the desktop command, a
 * program's first window, or a program that lists the fonts), not at boot: a machine that never shows the
 * desktop does not spend the memory. May be called with w32_lock held. */
static int fonts_started;
void font_start(void)
{
    if (fonts_started) return;
    fonts_started = 1;
    kthread_create("gui-fonts", fonts_thread, NULL);
}

/* the desktop waits for the fonts (at most ms) before it draws anything */
void font_wait_ready(u64 ms)
{
    font_start();
    if (!fonts_done) kevent_wait(&fonts_ready, ms);
}

/* ---- matching --------------------------------------------------------------- */
static int round_i(float v) { return v >= 0 ? (int)(v + 0.5f) : -(int)(-v + 0.5f); }

static kface *best_in_family(const char *fam, int weight, int italic)
{
    kface *best = NULL;
    int bs = 0x7FFFFFFF;
    for (int i = 0; i < nfaces; i++) {
        kface *k = faces[i];
        if (k->removed || (k->priv && k->priv != current_pid()) || strcmp(k->family, fam)) continue;
        int s = (k->weight > weight ? k->weight - weight : weight - k->weight) + (k->italic != italic ? 300 : 0);
        if (weight >= 600 && k->weight < 600) s += 200;
        if (s < bs) { bs = s; best = k; }
    }
    return best;
}

static kface *face_of_kind(int kind, int weight, int italic)
{
    for (int i = 0; i < nfaces; i++)
        if (!faces[i]->removed && !faces[i]->priv && faces[i]->kind == kind) return best_in_family(faces[i]->family, weight, italic);
    return NULL;
}

static kface *pick_face(const gfont *f, int weight)
{
    char req[64];
    w2a(f->face, req, sizeof req);
    lower_copy(req, req, sizeof req);
    kface *k = NULL;
    if (req[0]) {
        k = best_in_family(req, weight, f->italic);
        const char *s = req;
        for (int hop = 0; !k && hop < 4 && (s = subst_of(s)) != NULL; hop++) k = best_in_family(s, weight, f->italic);   /* chains too */
    }
    if (!k && f->fixed) k = face_of_kind(FK_MONO, weight, f->italic);
    if (!k) k = best_in_family(subst_of("segoe ui") ? subst_of("segoe ui") : "", weight, f->italic);
    if (!k) k = face_of_kind(FK_SANS, weight, f->italic);
    if (!k) for (int i = 0; i < nfaces && !k; i++) if (!faces[i]->removed && !faces[i]->priv) k = faces[i];
    return k;
}

static void inst_metrics(finst *in)
{
    ttf_face *t = &in->face->tt;
    float sc = in->scale;
    in->asc = round_i(t->win_ascent * sc);
    in->desc = round_i(t->win_descent * sc);
    if (in->asc + in->desc < in->em) in->asc = in->em - in->desc;
    in->height = in->asc + in->desc;
    in->ext_lead = round_i(t->line_gap * sc);
    if (in->ext_lead < 0) in->ext_lead = 0;
    in->avg_w = round_i(t->x_avg_char_width * sc);
    in->max_w = round_i(t->max_adv * sc) + (in->synth_bold ? 1 : 0);
    in->ul_th = round_i(t->underline_thick * sc);
    if (in->ul_th < 1) in->ul_th = 1;
    in->ul_pos = in->asc - round_i(t->underline_pos * sc);           /* from the top of the cell */
    if (in->ul_pos + in->ul_th > in->height) in->ul_pos = in->height - in->ul_th;
    int xh = t->x_height ? t->x_height : t->upem / 2;
    in->st_pos = in->asc - round_i(xh * sc / 2);
    for (int i = 0; i < 128; i++) in->adv[i] = -1;
}

static finst *instance(kface *k, int em, int sb, int si, int weight, int italic)
{
    for (int i = 0; i < ninst; i++) {
        finst *in = &insts[i];
        if (in->face == k && in->em == em && in->synth_bold == sb && in->synth_italic == si && in->weight == weight && in->italic == italic) return in;
    }
    if (ninst == MAXINST) {                            /* full: start again (every gfont resolves again) */
        ninst = 0;
        font_gen++;
    }
    finst *in = &insts[ninst++];
    memset(in, 0, sizeof *in);
    in->face = k; in->em = em; in->synth_bold = sb; in->synth_italic = si; in->weight = weight; in->italic = italic;
    in->scale = (float)em / (float)k->tt.upem;
    in->embolden = sb ? (em <= 24 ? 1.0f : em / 24.0f) : 0;
    in->shear = si ? 0.2f : 0;
    inst_metrics(in);
    return in;
}

static u32 req_key(const gfont *f)                     /* a copied gfont with changed fields must resolve again */
{
    u32 h = 2166136261u;
    const int v[7] = { f->scale, f->bold, f->italic, f->fixed, f->height, f->weight, 0 };
    for (int i = 0; i < 6; i++) h = (h ^ (u32)v[i]) * 16777619u;
    for (int i = 0; i < 32 && f->face[i]; i++) h = (h ^ f->face[i]) * 16777619u;
    return h;
}

finst *font_resolve(const gfont *f)
{
    if (!nfaces) return NULL;
    gfont *m = (gfont *)f;                             /* the cache lives in the request */
    u32 key = req_key(f);
    if (m->tt && m->gen == font_gen && m->key == key) return m->tt;
    int weight = f->weight ? f->weight : (f->bold ? 700 : 400);
    kface *k = pick_face(f, weight);
    if (!k) return NULL;
    int em;
    if (f->height < 0) em = -f->height;
    else if (f->height > 0) { int cell = k->tt.win_ascent + k->tt.win_descent; em = round_i((float)f->height * k->tt.upem / (cell > 0 ? cell : k->tt.upem)); }
    else em = UI_EM * (f->scale > 0 ? f->scale : 1) + (f->scale > 1 ? f->scale : 0);
    if (em < 3) em = 3;
    if (em > 400) em = 400;
    int sb = weight >= 600 && k->weight < 550, si = f->italic && !k->italic;
    finst *in = instance(k, em, sb, si, weight, f->italic != 0);
    m->tt = in; m->gen = font_gen; m->key = key;
    return in;
}

/* ---- glyphs ------------------------------------------------------------- */
typedef struct gent {
    struct gent *next;
    kface *face;
    u32   gid;
    u16   em; u8 sb, si;
    s16   left, top; u16 w, h;
    u8    cov[];
} gent;
#define GHASH 2048
static gent *gtab_[GHASH];
static u64 gbytes;
#define GCACHE_MAX (6u << 20)

static void gcache_flush(void)
{
    for (int i = 0; i < GHASH; i++) {
        gent *e = gtab_[i];
        while (e) { gent *n = e->next; kfree(e); e = n; }
        gtab_[i] = NULL;
    }
    gbytes = 0;
}

static gent *glyph_bitmap(finst *in, kface *k, u32 gid)
{
    u32 h = ((u32)(uintptr_t)k * 31 + gid * 2654435761u + (u32)in->em * 97 + (u32)in->synth_bold * 7 + (u32)in->synth_italic) % GHASH;
    for (gent *e = gtab_[h]; e; e = e->next)
        if (e->face == k && e->gid == gid && e->em == in->em && e->sb == in->synth_bold && e->si == in->synth_italic) return e;
    float sc = (float)in->em / (float)k->tt.upem;
    ttf_bitmap b;
    if (ttf_render(&k->tt, gid, sc, in->shear, in->embolden, 0, &b) != 0) return NULL;
    if (gbytes > GCACHE_MAX) gcache_flush();
    gent *e = kmalloc(sizeof(gent) + (size_t)b.w * b.h);
    if (!e) { ttf_free_bitmap(&b); return NULL; }
    e->face = k; e->gid = gid; e->em = (u16)in->em; e->sb = (u8)in->synth_bold; e->si = (u8)in->synth_italic;
    e->left = (s16)b.left; e->top = (s16)b.top; e->w = (u16)b.w; e->h = (u16)b.h;
    if (b.w && b.h) memcpy(e->cov, b.cov, (size_t)b.w * b.h);
    ttf_free_bitmap(&b);
    e->next = gtab_[h]; gtab_[h] = e;
    gbytes += sizeof(gent) + (size_t)e->w * e->h;
    return e;
}

/* the face that has cp: the instance's own, then the fallbacks (UI sans, mono/symbols, CJK, the rest) */
static kface *face_for(finst *in, u32 cp, u32 *gid)
{
    kface *k = in->face;
    u32 g = ttf_glyph(&k->tt, cp);
    if (g || cp < 32) { *gid = g; return k; }
    static const int order[] = { FK_SANS, FK_MONO, FK_CJK, FK_OTHER, FK_RTL }, order_rtl[] = { FK_RTL, FK_SANS, FK_MONO, FK_CJK, FK_OTHER };
    const int rtl = (cp >= 0x590 && cp < 0x900) || (cp >= 0xFB1D && cp < 0xFE00) || (cp >= 0xFE70 && cp < 0xFEFF);
    for (int o = 0; o < 5; o++)
        for (int i = 0; i < nfaces; i++) {
            kface *f = faces[i];
            if (f == k || f->removed || (f->priv && f->priv != current_pid()) || f->kind != (rtl ? order_rtl : order)[o]) continue;
            if ((g = ttf_glyph(&f->tt, cp)) != 0) { *gid = g; return f; }
        }
    *gid = 0;
    return k;                                           /* .notdef of the face: a box */
}

static int cp_adv(finst *in, u32 cp)
{
    if (cp < 128 && in->adv[cp] >= 0) return in->adv[cp];
    int a;
    if (cp == '\t') a = 4 * cp_adv(in, ' ');
    else if (cp < 32 || (cp >= 0x200B && cp <= 0x200F) || cp == 0xFEFF) a = 0;    /* controls, zero-width marks */
    else {
        u32 gid;
        kface *k = face_for(in, cp, &gid);
        int adv, lsb;
        ttf_hmetrics(&k->tt, gid, &adv, &lsb);
        float sc = (float)in->em / (float)k->tt.upem;
        a = round_i(adv * sc);
        if (in->synth_bold && a) a += (int)(in->embolden + 0.99f);
    }
    if (cp < 128) in->adv[cp] = (s16)a;
    return a;
}

/* next code point of UTF-16 text; *i advanced */
static u32 next_cp(const wchar *s, int n, int *i)
{
    u32 c = s[(*i)++];
    if (c >= 0xD800 && c < 0xDC00 && *i < n && s[*i] >= 0xDC00 && s[*i] < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (s[(*i)++] - 0xDC00);
    else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
    return c;
}

int font_cp_w(finst *in, u32 cp) { return cp_adv(in, cp); }

/* complex text: bidirectional, shaped */
#include "textlay.h"

int font_text_w(finst *in, const wchar *s, int n)
{
    int w = 0;
    if (w32_text_complex(s, n)) { const layout *l = lay_get(in, s, n, 0); if (l) return l->w; }
    for (int i = 0; i < n; ) w += cp_adv(in, next_cp(s, n, &i));
    return w;
}

/* width of each UTF-16 unit (the low surrogate of a pair gets 0), for caret placement */
void font_unit_widths(finst *in, const wchar *s, int n, int *out)
{
    if (w32_text_complex(s, n)) { const layout *l = lay_get(in, s, n, 0); if (l) { for (int i = 0; i < n; i++) out[i] = l->xr[i] - l->xl[i]; return; } }
    for (int i = 0; i < n; ) {
        int st = i;
        u32 cp = next_cp(s, n, &i);
        out[st] = cp_adv(in, cp);
        for (int k = st + 1; k < i; k++) out[k] = 0;
    }
}

static void blit_glyph(surf_t *s, rect_t clip, int x, int y, const gent *e, u32 c, const u8 *lut)
{
    int x0 = x + e->left, y0 = y - e->top;
    rect_t r = r_and(clip, mkrect(0, 0, s->w, s->h));
    r = r_and(r, mkrect(x0, y0, x0 + e->w, y0 + e->h));
    if (r_empty(&r)) return;
    u32 rb = c & 0xFF00FF, g = c & 0x00FF00;
    for (int yy = r.t; yy < r.b; yy++) {
        const u8 *src = e->cov + (yy - y0) * e->w + (r.l - x0);
        u32 *d = &SPX(s, r.l, yy);
        for (int xx = r.l; xx < r.r; xx++, src++, d++) {
            u32 a = *src;
            if (!a) continue;
            a = lut[a];
            if (a >= 255) { *d = c; continue; }
            a += a >> 7;                                 /* 0..256 */
            u32 dv = *d;
            *d = ((((rb * a) + (dv & 0xFF00FF) * (256 - a)) >> 8) & 0xFF00FF) | ((((g * a) + (dv & 0x00FF00) * (256 - a)) >> 8) & 0x00FF00);
        }
    }
}

static u8 lin_lut[256];
static const u8 *lut_for(u32 c)
{
    if (!lin_lut[255]) for (int v = 0; v < 256; v++) lin_lut[v] = (u8)v;
    int lum = (int)(((c >> 16) & 0xFF) * 3 + ((c >> 8) & 0xFF) * 6 + (c & 0xFF)) / 10;
    return lum < 128 ? gamma_dark : lin_lut;
}

/* flags: TL_RTL right-to-left paragraph. dx: NULL or the advance of each UTF-16 unit (ExtTextOut's lpDx) */
int font_text(surf_t *s, rect_t clip, int x, int y, const wchar *t, int n, finst *in, u32 c, int flags, const int *dx)
{
    const u8 *lut = lut_for(c);
    int base = y + in->asc;
    if ((flags & TL_RTL) || dx || w32_text_complex(t, n)) {
        const layout *l = lay_get(in, t, n, flags & TL_RTL);
        if (l) {
            int pen = x, cl = -1, shift = x, w = 0;
            for (int i = 0; i < l->ng; i++) {                 /* visual order */
                const lglyph *g = &l->g[i];
                if (dx && g->cl != cl) {                       /* a cluster is as wide as its characters' dx */
                    cl = g->cl; pen += w; w = 0;
                    for (int k = cl; k < cl + g->units && k < n; k++) w += dx[k];
                    shift = pen - g->pen;
                }
                const int gx = shift + g->x;
                if (!g->k || gx >= clip.r + in->em || gx + 4 * in->em <= clip.l) continue;
                gent *e = glyph_bitmap(in, g->k, g->gid);
                if (e && e->w) blit_glyph(s, clip, gx, base - g->y, e, c, lut);
            }
            return dx ? pen + w : x + l->w;
        }
    }
    for (int i = 0; i < n; ) {
        u32 cp = next_cp(t, n, &i);
        int a = cp_adv(in, cp);
        if (cp > 32 && x < clip.r && x + a + in->em > clip.l) {
            u32 gid;
            kface *k = face_for(in, cp, &gid);
            gent *e = glyph_bitmap(in, k, gid);
            if (e && e->w) blit_glyph(s, clip, x, base, e, c, lut);
        }
        x += a;
    }
    return x;
}

/* glyphs of the instance's own face (ETO_GLYPH_INDEX, ScriptTextOut): advances and x, y offsets are optional */
int font_glyphs(surf_t *s, rect_t clip, int x, int y, const u16 *g, int n, finst *in, u32 c, const int *adv, const int *off)
{
    const u8 *lut = lut_for(c);
    for (int i = 0; i < n; i++) {
        gent *e = s ? glyph_bitmap(in, in->face, g[i]) : NULL;
        if (e && e->w) blit_glyph(s, clip, x + (off ? off[2 * i] : 0), y + in->asc - (off ? off[2 * i + 1] : 0), e, c, lut);
        x += adv ? adv[i] : glyph_adv(in, in->face, g[i]);
    }
    return x;
}

void font_info(finst *in, int *height, int *asc, int *desc, int *ext, int *avg, int *maxw)
{
    *height = in->height; *asc = in->asc; *desc = in->desc; *ext = in->ext_lead; *avg = in->avg_w; *maxw = in->max_w;
}
void font_lines(finst *in, int *ul, int *ul_th, int *st) { *ul = in->ul_pos; *ul_th = in->ul_th; *st = in->st_pos; }
int  font_em(finst *in) { return in->em; }
int  font_weight(finst *in) { return in->weight; }
int  font_fixed(finst *in) { return in->face->fixed; }
const char *font_family(finst *in) { return in->face->tt.family; }
int  font_has_glyph(finst *in, u32 cp) { u32 g; face_for(in, cp, &g); return g != 0; }

/* ---- NR_Font: the user-mode side of gdi32 --------------------------------- */
enum { FONT_ADD, FONT_REMOVE, FONT_ENUM, FONT_SUBST_STATE, FONT_SUBST_DEFAULT, FONT_SUBST_SET, FONT_KERN, FONT_WAIT, FONT_ADDMEM, FONT_REMOVEMEM, FONT_DATA, FONT_ABC, FONT_GLYPH };
typedef struct { wchar family[32], style[32], full[64], file[64]; int weight, italic, fixed, kind, upem, asc, desc, avg, maxw, glyphs; } font_desc;

/* FONT_GLYPH: GetGlyphOutline. The outline comes as straight lines (TT_PRIM_LINE) in 16.16 pixels, y up */
typedef struct { u8 *p; u32 n, cap; u32 poly, curve; float x, y, sx, sy; int open; } gsink;
static void gput(gsink *s, const void *v, u32 n) { if (s->p && s->n + n <= s->cap) memcpy(s->p + s->n, v, n); s->n += n; }
static s32 fix16(float v) { return (s32)(v * 65536.0f + (v < 0 ? -0.5f : 0.5f)); }
static void gclose(gsink *s) { if (s->open && s->p && s->n <= s->cap) *(u32 *)(s->p + s->poly) = s->n - s->poly; s->open = 0; }
static void gline(void *ctx, float x0, float y0, float x1, float y1)
{
    gsink *s = ctx;
    const float dx = x0 - s->x, dy = y0 - s->y;
    if (!s->open || dx > 0.01f || dx < -0.01f || dy > 0.01f || dy < -0.01f) {              /* a new contour: TTPOLYGONHEADER, then one TTPOLYCURVE per line */
        gclose(s);
        const u32 h[2] = { 0, 24 };
        const s32 p[2] = { fix16(x0), fix16(y0) };
        s->poly = s->n; s->open = 1; s->sx = x0; s->sy = y0;
        gput(s, h, 8); gput(s, p, 8);
    }
    const u16 c[2] = { 1, 1 };
    const s32 q[2] = { fix16(x1), fix16(y1) };
    gput(s, c, 4); gput(s, q, 8);
    s->x = x1; s->y = y1;
}
static u64 glyph_get(const glyph_args *ua)
{
    glyph_args g;
    if (!UOK(ua, sizeof g, 1)) return 0xFFFFFFFF;
    memcpy(&g, ua, sizeof g);
    const u32 fmt = g.fmt & 0x7F;
    if (fmt > 6 || fmt == 3) return 0xFFFFFFFF;             /* GGO_BEZIER is not offered */
    if (g.buf && (!g.size || g.size > 16u << 20 || !UOK(g.buf, g.size, 1))) return 0xFFFFFFFF;
    u8 *tmp = g.buf ? kzalloc(g.size) : NULL;
    if (g.buf && !tmp) return 0xFFFFFFFF;
    u64 r = 0xFFFFFFFF;
    W32_LOCK();
    finst *in = font_resolve(gdi_font_of(gdi_dc_font(g.hdc)));
    if (in) {
        u32 gid = g.ch;
        kface *k = in->face;
        if (!(g.fmt & 0x80)) k = face_for(in, g.ch, &gid);
        const gent *e = glyph_bitmap(in, k, gid);
        const int adv = glyph_adv(in, k, gid);
        if (e) {
            g.x = e->left; g.y = e->top; g.w = e->w ? e->w : 1; g.h = e->h ? e->h : 1; g.dx = adv; g.dy = 0;
            const u32 row = fmt == 1 ? (e->w + 31u) / 32 * 4 : (e->w + 3u) & ~3u;
            if (fmt == 0) r = 0;
            else if (fmt == 2) {
                gsink s = { .p = tmp, .cap = g.size };
                ttf_outline(&k->tt, gid, (float)in->em / (float)k->tt.upem, gline, &s);
                gclose(&s);
                r = tmp && s.n > g.size ? 0xFFFFFFFF : s.n;
            } else {
                r = row * (u32)e->h;
                if (tmp && r > g.size) r = 0xFFFFFFFF;
                else if (tmp) for (int y = 0; y < e->h; y++) for (int x = 0; x < e->w; x++) {
                    const u32 v = e->cov[y * e->w + x], lv = fmt == 4 ? 4 : fmt == 5 ? 16 : 64;
                    if (fmt == 1) { if (v >= 128) tmp[(u32)y * row + (u32)x / 8] |= (u8)(0x80 >> (x & 7)); }
                    else tmp[(u32)y * row + (u32)x] = (u8)((v * lv + 127) / 255);
                }
            }
        }
    }
    W32_UNLOCK();
    if (r != 0xFFFFFFFF) { memcpy((void *)ua, &g, sizeof g); if (tmp && r) memcpy(g.buf, tmp, (size_t)r); }
    kfree(tmp);
    return r;
}

/* a program ended: its private fonts are not shown any more */
void font_process_exit(u32 pid) { for (int i = 0; i < nfaces; i++) if (faces[i]->priv == pid && !faces[i]->removed) { faces[i]->removed = 1; font_gen++; } }

static u64 k_Font(int op, u64 a, u64 b, u64 c, u64 d)
{
    switch (op) {
    case FONT_ADD: case FONT_REMOVE: {                  /* (const wchar *path) -> faces */
        wchar wp[260];
        if (ucopy_w(wp, (const wchar *)a, 260) < 0) return 0;
        char path[400];
        w2a(wp, path, sizeof path);
        if (op == FONT_ADD) return (u64)load_font_file(path);
        const char *base = path + strlen(path);
        while (base > path && base[-1] != '\\' && base[-1] != '/') base--;
        int n = 0;
        W32_LOCK();
        for (int i = 0; i < nfaces; i++) if (!faces[i]->removed && !stricmp_(faces[i]->file, base)) { faces[i]->removed = 1; n++; }
        if (n) font_gen++;
        W32_UNLOCK();
        return (u64)n;
    }
    case FONT_ENUM: {                                   /* (index, font_desc *) -> 1 if it exists */
        font_desc fd;
        memset(&fd, 0, sizeof fd);
        W32_LOCK();
        int i = (int)a, found = 0;
        for (int k = 0; k < nfaces; k++) {
            if (faces[k]->removed || (faces[k]->priv && faces[k]->priv != current_pid())) continue;
            if (i-- == 0) {
                ttf_face *t = &faces[k]->tt;
                a2w(t->family, fd.family, 32); a2w(t->style, fd.style, 32); a2w(t->full, fd.full, 64); a2w(faces[k]->file, fd.file, 64);
                fd.weight = faces[k]->weight; fd.italic = faces[k]->italic; fd.fixed = faces[k]->fixed; fd.kind = faces[k]->kind;
                fd.upem = t->upem; fd.asc = t->win_ascent; fd.desc = t->win_descent; fd.avg = t->x_avg_char_width;
                fd.maxw = t->max_adv; fd.glyphs = t->num_glyphs;
                found = 1;
                break;
            }
        }
        W32_UNLOCK();
        if (!found) return 0;
        return copy_to_user((void *)b, &fd, sizeof fd) == 0;
    }
    case FONT_SUBST_STATE: return (u64)subst_synced;
    case FONT_SUBST_DEFAULT: {                          /* (i, char out[2][40]) -> 1 */
        if ((int)a < 0 || (int)a >= NDEFSUBST) return 0;
        char o[80];
        memset(o, 0, sizeof o);
        strncpy(o, default_subst[a][0], 39); strncpy(o + 40, default_subst[a][1], 39);
        return copy_to_user((void *)b, o, sizeof o) == 0;
    }
    case FONT_SUBST_SET: {                              /* (const char pairs[n][2][40], n): replace the table (registry) */
        int n = (int)b;
        if (n < 0 || n > 64) return 0;
        static subst_t tmp[64];
        if (n && copy_from_user(tmp, (const void *)a, sizeof(subst_t) * (size_t)n) != 0) return 0;
        W32_LOCK();
        subst_defaults();
        for (int i = 0; i < n; i++) {                   /* registry entries override / add to the built-in ones */
            tmp[i].from[39] = tmp[i].to[39] = 0;
            lower_copy(tmp[i].from, tmp[i].from, 40); lower_copy(tmp[i].to, tmp[i].to, 40);
            int j = 0;
            while (j < nsubst && strcmp(subst[j].from, tmp[i].from)) j++;
            if (j == nsubst && nsubst < 64) nsubst++;
            if (j < nsubst) subst[j] = tmp[i];
        }
        subst_synced = 1;
        font_gen++;
        W32_UNLOCK();
        return 1;
    }
    case FONT_KERN: {                                   /* (hdc, u32 out[3 * max] or NULL, max) -> pairs (KERNINGPAIR: first, second, amount) */
        int max = (int)c, n = 0, np = 0;
        u32 *buf = NULL;
        W32_LOCK();
        finst *in = font_resolve(gdi_font_of(gdi_dc_font((HDC)a)));
        if (in) {
            ttf_face *t = &in->face->tt;
            np = ttf_kern_pairs(t);
            buf = np ? kmalloc((size_t)np * 12 + 4) : NULL;
            u16 *g2c = np ? kzalloc(65536 * 2) : NULL;          /* glyph -> a character (BMP) */
            if (buf && g2c) {
                for (u32 cp = 0xFFFF; cp >= 32; cp--) { u32 g = ttf_glyph(t, cp); if (g && g < 65536) g2c[g] = (u16)cp; }
                for (int i = 0; i < np; i++) {
                    unsigned l, r; int v;
                    if (!ttf_kern_pair(t, i, &l, &r, &v) || l >= 65536 || r >= 65536 || !g2c[l] || !g2c[r]) continue;
                    buf[3 * n] = g2c[l]; buf[3 * n + 1] = g2c[r]; buf[3 * n + 2] = (u32)round_i(v * in->scale);
                    n++;
                }
            }
            kfree(g2c);
        }
        W32_UNLOCK();
        if (b && buf && n) { if (n > max) n = max; if (copy_to_user((void *)b, buf, (size_t)n * 12) != 0) n = 0; }
        kfree(buf);
        (void)d;
        return (u64)n;
    }
    case FONT_ADDMEM: {                                 /* (data, size) -> the number of the first face + 1 | faces << 16: AddFontMemResourceEx */
        if (b < 12 || b > 32u << 20 || !UOK(a, b, 0)) return 0;
        u8 *data = kmalloc((size_t)b);
        if (!data) return 0;
        memcpy(data, (const void *)a, (size_t)b);
        W32_LOCK();
        const int first = nfaces, n = add_font_data(data, (u32)b, "");
        for (int i = first; i < nfaces; i++) faces[i]->priv = current_pid();
        W32_UNLOCK();
        return n ? (u64)(first + 1) | (u64)n << 16 : 0;
    }
    case FONT_REMOVEMEM: {                              /* (what FONT_ADDMEM gave) */
        int n = 0;
        W32_LOCK();
        for (int i = (int)(a & 0xFFFF) - 1, e = i + (int)(a >> 16 & 0xFFFF); i >= 0 && i < e && i < nfaces; i++) if (faces[i]->priv == current_pid() && !faces[i]->removed) { faces[i]->removed = 1; n++; }
        if (n) font_gen++;
        W32_UNLOCK();
        return (u64)n;
    }
    case FONT_DATA: {                                   /* (hdc, table tag or 0 = the file, offset | size << 32, buf or NULL) -> bytes, ~0 error: GetFontData */
        u64 r = 0xFFFFFFFF;
        const u32 off = (u32)c, want = (u32)(c >> 32), tag = (u32)b;
        u8 *tmp = d && want && want <= 32u << 20 ? kmalloc(want) : NULL;
        if (d && (!tmp || !UOK(d, want, 1))) { kfree(tmp); return r; }
        W32_LOCK();
        finst *in = gdi_dc_font((HDC)a) ? font_resolve(gdi_font_of(gdi_dc_font((HDC)a))) : NULL;
        if (in) {
            const kface *k = in->face;
            const u8 *p = k->data;
            u32 at = 0, len = 0, dir = 0;
            if (k->size >= 12 && p[0] == 't' && p[1] == 't' && p[2] == 'c') dir = (u32)p[12] << 24 | (u32)p[13] << 16 | (u32)p[14] << 8 | p[15];       /* a collection: the first font's tables */
            if (!tag || tag == 0x66637474) len = k->size;                         /* 'ttcf' */
            else if (dir <= k->size - 12) {
                const u32 nt = (u32)p[dir + 4] << 8 | p[dir + 5];
                for (u32 i = 0; i < nt && dir + 12 + 16 * (i + 1) <= k->size; i++) {
                    const u8 *e = p + dir + 12 + 16 * i;
                    if (memcmp(e, &tag, 4)) continue;
                    at = (u32)e[8] << 24 | (u32)e[9] << 16 | (u32)e[10] << 8 | e[11]; len = (u32)e[12] << 24 | (u32)e[13] << 16 | (u32)e[14] << 8 | e[15];
                    if (at > k->size || len > k->size - at) len = 0;
                }
            }
            if (len && off <= len) {
                const u32 n = d ? (want < len - off ? want : len - off) : len - off;
                if (d) memcpy(tmp, p + at + off, n);
                r = n;
            }
        }
        W32_UNLOCK();
        if (d && r != 0xFFFFFFFF && r) memcpy((void *)d, tmp, (size_t)r);
        kfree(tmp);
        return r;
    }
    case FONT_ABC: {                                    /* (hdc, const u16 *glyphs or characters, count | 1 << 31 glyphs, int out[3 * count]) -> 1 */
        const int n = (int)(c & 0x7FFFFFFF);
        if (n < 1 || n > 4096 || !UOK(b, (size_t)n * 2, 0) || !UOK(d, (size_t)n * 12, 1)) return 0;
        u16 *g = kmalloc((size_t)n * 2 + (size_t)n * 12 + 4);
        if (!g) return 0;
        int *o = (int *)((uintptr_t)(g + n + 1) & ~3ull);
        memcpy(g, (const void *)b, (size_t)n * 2);
        W32_LOCK();
        finst *in = font_resolve(gdi_font_of(gdi_dc_font((HDC)a)));
        for (int i = 0; in && i < n; i++) {
            u32 gid = g[i];
            kface *k = in->face;
            if (!(c >> 31 & 1)) k = face_for(in, g[i], &gid);
            const int adv = glyph_adv(in, k, gid);
            const gent *e = glyph_bitmap(in, k, gid);
            o[3 * i] = e && e->w ? e->left : 0; o[3 * i + 1] = e && e->w ? e->w : adv; o[3 * i + 2] = adv - o[3 * i] - o[3 * i + 1];
        }
        W32_UNLOCK();
        if (in) memcpy((void *)d, o, (size_t)n * 12);
        kfree(g);
        return in != NULL;
    }
    case FONT_GLYPH: return glyph_get((const glyph_args *)a);
    case FONT_WAIT: font_wait_ready(a > 10000 ? 10000 : a); return (u64)fonts_done;      /* somebody asks which fonts there are: also a program without a window (DirectWrite) */
    }
    return 0;
}

/* ---- NR_TextLayout: the EDIT control's carets, usp10, glyph indices ---------- */
static u64 k_TextLayout(int op, const tl_args *ua)
{
    tl_args a;
    if (!UOK(ua, sizeof a, 0)) return 0;
    memcpy(&a, ua, sizeof a);
    const int n = a.n;
    if (n < 0 || n > 8192 || (n && !UOK(a.s, (size_t)n * 2, 0))) return 0;
    if (op == TL_GLYPHOUT) return gdi_glyph_out(&a);
    wchar *t = kmalloc((size_t)n * 2 + 2);
    if (!t) return 0;
    if (n) memcpy(t, a.s, (size_t)n * 2);
    t[n] = 0;
    u64 r = 0;
    size_t bytes = 0;
    void *o = NULL;
    if (op == TL_LEVELS) {                              /* no font needed */
        bytes = (size_t)n * 2; o = kzalloc(bytes + 1);
        if (o) r = (u64)(lay_levels(t, n, a.flags, o, (u8 *)o + n) + 1);
    } else {
        W32_LOCK();
        finst *in = font_resolve(gdi_font_of(gdi_dc_font(a.hdc)));
        if (in && op == TL_CARETS && n) {                /* xl[n], xr[n], level[n] -> width + 1 */
            const layout *l = lay_get(in, t, n, a.flags & TL_RTL);
            bytes = (size_t)n * 12;
            if (l && (o = kmalloc(bytes)) != NULL) {
                int *q = o;
                for (int i = 0; i < n; i++) { q[i] = l->xl[i]; q[n + i] = l->xr[i]; q[2 * n + i] = l->lev[i]; }
                r = (u64)l->w + 1;
            }
        } else if (in && op == TL_GIDX) {                /* u16 glyph of each unit (0xFFFF: none, with flags 1) */
            bytes = (size_t)n * 2;
            if ((o = kmalloc(bytes + 1)) != NULL) { for (int i = 0; i < n; i++) { u32 g = ttf_glyph(&in->face->tt, t[i]); ((u16 *)o)[i] = (u16)(g ? g : (a.flags & 1) ? 0xFFFF : 0); } r = (u64)n + 1; }
        } else if (in && op == TL_GADV) {
            bytes = (size_t)n * 4;
            if ((o = kmalloc(bytes + 1)) != NULL) { for (int i = 0; i < n; i++) ((int *)o)[i] = glyph_adv(in, in->face, t[i]); r = (u64)n + 1; }
        } else if (in && op == TL_SHAPE && n && a.max > 0) {        /* one run, in the DC's face only -> glyphs + 2; 1: the face lacks a character */
            const int max = a.max > 4 * n + 32 ? 4 * n + 32 : a.max;
            tl_glyph *q = kzalloc(sizeof(tl_glyph) * (size_t)max);
            o = q;
            if (q) {
                const int m = lay_shape_run(in, t, n, a.flags, a.script, q, max);
                if (m == -2) r = 1;
                else if (m >= 0) { r = (u64)m + 2; bytes = sizeof(tl_glyph) * (size_t)m; }
            }
        }
        W32_UNLOCK();
    }
    if (r && bytes && (!UOK(a.out, bytes, 1) || !o)) r = 0;
    if (r && bytes) memcpy(a.out, o, bytes);
    kfree(o);
    kfree(t);
    return r;
}

void font_syscalls_register(void)
{
    ksyscall_register(NR_Font, (ksyscall_fn)(void *)k_Font);
    ksyscall_register(NR_TextLayout, (ksyscall_fn)(void *)k_TextLayout);
}
