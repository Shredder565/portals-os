/*
 * cm.c - the configuration manager: the Windows registry in the kernel.
 *
 * One tree of keys and values in kernel memory, rooted at \REGISTRY:
 *
 *   \REGISTRY\MACHINE\SOFTWARE   hive file C:\PORTALS\CONFIG\SOFTWARE
 *   \REGISTRY\MACHINE\SYSTEM     hive file C:\PORTALS\CONFIG\SYSTEM
 *   \REGISTRY\MACHINE\HARDWARE   volatile, rebuilt at every boot
 *   \REGISTRY\USER\.DEFAULT      hive file C:\PORTALS\CONFIG\DEFAULT
 *   \REGISTRY\USER\<SID>         hive file C:\PORTALS\CONFIG\NTUSER (HKEY_CURRENT_USER)
 *   \REGISTRY\ClassesRoot        HKEY_CLASSES_ROOT: a merged view of the
 *                                user's Software\Classes over HKLM\SOFTWARE\Classes
 *
 * Hive files use our own format (simple, robust): a 32-byte header (magic
 * "PRGH", version, body length, CRC-32 of the body, save counter) and the
 * keys depth-first (name, last write time, values, subkeys). Saving writes
 * NAME.NEW completely and flushes it, then renames NAME -> NAME.OLD, NAME.NEW
 * -> NAME and deletes NAME.OLD; loading takes the first of NAME, NAME.NEW,
 * NAME.OLD whose CRC is right - so a power cut at any moment leaves either
 * the old or the new hive. Changes are written by a lazy writer one second
 * after they happen, at once by NtFlushKey / RegFlushKey, and at shutdown.
 * Volatile keys (REG_OPTION_VOLATILE) are never written.
 *
 * Programs reach it through system calls 0x1A00.. (cm_abi.h) wrapped by
 * ntdll's Nt*Key functions and advapi32 (src/user/advapi32.c); key handles
 * are kernel objects in the process handle table. Change notifications
 * (NtNotifyChangeKey / RegNotifyChangeKeyValue) signal an event or wake a
 * waiting thread. The shell has "reg query|add|delete|flush".
 *
 * Locking: one sleeping lock (cm_lock) around the whole tree; file I/O for
 * saving happens outside it, under a second lock that orders the saves.
 * Without file system code (fs/ left out of the build) the registry still
 * works, in memory only.
 */
#include "core.h"
#include "cm_abi.h"
#include "secutil.h"

/* ---- the VFS (core/fs), if linked in --------------------------------------------- */
typedef struct vfs_file vfs_file;
int  vfs_open(const char *path, int access, int disposition, u32 attr, vfs_file **out) __attribute__((weak));
int  vfs_read(vfs_file *f, void *buf, u32 len, u32 *done) __attribute__((weak));
int  vfs_write(vfs_file *f, const void *buf, u32 len, u32 *done) __attribute__((weak));
int  vfs_flush(vfs_file *f) __attribute__((weak));
int  vfs_close(vfs_file *f) __attribute__((weak));
int  vfs_mkdir(const char *path) __attribute__((weak));
int  vfs_delete(const char *path) __attribute__((weak));
int  vfs_rename(const char *from, const char *to, int replace) __attribute__((weak));
u32  vfs_drives(void) __attribute__((weak));
#define V_READ 1
#define V_WRITE 2
#define V_CREATE_ALWAYS 2
#define V_OPEN_EXISTING 3
#define V_ALREADY_EXISTS 183

#define CONFIG_DIR "C:\\PORTALS\\CONFIG"
#define PROFILE_DIR "C:\\Users\\" CM_USER_NAME

/* value types */
#define REG_NONE 0
#define REG_SZ 1
#define REG_EXPAND_SZ 2
#define REG_BINARY 3
#define REG_DWORD 4
#define REG_DWORD_BIG_ENDIAN 5
#define REG_LINK 6
#define REG_MULTI_SZ 7
#define REG_QWORD 11
/* notify filters */
#define NF_NAME 1
#define NF_ATTRIBUTES 2
#define NF_LAST_SET 4
#define NF_SECURITY 8

#define MAX_NAME 255                         /* characters in a key name */
#define MAX_VALUE_NAME 16383
#define MAX_DATA (1u << 20)
#define MAX_PATH_CHARS 2048

/* ---- the tree ----------------------------------------------------------------------- */
typedef struct cm_value { wchar *name; u16 nlen; u32 type, size; u8 *data; } cm_value;
struct cm_hive;
typedef struct cm_key {
    struct cm_key *parent;
    struct cm_key **kids;                    /* sorted by name, case-insensitive */
    u32 nkids, kcap;
    struct cm_hive *hive;                    /* NULL: not in a hive (\REGISTRY, MACHINE, USER, HARDWARE) */
    wchar *name; u16 nlen;
    u16 flags;
    cm_value *vals; u32 nvals, vcap;         /* in the order they were created, like Windows */
    u64 last_write;
    int refs;                                /* open handles */
    u8 *sd; u32 sdlen;                       /* explicit security descriptor (NULL: inherited from the parent) */
} cm_key;
#define CK_VOLATILE 1
#define CK_DELETED  2
#define CK_ZONES    4                        /* the "Time Zones" key: its content is made when somebody first goes there */

typedef struct cm_hive {
    const char *file;                        /* "SYSTEM": C:\PORTALS\CONFIG\SYSTEM */
    cm_key *root;
    char *path;                              /* a user's hive: its full file name (C:\Users\<name>\NTUSER.DAT) */
    int dirty, loaded_from_file, failed;
    u64 changed_ms, seq;
} cm_hive;

static cm_key *software;                                   /* HKLM\SOFTWARE */
static cm_key *reg_root, *machine, *users, *hkcu, *hkcr_user, *hkcr_machine;
#define NHIVES 5
#define MAXHIVES 16                          /* + the hives of the other accounts' profiles (cm_user_profile) */
static cm_hive hives[MAXHIVES] = { { "SYSTEM", 0, 0, 0, 0, 0, 0, 0 }, { "SOFTWARE", 0, 0, 0, 0, 0, 0, 0 },
                            { "DEFAULT", 0, 0, 0, 0, 0, 0, 0 }, { "NTUSER", 0, 0, 0, 0, 0, 0, 0 },
                            { "SAM", 0, 0, 0, 0, 0, 0, 0 } };    /* the account database (src/se.c): SYSTEM only */
static int nhives = NHIVES;
static int cm_ready, cm_files;               /* tree built; hives are backed by files */

/* Sleeping locks: a flag taken with one atomic exchange, and an auto-reset
 * event to sleep on while someone else has it (re-checked every few ms, so
 * a wake-up is never lost). A thread that is being terminated keeps trying
 * (handles of an ending process are closed under the lock). */
typedef struct { volatile u32 taken; kevent_t ev; } slock_t;
static slock_t cm_lk, save_lk;
static void slock(slock_t *l)
{
    while (__atomic_exchange_n(&l->taken, 1, __ATOMIC_ACQUIRE))
        if (kevent_wait(&l->ev, 5) < 0) kthread_yield();
}
static void sunlock(slock_t *l) { __atomic_store_n(&l->taken, 0, __ATOMIC_RELEASE); kevent_set(&l->ev); }
static void cm_lock(void) { slock(&cm_lk); }
static void cm_unlock(void) { sunlock(&cm_lk); }

static wchar upc(wchar c)
{
    if (c >= 'a' && c <= 'z') return (wchar)(c - 32);
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return (wchar)(c - 32);
    return c;
}
static int ncmp(const wchar *a, u16 al, const wchar *b, u16 bl)
{
    for (u16 i = 0; i < al && i < bl; i++) {
        wchar x = upc(a[i]), y = upc(b[i]);
        if (x != y) return x < y ? -1 : 1;
    }
    return al == bl ? 0 : al < bl ? -1 : 1;
}
static wchar *wdupn(const wchar *s, u16 n)
{
    wchar *d = kmalloc((size_t)n * 2 + 2);
    if (!d) return NULL;
    memcpy(d, s, (size_t)n * 2);
    d[n] = 0;
    return d;
}
static u16 a2wn(const char *s, wchar *out, u16 max)          /* ASCII/UTF-8 -> UTF-16, no NUL */
{
    return (u16)utf8_to_utf16(s, strlen(s), out, max);
}

/* binary search: index of name among k's children, or -(insert position) - 1 */
static long kid_find(cm_key *k, const wchar *n, u16 nl)
{
    long lo = 0, hi = (long)k->nkids - 1;
    while (lo <= hi) {
        long mid = (lo + hi) / 2;
        int c = ncmp(k->kids[mid]->name, k->kids[mid]->nlen, n, nl);
        if (!c) return mid;
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return -lo - 1;
}
static cm_key *child(cm_key *k, const wchar *n, u16 nl)
{
    if (!k) return NULL;
    long i = kid_find(k, n, nl);
    return i >= 0 ? k->kids[i] : NULL;
}

static void touch(cm_key *k)
{
    k->last_write = filetime_now();
    if (k->hive && !(k->flags & CK_VOLATILE)) {
        if (!k->hive->dirty) k->hive->changed_ms = tick_ms();
        k->hive->dirty = 1;
    }
}

static cm_key *key_new(cm_key *parent, const wchar *n, u16 nl, int is_volatile)
{
    cm_key *k = kzalloc(sizeof *k);
    if (!k) return NULL;
    k->name = wdupn(n, nl);
    if (!k->name) { kfree(k); return NULL; }
    k->nlen = nl;
    k->flags = is_volatile ? CK_VOLATILE : 0;
    k->last_write = filetime_now();
    if (parent) {
        long i = kid_find(parent, n, nl);
        if (i >= 0) { kfree(k->name); kfree(k); return parent->kids[i]; }
        if (parent->nkids == parent->kcap) {
            u32 nc = parent->kcap ? parent->kcap * 2 : 4;
            cm_key **a = kmalloc(nc * sizeof *a);
            if (!a) { kfree(k->name); kfree(k); return NULL; }
            if (parent->nkids) memcpy(a, parent->kids, parent->nkids * sizeof *a);
            kfree(parent->kids);
            parent->kids = a; parent->kcap = nc;
        }
        long pos = -i - 1;
        memmove(parent->kids + pos + 1, parent->kids + pos, (parent->nkids - (u32)pos) * sizeof *parent->kids);
        parent->kids[pos] = k;
        parent->nkids++;
        k->parent = parent;
        k->hive = parent->hive;
        if (parent->flags & CK_VOLATILE) k->flags |= CK_VOLATILE;
        touch(parent);
    }
    if (!(k->flags & CK_VOLATILE)) touch(k);
    return k;
}

static void key_free(cm_key *k)
{
    for (u32 i = 0; i < k->nvals; i++) { kfree(k->vals[i].name); kfree(k->vals[i].data); }
    kfree(k->vals);
    kfree(k->kids);
    kfree(k->name);
    kfree(k->sd);
    kfree(k);
}

/* take k out of the tree (no subkeys left); freed now or when its last handle closes */
static void key_unlink(cm_key *k)
{
    cm_key *p = k->parent;
    if (p) {
        long i = kid_find(p, k->name, k->nlen);
        if (i >= 0 && p->kids[i] == k) {
            memmove(p->kids + i, p->kids + i + 1, (p->nkids - (u32)i - 1) * sizeof *p->kids);
            p->nkids--;
        }
        touch(p);
        if (!(k->flags & CK_VOLATILE) && p->hive) p->hive->dirty = 1;
    }
    k->parent = NULL;
    k->flags |= CK_DELETED;
    if (!k->refs) key_free(k);
}

static cm_value *val_find(cm_key *k, const wchar *n, u16 nl)
{
    if (!k) return NULL;
    for (u32 i = 0; i < k->nvals; i++) if (!ncmp(k->vals[i].name, k->vals[i].nlen, n, nl)) return &k->vals[i];
    return NULL;
}

static int val_set(cm_key *k, const wchar *n, u16 nl, u32 type, const void *data, u32 size)
{
    cm_value *v = val_find(k, n, nl);
    u8 *d = NULL;
    if (size) { d = kmalloc(size); if (!d) return -1; memcpy(d, data, size); }
    if (!v) {
        if (k->nvals == k->vcap) {
            u32 nc = k->vcap ? k->vcap * 2 : 4;
            cm_value *a = kmalloc(nc * sizeof *a);
            if (!a) { kfree(d); return -1; }
            if (k->nvals) memcpy(a, k->vals, k->nvals * sizeof *a);
            kfree(k->vals);
            k->vals = a; k->vcap = nc;
        }
        v = &k->vals[k->nvals];
        v->name = wdupn(n, nl);
        if (!v->name) { kfree(d); return -1; }
        v->nlen = nl;
        k->nvals++;
    } else kfree(v->data);
    v->type = type; v->size = size; v->data = d;
    touch(k);
    return 0;
}

static int val_del(cm_key *k, const wchar *n, u16 nl)
{
    cm_value *v = val_find(k, n, nl);
    if (!v) return -1;
    kfree(v->name); kfree(v->data);
    u32 i = (u32)(v - k->vals);
    memmove(k->vals + i, k->vals + i + 1, (k->nvals - i - 1) * sizeof *v);
    k->nvals--;
    touch(k);
    return 0;
}

/* ---- change notifications -------------------------------------------------------- */
typedef struct cm_watch {
    struct cm_watch *next;
    cm_key *k;
    void *owner;                             /* the handle object it was registered through */
    u32 filter;
    int subtree, internal, done;
    kevent_t *ev;
} cm_watch;
static cm_watch *watches;

static void watch_fire(cm_watch **pp)
{
    cm_watch *w = *pp;
    *pp = w->next;
    w->done = 1;
    kevent_set(w->ev);
    if (!w->internal) { kobj_unref((kobj *)w->ev); kfree(w); }
}

static void notify(cm_key *k, u32 what)
{
    for (cm_watch **pp = &watches; *pp; ) {
        cm_watch *w = *pp;
        int hit = 0;
        if (w->filter & what) {
            if (w->k == k) hit = 1;
            else if (w->subtree) for (cm_key *a = k->parent; a; a = a->parent) if (a == w->k) { hit = 1; break; }
        }
        if (hit) watch_fire(pp); else pp = &w->next;
    }
}

/* ---- references: a key or the merged HKEY_CLASSES_ROOT view ------------------------ */
typedef struct { cm_key *k, *k2; int merged; } kref;     /* merged: k = user side, k2 = machine side (either may be NULL) */
static cm_key *kr_main(const kref *r) { return r->k ? r->k : r->k2; }
static int kr_deleted(const kref *r) { return (r->k && (r->k->flags & CK_DELETED)) || (r->k2 && (r->k2->flags & CK_DELETED)) || !kr_main(r); }

/* ---- hive files -------------------------------------------------------------------- */
static u32 crc32(const u8 *p, u64 n)
{
    u32 c = ~0u;
    while (n--) { c ^= *p++; for (int i = 0; i < 8; i++) c = (c >> 1) ^ (0xEDB88320u & (u32)-(s32)(c & 1)); }
    return ~c;
}
#define HV_MAGIC 0x48475250u                 /* "PRGH" */
#define HV_HEADER 32

static u64 ser_size(cm_key *k)
{
    u64 n = 2 + 2ull * k->nlen + 8 + 4 + k->sdlen + 4 + 4;
    for (u32 i = 0; i < k->nvals; i++) n += 2 + 2ull * k->vals[i].nlen + 4 + 4 + k->vals[i].size;
    for (u32 i = 0; i < k->nkids; i++) if (!(k->kids[i]->flags & CK_VOLATILE)) n += ser_size(k->kids[i]);
    return n;
}
static u8 *put(u8 *p, const void *s, u64 n) { memcpy(p, s, n); return p + n; }
static u8 *ser_key(u8 *p, cm_key *k)
{
    u32 nk = 0;
    for (u32 i = 0; i < k->nkids; i++) if (!(k->kids[i]->flags & CK_VOLATILE)) nk++;
    p = put(p, &k->nlen, 2); p = put(p, k->name, 2ull * k->nlen);
    p = put(p, &k->last_write, 8); p = put(p, &k->sdlen, 4); if (k->sdlen) p = put(p, k->sd, k->sdlen);
    p = put(p, &k->nvals, 4); p = put(p, &nk, 4);
    for (u32 i = 0; i < k->nvals; i++) {
        cm_value *v = &k->vals[i];
        p = put(p, &v->nlen, 2); p = put(p, v->name, 2ull * v->nlen);
        p = put(p, &v->type, 4); p = put(p, &v->size, 4); p = put(p, v->data, v->size);
    }
    for (u32 i = 0; i < k->nkids; i++) if (!(k->kids[i]->flags & CK_VOLATILE)) p = ser_key(p, k->kids[i]);
    return p;
}

typedef struct { const u8 *p, *end; int bad; u32 ver; } rd_t;
static const void *take(rd_t *r, u64 n)
{
    if (r->bad || (u64)(r->end - r->p) < n) { r->bad = 1; return NULL; }
    const void *x = r->p;
    r->p += n;
    return x;
}
static u32 get32(rd_t *r) { const u8 *x = take(r, 4); u32 v = 0; if (x) memcpy(&v, x, 4); return v; }
static u16 get16(rd_t *r) { const u8 *x = take(r, 2); u16 v = 0; if (x) memcpy(&v, x, 2); return v; }

/* read one key record into k (the hive root: its name is not used) */
static void de_key(rd_t *r, cm_key *k, int depth)
{
    if (depth > 512) { r->bad = 1; return; }
    u16 nl = get16(r);
    if (nl > MAX_NAME) { r->bad = 1; return; }
    take(r, 2ull * nl);
    const u8 *lw = take(r, 8);
    if (r->ver >= 2) {                               /* version 2: the key's own security descriptor */
        u32 sl = get32(r);
        const u8 *sdp = sl <= 4096 ? take(r, sl) : NULL;
        if (sl && (!sdp || r->bad)) { r->bad = 1; return; }
        if (sl && !k->sd && se_sd_len(sdp, sl)) { k->sd = kmalloc(sl); if (k->sd) { memcpy(k->sd, sdp, sl); k->sdlen = sl; } }
    }
    u32 nv = get32(r), nk = get32(r);
    if (r->bad) return;
    for (u32 i = 0; i < nv && !r->bad; i++) {
        u16 vl = get16(r);
        const wchar *vn = take(r, 2ull * vl);
        u32 type = get32(r), size = get32(r);
        const u8 *data = size <= MAX_DATA ? take(r, size) : NULL;
        if (r->bad || !data) { r->bad = 1; return; }
        wchar *vnb = vl ? wdupn(vn, vl) : NULL;         /* the record may be unaligned */
        if (vl && !vnb) { r->bad = 1; return; }
        if (val_set(k, vnb ? vnb : (const wchar *)L"", vl, type, data, size)) r->bad = 1;
        kfree(vnb);
    }
    for (u32 i = 0; i < nk && !r->bad; i++) {
        const u8 *save = r->p;
        u16 cl = get16(r);
        const wchar *cn = take(r, 2ull * cl);
        if (r->bad || !cl || cl > MAX_NAME) { r->bad = 1; return; }
        wchar *cnb = wdupn(cn, cl);
        cm_key *c = cnb ? key_new(k, cnb, cl, 0) : NULL;
        kfree(cnb);
        if (!c) { r->bad = 1; return; }
        r->p = save;
        de_key(r, c, depth + 1);
    }
    if (lw && !r->bad) memcpy(&k->last_write, lw, 8);
}

static void hive_clear(cm_key *k)                /* free everything under a hive root (bad file) */
{
    while (k->nkids) { cm_key *c = k->kids[k->nkids - 1]; hive_clear(c); c->refs = 0; key_unlink(c); }
    while (k->nvals) val_del(k, k->vals[0].name, k->vals[0].nlen);
}

static char *hive_path(const cm_hive *h, const char *suffix)
{
    char *p = kmalloc(200);
    if (p && h->path) fmt_snprintf(p, 200, "%s%s", h->path, suffix);
    else if (p) fmt_snprintf(p, 200, CONFIG_DIR "\\%s%s", h->file, suffix);
    return p;
}

/* read a whole file (< 64 MB) into kernel memory */
static u8 *read_file(const char *path, u64 *size)
{
    vfs_file *f;
    if (!vfs_open || vfs_open(path, V_READ, V_OPEN_EXISTING, 0, &f)) return NULL;
    u64 cap = 65536, n = 0;
    u8 *b = kmalloc(cap);
    while (b) {
        u32 got = 0;
        if (n == cap) {
            if (cap >= (64u << 20)) { kfree(b); b = NULL; break; }
            u8 *nb = kmalloc(cap * 2);
            if (!nb) { kfree(b); b = NULL; break; }
            memcpy(nb, b, n); kfree(b); b = nb; cap *= 2;
        }
        if (vfs_read(f, b + n, (u32)(cap - n), &got) || !got) break;
        n += got;
    }
    vfs_close(f);
    *size = n;
    return b;
}

/* 1 if the file holds a good hive (then it is loaded into root) */
static int hive_load_file(const char *path, cm_key *root, u64 *seq)
{
    u64 n = 0;
    u8 *b = path ? read_file(path, &n) : NULL;
    if (!b) return 0;
    int ok = 0;
    u32 magic, ver, len, crc;
    if (n >= HV_HEADER) {
        memcpy(&magic, b, 4); memcpy(&ver, b + 4, 4); memcpy(&len, b + 8, 4); memcpy(&crc, b + 12, 4);
        if (magic == HV_MAGIC && (ver == 1 || ver == 2) && len <= n - HV_HEADER && crc32(b + HV_HEADER, len) == crc) {
            rd_t r = { b + HV_HEADER, b + HV_HEADER + len, 0, ver };
            de_key(&r, root, 0);
            if (r.bad || r.p != r.end) hive_clear(root);
            else { ok = 1; if (seq) memcpy(seq, b + 16, 8); }
        }
    }
    kfree(b);
    return ok;
}
static int hive_try_load(cm_hive *h, const char *suffix)
{
    char *path = hive_path(h, suffix);
    int ok = hive_load_file(path, h->root, &h->seq);
    kfree(path);
    if (ok && suffix[0]) kprintf("[registry] %s: recovered from %s%s\n", h->file, h->file, suffix);
    return ok;
}

static int write_file(const char *path, const u8 *b, u64 n)
{
    vfs_file *f;
    int e = vfs_open(path, V_READ | V_WRITE, V_CREATE_ALWAYS, 0, &f);
    if (e && e != V_ALREADY_EXISTS) return e;
    for (u64 done = 0; !e && done < n; ) {
        u32 w = 0, want = n - done > 0x100000 ? 0x100000 : (u32)(n - done);
        e = vfs_write(f, b + done, want, &w);
        if (!e && !w) e = 112;
        done += w;
    }
    if (!e) e = vfs_flush(f);
    vfs_close(f);
    return e;
}

/* Write one hive out if it changed (caller does not hold cm_lock). */
static int hive_save(cm_hive *h)
{
    if (!cm_files) return 0;
    slock(&save_lk);
    cm_lock();
    if (!h->dirty) { cm_unlock(); sunlock(&save_lk); return 0; }
    u64 body = ser_size(h->root), seq = ++h->seq;
    u8 *b = kmalloc(HV_HEADER + body);
    if (!b) { cm_unlock(); sunlock(&save_lk); return -1; }
    memset(b, 0, HV_HEADER);
    ser_key(b + HV_HEADER, h->root);
    h->dirty = 0;
    cm_unlock();
    u32 magic = HV_MAGIC, ver = 2, len = (u32)body, crc = crc32(b + HV_HEADER, body);
    memcpy(b, &magic, 4); memcpy(b + 4, &ver, 4); memcpy(b + 8, &len, 4); memcpy(b + 12, &crc, 4); memcpy(b + 16, &seq, 8);
    char *pn = hive_path(h, ".NEW"), *po = hive_path(h, ".OLD"), *pf = hive_path(h, "");
    int e = (pn && po && pf) ? write_file(pn, b, HV_HEADER + body) : 8;
    if (!e) {
        vfs_rename(pf, po, 1);                       /* may not exist yet */
        e = vfs_rename(pn, pf, 1);
        if (!e) vfs_delete(po);
    }
    kfree(b); kfree(pn); kfree(po); kfree(pf);
    if (e) {
        if (!h->failed) kprintf("[registry] %s: cannot write the hive file (error %d); kept in memory\n", h->file, e);
        h->failed = 1;
        cm_lock(); h->dirty = 1; h->changed_ms = tick_ms(); cm_unlock();
    } else h->failed = 0;
    sunlock(&save_lk);
    return e ? -1 : 0;
}

static void save_all(void) { for (int i = 0; i < nhives; i++) hive_save(&hives[i]); }

/* ---- default content ------------------------------------------------------------------ */
static cm_key *dk(cm_key *root, const char *path)                   /* create path\like\this */
{
    wchar w[MAX_NAME];
    cm_key *k = root;
    while (k && *path) {
        const char *e = strchr(path, '\\');
        size_t n = e ? (size_t)(e - path) : strlen(path);
        char comp[MAX_NAME + 1];
        if (n > MAX_NAME) n = MAX_NAME;
        memcpy(comp, path, n); comp[n] = 0;
        u16 wl = a2wn(comp, w, MAX_NAME);
        cm_key *c = child(k, w, wl);
        k = c ? c : key_new(k, w, wl, 0);
        path += n;
        if (*path == '\\') path++;
    }
    return k;
}
/* set a value unless it already has exactly this content */
static void dset(cm_key *k, const char *name, u32 type, const void *data, u32 size)
{
    if (!k) return;
    wchar w[128];
    u16 wl = a2wn(name, w, 128);
    cm_value *v = val_find(k, w, wl);
    if (v && v->type == type && v->size == size && !memcmp(v->data, data, size)) return;
    val_set(k, w, wl, type, data, size);
}
static void dstr(cm_key *k, const char *name, u32 type, const char *s)
{
    wchar *w = kmalloc(2 * strlen(s) + 4);
    if (!w) return;
    u16 n = a2wn(s, w, (u16)(strlen(s) + 1));
    w[n] = 0;
    dset(k, name, type, w, 2u * n + 2);
    kfree(w);
}
static void dsz(cm_key *k, const char *n, const char *s) { dstr(k, n, REG_SZ, s); }
static void dex(cm_key *k, const char *n, const char *s) { dstr(k, n, REG_EXPAND_SZ, s); }
static void ddw(cm_key *k, const char *n, u32 v) { dset(k, n, REG_DWORD, &v, 4); }
static void dsz_new(cm_key *k, const char *n, const char *s)    /* only if missing (the user may change it) */
{
    wchar w[128];
    if (k && !val_find(k, w, a2wn(n, w, 128))) dsz(k, n, s);
}

static const struct { const char *name, *rel; } shell_folders[] = {
    { "Desktop", "Desktop" }, { "Personal", "Documents" }, { "My Pictures", "Pictures" }, { "My Music", "Music" },
    { "My Video", "Videos" }, { "{374DE290-123F-4565-9164-39C4925E467B}", "Downloads" }, { "Favorites", "Favorites" },
    { "AppData", "AppData\\Roaming" }, { "Local AppData", "AppData\\Local" },
    { "Cache", "AppData\\Local\\Microsoft\\Windows\\INetCache" }, { "Cookies", "AppData\\Local\\Microsoft\\Windows\\INetCookies" },
    { "History", "AppData\\Local\\Microsoft\\Windows\\History" },
    { "Recent", "AppData\\Roaming\\Microsoft\\Windows\\Recent" }, { "SendTo", "AppData\\Roaming\\Microsoft\\Windows\\SendTo" },
    { "Start Menu", "AppData\\Roaming\\Microsoft\\Windows\\Start Menu" },
    { "Programs", "AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs" },
    { "Startup", "AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\Startup" },
    { "Templates", "AppData\\Roaming\\Microsoft\\Windows\\Templates" },
};
static const char *const extra_dirs[] = {
    "C:\\Users", PROFILE_DIR, PROFILE_DIR "\\AppData", PROFILE_DIR "\\AppData\\Local", PROFILE_DIR "\\AppData\\Local\\Microsoft",
    PROFILE_DIR "\\AppData\\Local\\Microsoft\\Windows", PROFILE_DIR "\\AppData\\Local\\Temp", PROFILE_DIR "\\AppData\\Roaming",
    PROFILE_DIR "\\AppData\\Roaming\\Microsoft", PROFILE_DIR "\\AppData\\Roaming\\Microsoft\\Windows",
    PROFILE_DIR "\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu", PROFILE_DIR "\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs",
    "C:\\Users\\Public", "C:\\Users\\Public\\Documents", "C:\\Users\\Public\\Desktop", "C:\\ProgramData",
    "C:\\Program Files", "C:\\Program Files\\Common Files", "C:\\Program Files (x86)", "C:\\Program Files (x86)\\Common Files", "C:\\TEMP",
};

static void cpu_brand(char *out)
{
    u32 r[12];
    for (u32 i = 0; i < 3; i++)
        __asm__ volatile("cpuid" : "=a"(r[i * 4]), "=b"(r[i * 4 + 1]), "=c"(r[i * 4 + 2]), "=d"(r[i * 4 + 3]) : "a"(0x80000002 + i), "c"(0));
    memcpy(out, r, 48); out[48] = 0;
    char *s = out;
    while (*s == ' ') s++;
    memmove(out, s, strlen(s) + 1);
}

static void key_sddl(cm_key *k, const char *sddl);
static void user_defaults(cm_key *u, const char *profile, int own_paths);
static void defaults(void)
{
    cm_key *sw = hives[1].root, *sys = hives[0].root, *u = hives[3].root, *d;
    char buf[160];
    /* HKLM\SOFTWARE: Windows NT\CurrentVersion is refreshed at every boot */
    for (int wow = 0; wow < 2; wow++) {                    /* for both kinds of programs */
        d = dk(sw, wow ? "WOW6432Node\\Microsoft\\Windows NT\\CurrentVersion" : "Microsoft\\Windows NT\\CurrentVersion");
        dsz(d, "ProductName", "Portals"); dsz(d, "CurrentBuild", "22631"); dsz(d, "CurrentBuildNumber", "22631");
        dsz(d, "DisplayVersion", "23H2"); dsz(d, "ReleaseId", "2009"); dsz(d, "CurrentVersion", "6.3");
        ddw(d, "CurrentMajorVersionNumber", 10); ddw(d, "CurrentMinorVersionNumber", 0); ddw(d, "UBR", 0);
        dsz(d, "EditionID", "Professional"); dsz(d, "CompositionEditionID", "Professional");
        dsz(d, "InstallationType", "Client"); dsz(d, "CurrentType", "Multiprocessor Free");
        dsz(d, "BuildLab", "22631.portals." PORTALS_VERSION); dsz(d, "BuildLabEx", "22631.1.amd64fre.portals." PORTALS_VERSION);
        dsz(d, "SystemRoot", "C:\\PORTALS"); dsz(d, "PathName", "C:\\PORTALS");
        dsz(d, "SoftwareType", "System"); dsz(d, "PortalsVersion", PORTALS_VERSION);
        dsz_new(d, "RegisteredOwner", CM_USER_NAME); dsz_new(d, "RegisteredOrganization", "");
        dsz_new(d, "ProductId", "00330-80000-00000-AA000");
        if (!val_find(d, (const wchar *)L"InstallDate", 11)) ddw(d, "InstallDate", (u32)((filetime_now() - 116444736000000000ull) / 10000000));
    }
    d = dk(sw, "Microsoft\\Windows NT\\CurrentVersion\\ProfileList\\" CM_USER_SID);
    dex(d, "ProfileImagePath", PROFILE_DIR);
    d = dk(sw, "Microsoft\\Windows NT\\CurrentVersion\\ProfileList");
    dex(d, "ProfilesDirectory", "%SystemDrive%\\Users"); dex(d, "Default", "%SystemDrive%\\Users\\Default");
    dex(d, "Public", "%SystemDrive%\\Users\\Public"); dex(d, "ProgramData", "%SystemDrive%\\ProgramData");
    /* fonts: GDI draws every face with its own font for now; these are the names programs look for */
    static const char *const fonts[][2] = {
        { "Segoe UI (TrueType)", "segoeui.ttf" }, { "Segoe UI Bold (TrueType)", "segoeuib.ttf" },
        { "Arial (TrueType)", "arial.ttf" }, { "Arial Bold (TrueType)", "arialbd.ttf" }, { "Tahoma (TrueType)", "tahoma.ttf" },
        { "Verdana (TrueType)", "verdana.ttf" }, { "Times New Roman (TrueType)", "times.ttf" },
        { "Courier New (TrueType)", "cour.ttf" }, { "Consolas (TrueType)", "consola.ttf" },
        { "Microsoft Sans Serif (TrueType)", "micross.ttf" }, { "MS Sans Serif 8,10,12,14,18,24", "sserife.fon" },
        { "Courier 10,12,15", "coure.fon" }, { "Portals UI (bitmap)", "portals.fon" },
    };
    d = dk(sw, "Microsoft\\Windows NT\\CurrentVersion\\Fonts");
    for (unsigned i = 0; i < sizeof fonts / sizeof fonts[0]; i++) dsz_new(d, fonts[i][0], fonts[i][1]);
    /* user32 in every program completes these two keys (the fonts it finds, the substitutes): users may write them */
    key_sddl(dk(sw, "Microsoft\\Windows NT\\CurrentVersion\\Fonts"), "D:(A;CI;0x2001f;;;BU)");
    key_sddl(dk(sw, "Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes"), "D:(A;CI;0x2001f;;;BU)");
    d = dk(sw, "Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes");
    dsz_new(d, "MS Shell Dlg", "Microsoft Sans Serif"); dsz_new(d, "MS Shell Dlg 2", "Tahoma");
    dsz_new(d, "Helv", "MS Sans Serif"); dsz_new(d, "Helvetica", "Arial"); dsz_new(d, "Times", "Times New Roman");
    for (int wow = 0; wow < 2; wow++) {
        d = dk(sw, wow ? "WOW6432Node\\Microsoft\\Windows\\CurrentVersion" : "Microsoft\\Windows\\CurrentVersion");
        dsz(d, "ProgramFilesDir", wow ? "C:\\Program Files (x86)" : "C:\\Program Files"); dsz(d, "ProgramW6432Dir", "C:\\Program Files");
        dsz(d, "CommonFilesDir", wow ? "C:\\Program Files (x86)\\Common Files" : "C:\\Program Files\\Common Files"); dsz(d, "CommonW6432Dir", "C:\\Program Files\\Common Files");
        dsz(d, "ProgramFilesDir (x86)", "C:\\Program Files (x86)"); dsz(d, "CommonFilesDir (x86)", "C:\\Program Files (x86)\\Common Files");
        dex(d, "ProgramFilesPath", "%ProgramFiles%"); dsz(d, "DevicePath", "C:\\PORTALS\\INF");
        dk(d, "Run"); dk(d, "RunOnce"); dk(d, "Uninstall");
    }
    dk(sw, "Classes\\WOW6432Node"); dk(u, "Software\\Classes\\WOW6432Node");
    dk(sw, "Microsoft\\Windows\\CurrentVersion\\App Paths");
    d = dk(sw, "Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders");
    dsz(d, "Common Documents", "C:\\Users\\Public\\Documents"); dsz(d, "Common Desktop", "C:\\Users\\Public\\Desktop");
    dsz(d, "Common AppData", "C:\\ProgramData");
    dsz(d, "Common Programs", "C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs");
    d = dk(sw, "Microsoft\\Cryptography");
    if (!val_find(d, (const wchar *)L"MachineGuid", 11)) {
        u64 a = rdtsc_() * 0x9E3779B97F4A7C15ull ^ filetime_now(), b = (a ^ (a >> 29)) * 0xBF58476D1CE4E5B9ull;
        fmt_snprintf(buf, sizeof buf, "%08x-%04x-4%03x-%04x-%012llx", (u32)a, (u32)(a >> 32) & 0xFFFF,
                     (u32)(a >> 48) & 0xFFF, ((u32)b & 0x3FFF) | 0x8000, (b >> 16) & 0xFFFFFFFFFFFFull);
        dsz(d, "MachineGuid", buf);
    }
    d = dk(sw, "Classes");
    dk(sw, "Classes\\CLSID"); dk(sw, "Classes\\Interface"); dk(sw, "Classes\\TypeLib"); dk(sw, "Classes\\AppID");
    d = dk(sw, "Classes\\.txt"); dsz_new(d, "", "txtfile"); dsz_new(d, "Content Type", "text/plain");
    d = dk(sw, "Classes\\txtfile"); dsz_new(d, "", "Text Document");
    /* the desktop's file types (core/apps): text files open in Notepad; Settings > Apps changes them per user */
    d = dk(sw, "Classes\\txtfile\\shell\\open\\command"); dsz_new(d, "", "\"C:\\PORTALS\\APPS\\notepad.exe\" \"%1\"");
    static const char *const text_ext[] = { ".log", ".ini", ".cfg", ".md", ".csv", ".bat", ".cmd", ".c", ".h" };
    for (unsigned i = 0; i < sizeof text_ext / sizeof text_ext[0]; i++) { fmt_snprintf(buf, sizeof buf, "Classes\\%s", text_ext[i]); d = dk(sw, buf); dsz_new(d, "", "txtfile"); }
    /* web pages and addresses open in Dimensions (apps/dimensions) */
    static const char *const web_ext[] = { ".html", ".htm", ".svg" };
    for (unsigned i = 0; i < sizeof web_ext / sizeof web_ext[0]; i++) { fmt_snprintf(buf, sizeof buf, "Classes\\%s", web_ext[i]); d = dk(sw, buf); dsz_new(d, "", "htmlfile"); }
    d = dk(sw, "Classes\\htmlfile"); dsz_new(d, "", "Web Page");
    static const char *const web_cls[] = { "htmlfile", "http", "https" };
    for (unsigned i = 0; i < sizeof web_cls / sizeof web_cls[0]; i++) {
        fmt_snprintf(buf, sizeof buf, "Classes\\%s", web_cls[i]); d = dk(sw, buf); if (i) dsz_new(d, "URL Protocol", "");
        fmt_snprintf(buf, sizeof buf, "Classes\\%s\\shell\\open\\command", web_cls[i]); d = dk(sw, buf); dsz_new(d, "", "\"C:\\PORTALS\\APPS\\dimensions.exe\" \"%1\"");
    }
    d = dk(sw, "Classes\\.msi"); dsz_new(d, "", "Msi.Package"); d = dk(sw, "Classes\\Msi.Package"); dsz_new(d, "", "Windows Installer Package");      /* win32/msi */
    d = dk(sw, "Classes\\Msi.Package\\shell\\open\\command"); dsz_new(d, "", "\"C:\\PORTALS\\SYSTEM\\msiexec.exe\" /i \"%1\"");
    d = dk(sw, "Classes\\.exe"); dsz_new(d, "", "exefile");
    d = dk(sw, "Classes\\exefile"); dsz_new(d, "", "Application");
    d = dk(sw, "Portals"); dsz(d, "Version", PORTALS_VERSION); dsz(d, "ConfigDirectory", CONFIG_DIR);
    dk(sw, "Policies");

    /* HKLM\SYSTEM\CurrentControlSet */
    d = dk(sys, "CurrentControlSet\\Control\\ComputerName\\ComputerName"); dsz(d, "ComputerName", "PORTALS");
    d = dk(sys, "CurrentControlSet\\Control\\ComputerName\\ActiveComputerName"); dsz(d, "ComputerName", "PORTALS");
    d = dk(sys, "CurrentControlSet\\Control\\Session Manager\\Environment");
    dex(d, "ComSpec", "%SystemRoot%\\SHELL"); dsz_new(d, "OS", "Portals");
    dex(d, "Path", "C:\\PORTALS\\APPS;%SystemRoot%\\SYSTEM"); dsz(d, "PATHEXT", ".COM;.EXE;.BAT;.CMD");
    dsz(d, "PROCESSOR_ARCHITECTURE", "AMD64"); dex(d, "TEMP", "C:\\TEMP"); dex(d, "TMP", "C:\\TEMP");
    dex(d, "windir", "%SystemRoot%"); dsz(d, "DriverData", "C:\\PORTALS\\DriverData");
    fmt_snprintf(buf, sizeof buf, "%d", n_cpus); dsz(d, "NUMBER_OF_PROCESSORS", buf);
    d = dk(sys, "CurrentControlSet\\Control\\Session Manager"); ddw(d, "SafeDllSearchMode", 1);
    d = dk(sys, "CurrentControlSet\\Control\\TimeZoneInformation");
    if (!val_find(d, (const wchar *)L"Bias", 4)) {
        dsz(d, "TimeZoneKeyName", "UTC"); ddw(d, "Bias", 0); ddw(d, "ActiveTimeBias", 0); ddw(d, "StandardBias", 0);
        ddw(d, "DaylightBias", 0); dsz(d, "StandardName", "Coordinated Universal Time"); dsz(d, "DaylightName", "Coordinated Universal Time");
    }
    if (!val_find(d, (const wchar *)L"RealTimeIsUniversal", 19)) ddw(d, "RealTimeIsUniversal", 1);
    d = dk(sys, "CurrentControlSet\\Services\\W32Time\\Parameters");
    dsz_new(d, "NtpServer", "time.cloudflare.com,0x9"); dsz_new(d, "Type", "NTP");
    d = dk(sys, "CurrentControlSet\\Control\\Nls\\CodePage"); dsz(d, "ACP", "65001"); dsz(d, "OEMCP", "65001"); dsz(d, "MACCP", "10000");
    d = dk(sys, "CurrentControlSet\\Control\\Nls\\Language"); dsz(d, "Default", "0409"); dsz(d, "InstallLanguage", "0409");
    d = dk(sys, "CurrentControlSet\\Control\\ProductOptions"); dsz(d, "ProductType", "WinNT");
    d = dk(sys, "CurrentControlSet\\Control\\Windows"); ddw(d, "CSDVersion", 0);
    d = dk(sys, "CurrentControlSet\\Control\\FileSystem"); ddw(d, "LongPathsEnabled", 0);
    d = dk(sys, "CurrentControlSet\\Control\\Keyboard Layouts\\00000409"); dsz(d, "Layout Text", "US"); dsz(d, "Layout File", "KBDUS.DLL");
    d = dk(sys, "CurrentControlSet\\Control\\Hardware Profiles\\Current");
    dk(sys, "CurrentControlSet\\Services"); dk(sys, "CurrentControlSet\\Enum"); dk(sys, "CurrentControlSet\\Control\\Class");
    d = dk(sys, "Setup"); ddw(d, "SystemSetupInProgress", 0); ddw(d, "OOBEInProgress", 0);

    /* the user (HKEY_CURRENT_USER) */
    user_defaults(u, PROFILE_DIR, 0);
    dk(hives[2].root, "Software\\Microsoft"); dk(hives[2].root, "Control Panel\\International");
}

/* What every user's hive has (HKEY_CURRENT_USER): the shell folders of the profile, the environment, the
 * control panel's defaults. Values the user may have changed are only added when missing; own_paths:
 * the absolute Shell Folders are this profile's (a hive that started as a copy of the default profile). */
static void user_defaults(cm_key *u, const char *profile, int own_paths)
{
    char buf[200];
    cm_key *d = dk(u, "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders");
    cm_key *usf = dk(u, "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders");
    for (unsigned i = 0; i < sizeof shell_folders / sizeof shell_folders[0]; i++) {
        fmt_snprintf(buf, sizeof buf, "%s\\%s", profile, shell_folders[i].rel);
        if (own_paths) dsz(d, shell_folders[i].name, buf); else dsz_new(d, shell_folders[i].name, buf);
        wchar w[64];
        if (!val_find(usf, w, a2wn(shell_folders[i].name, w, 64))) {
            fmt_snprintf(buf, sizeof buf, "%%USERPROFILE%%\\%s", shell_folders[i].rel); dex(usf, shell_folders[i].name, buf);
        }
    }
    dk(u, "Software\\Classes"); dk(u, "Software\\Microsoft\\Windows\\CurrentVersion\\Run"); dk(u, "Software\\Policies");
    d = dk(u, "Environment");
    if (!val_find(d, (const wchar *)L"TEMP", 4)) { dex(d, "TEMP", "%USERPROFILE%\\AppData\\Local\\Temp"); dex(d, "TMP", "%USERPROFILE%\\AppData\\Local\\Temp"); }
    d = dk(u, "Control Panel\\Desktop"); dsz_new(d, "Wallpaper", ""); dsz_new(d, "WheelScrollLines", "3"); dsz_new(d, "MenuShowDelay", "400");
    d = dk(u, "Control Panel\\Mouse"); dsz_new(d, "DoubleClickSpeed", "500");
    d = dk(u, "Control Panel\\International");
    dsz_new(d, "LocaleName", "en-US"); dsz_new(d, "Locale", "00000409"); dsz_new(d, "sShortDate", "M/d/yyyy");
    dsz_new(d, "sLongDate", "dddd, MMMM d, yyyy"); dsz_new(d, "sTimeFormat", "h:mm:ss tt"); dsz_new(d, "sDecimal", ".");
    dsz_new(d, "sThousand", ","); dsz_new(d, "sList", ","); dsz_new(d, "iCountry", "1"); dsz_new(d, "sCurrency", "$");
    dk(u, "Keyboard Layout\\Preload");                    /* filled by win32/nls/kernel/kbd.c at the first sign-in */
    d = dk(u, "Console"); ddw(d, "VirtualTerminalLevel", 1);
}

/* volatile content, made at every boot */
static void volatile_content(void)
{
    char brand[64], buf[96];
    cm_key *hw = child(machine, (const wchar *)L"HARDWARE", 8);
    cpu_brand(brand);
    u32 r[4];
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(1), "c"(0));
    u32 fam = (r[0] >> 8) & 15, model = (r[0] >> 4) & 15, step = r[0] & 15;
    if (fam == 15) fam += (r[0] >> 20) & 0xFF;
    if (fam == 6 || fam >= 15) model |= ((r[0] >> 16) & 15) << 4;
    u32 v[3];
    __asm__ volatile("cpuid" : "=b"(v[0]), "=d"(v[1]), "=c"(v[2]) : "a"(0), "c"(0));
    char vendor[13];
    memcpy(vendor, v, 12); vendor[12] = 0;
    for (int i = 0; i < n_cpus; i++) {
        fmt_snprintf(buf, sizeof buf, "DESCRIPTION\\System\\CentralProcessor\\%d", i);
        cm_key *c = dk(hw, buf);
        dsz(c, "ProcessorNameString", brand); dsz(c, "VendorIdentifier", vendor);
        fmt_snprintf(buf, sizeof buf, "Intel64 Family %u Model %u Stepping %u", fam, model, step);
        dsz(c, "Identifier", buf);
        ddw(c, "~MHz", (u32)(g_tsc_hz / 1000000));
    }
    cm_key *b = dk(hw, "DESCRIPTION\\System\\BIOS");
    dsz(b, "BIOSVendor", boot.fw_vendor); dsz(b, "SystemProductName", "Portals PC"); dsz(b, "SystemManufacturer", "Portals");
    dk(hw, "DEVICEMAP");
    dk(hw, "RESOURCEMAP");
    cm_key *ve = child(hkcu, (const wchar *)L"Volatile Environment", 20);
    if (!ve) ve = key_new(hkcu, (const wchar *)L"Volatile Environment", 20, 1);
    dsz(ve, "USERNAME", CM_USER_NAME); dsz(ve, "USERDOMAIN", "PORTALS"); dsz(ve, "USERPROFILE", PROFILE_DIR);
    dsz(ve, "HOMEDRIVE", "C:"); dsz(ve, "HOMEPATH", "\\Users\\" CM_USER_NAME);
    dsz(ve, "APPDATA", PROFILE_DIR "\\AppData\\Roaming"); dsz(ve, "LOCALAPPDATA", PROFILE_DIR "\\AppData\\Local");
    dsz(ve, "LOGONSERVER", "\\\\PORTALS");
}

/* ---- security ------------------------------------------------------------------------- */
u32 se_check(const void *sd, u32 len, u32 desired, const se_mapping *m, u32 *granted) __attribute__((weak));   /* se.c: the caller's token */
int se_current_user(char *name, u32 nmax, char *sid, u32 smax) __attribute__((weak));
u8 *se_new_object_sd(u32 *len, int everyone) __attribute__((weak));

static void key_set_sd(cm_key *k, const u8 *sd, u32 len)
{
    u8 *n = len ? kmalloc(len) : NULL;
    if (len && !n) return;
    if (len) memcpy(n, sd, len);
    kfree(k->sd);
    k->sd = n; k->sdlen = len;
    if (k->hive && !(k->flags & CK_VOLATILE)) { if (!k->hive->dirty) k->hive->changed_ms = tick_ms(); k->hive->dirty = 1; }
}
static void key_sddl(cm_key *k, const char *sddl)
{
    u8 buf[512];
    u32 len = 0;
    if (!k || se_sddl_to_sd(sddl, NULL, buf, sizeof buf, &len) || len > sizeof buf) return;
    if (k->sd && k->sdlen == len && !memcmp(k->sd, buf, len)) return;
    key_set_sd(k, buf, len);
}
/* The descriptor that applies to k: its ancestors' inheritable entries folded down to it
 * (kmalloc'd, *len). cm_lock held. */
#define KSD_MAX 2048
static u8 *key_sd(cm_key *k, u32 *len)
{
    cm_key *chain[64];
    int n = 0;
    for (cm_key *a = k; a && n < 64; a = a->parent) chain[n++] = a;
    u8 *cur = kmalloc(KSD_MAX), *nxt = kmalloc(KSD_MAX);
    u32 cl = 0;
    if (!cur || !nxt) { kfree(cur); kfree(nxt); *len = 0; return NULL; }
    for (int i = n - 1; i >= 0; i--) {
        cm_key *a = chain[i];
        u32 nl = se_inherit(cl ? cur : NULL, cl, a->sd, a->sdlen, 1, nxt, KSD_MAX);
        if (nl > KSD_MAX) break;
        u8 *t = cur; cur = nxt; nxt = t; cl = nl;
    }
    kfree(nxt);
    *len = cl;
    return cur;
}
/* May the caller have `want` on k? *granted = what the handle gets. cm_lock held. */
static u32 key_access(cm_key *k, u32 want, u32 *granted)
{
    want &= ~0x300u;                                  /* KEY_WOW64_* */
    if (!want) want = SE_MAXIMUM_ALLOWED;
    if (!se_check) { *granted = want & SE_MAXIMUM_ALLOWED ? 0xF003F : se_map_generic(want, &se_map_key); return 0; }
    u32 len;
    u8 *sd = key_sd(k, &len);
    u32 e = se_check(sd, len, want, &se_map_key, granted);
    kfree(sd);
    return e ? CMST_ACCESS_DENIED : 0;
}

/* ---- building the tree at boot ------------------------------------------------------- */
static cm_key *mkv(cm_key *parent, const char *name)               /* a volatile key outside the hives */
{
    wchar w[64];
    return key_new(parent, w, a2wn(name, w, 64), 1);
}

static void cm_build(void)
{
    reg_root = mkv(NULL, "REGISTRY");
    machine = mkv(reg_root, "MACHINE");
    users = mkv(reg_root, "USER");
    mkv(machine, "HARDWARE");
    key_sddl(mkv(machine, "SECURITY"), "O:SYG:SYD:P(A;CI;KA;;;SY)");
    const char *mount[NHIVES][2] = { { "M", "SYSTEM" }, { "M", "SOFTWARE" }, { "U", ".DEFAULT" }, { "U", CM_USER_SID }, { "M", "SAM" } };
    for (int i = 0; i < NHIVES; i++) {
        wchar w[64];
        u16 n = a2wn(mount[i][1], w, 64);
        cm_key *k = key_new(mount[i][0][0] == 'M' ? machine : users, w, n, 0);
        k->flags &= (u16)~CK_VOLATILE;
        k->hive = &hives[i];
        hives[i].root = k;
    }
    hkcu = hives[3].root;
    software = hives[1].root;
    cm_files = vfs_open && vfs_drives && (vfs_drives() & 4);          /* C: is there */
    int loaded = 0;
    if (cm_files) {
        vfs_mkdir(CONFIG_DIR);
        for (int i = 0; i < NHIVES; i++) {
            cm_hive *h = &hives[i];
            h->loaded_from_file = hive_try_load(h, "") || hive_try_load(h, ".NEW") || hive_try_load(h, ".OLD");
            h->dirty = !h->loaded_from_file;
            if (i < 4) loaded += h->loaded_from_file;
        }
    } else for (int i = 0; i < NHIVES; i++) hives[i].dirty = 0;
    /* who may do what (lazy inheritance: a key without a descriptor of its own takes its parent's
     * inheritable entries): HKLM is read-only for users, full for administrators and SYSTEM; SAM is
     * for SYSTEM alone; a user's hive belongs to that user. */
    key_sddl(reg_root, "O:SYG:SYD:P(A;CI;KA;;;SY)(A;CI;KA;;;BA)(A;CI;KR;;;BU)(A;CI;KR;;;AU)");
    key_sddl(hives[4].root, "O:SYG:SYD:P(A;CI;KA;;;SY)");
    key_sddl(hives[3].root, "O:" CM_USER_SID "G:SYD:P(A;CI;KA;;;" CM_USER_SID ")(A;CI;KA;;;SY)(A;CI;KA;;;BA)");
    defaults();
    volatile_content();
    hkcr_user = dk(hkcu, "Software\\Classes");
    hkcr_machine = dk(hives[1].root, "Classes");
    if (cm_files) for (unsigned i = 0; i < sizeof extra_dirs / sizeof extra_dirs[0]; i++) vfs_mkdir(extra_dirs[i]);
    if (cm_files) for (unsigned i = 0; i < sizeof shell_folders / sizeof shell_folders[0]; i++) {
        char p[160];
        fmt_snprintf(p, sizeof p, PROFILE_DIR "\\%s", shell_folders[i].rel);
        vfs_mkdir(p);
    }
    if (!cm_files) for (int i = 0; i < NHIVES; i++) hives[i].dirty = 0;
    kprintf("[registry] %s; user %s (%s)\n", !cm_files ? "no C: drive: in memory only" :
            loaded == 4 ? "hives loaded from " CONFIG_DIR : loaded ? "some hives loaded, missing ones created in " CONFIG_DIR :
            "first start: default hives created in " CONFIG_DIR, CM_USER_NAME, PROFILE_DIR);
    cm_ready = 1;
}

/* ---- paths ------------------------------------------------------------------------------ */
static int comp_next(const wchar **p, const wchar *end, const wchar **c, u16 *cl)
{
    while (*p < end && **p == '\\') (*p)++;
    if (*p >= end) return 0;
    *c = *p;
    while (*p < end && **p != '\\') (*p)++;
    size_t n = (size_t)(*p - *c);
    if (n > MAX_NAME) return -1;
    *cl = (u16)n;
    return 1;
}
static int eqa(const wchar *w, u16 wl, const char *a)
{
    size_t n = strlen(a);
    if (n != wl) return 0;
    for (size_t i = 0; i < n; i++) if (upc(w[i]) != upc((wchar)(u8)a[i])) return 0;
    return 1;
}

/* HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Time Zones: some 140 keys with the rules of each year. They come from
 * the tables of win32/nls (volatile: the hive on the disk does not carry them), and only once a program looks there. */
int  nls_tz_count(void) __attribute__((weak));
void nls_tz_entry(int i, const char **key, const char **label, int *first, int *last) __attribute__((weak));
void nls_tz_rules(int i, int year, u8 tzi[44], wchar std[32], wchar dlt[32]) __attribute__((weak));
static void zones_fill(cm_key *k)
{
    k->flags &= (u16)~CK_ZONES;
    for (int i = 0; nls_tz_count && i < nls_tz_count(); i++) {
        const char *key, *label;
        int first, last;
        u8 t[44];
        wchar w[64], std[32], dlt[32];
        nls_tz_entry(i, &key, &label, &first, &last);
        cm_key *z = key_new(k, w, a2wn(key, w, 64), 1);
        if (!z) return;
        nls_tz_rules(i, 0, t, std, dlt);
        dsz(z, "Display", label);
        u32 n = 0; while (std[n]) n++;
        dset(z, "Std", REG_SZ, std, n * 2 + 2);
        for (n = 0; dlt[n]; n++) { }
        dset(z, "Dlt", REG_SZ, dlt, n * 2 + 2);
        dset(z, "TZI", REG_BINARY, t, 44);
        if (!first) continue;
        cm_key *y = key_new(z, w, a2wn("Dynamic DST", w, 64), 1);
        if (!y) return;
        ddw(y, "FirstEntry", (u32)first); ddw(y, "LastEntry", (u32)last);
        for (int j = first; j <= last; j++) { char nm[8]; fmt_snprintf(nm, sizeof nm, "%d", j); nls_tz_rules(i, j, t, NULL, NULL); dset(y, nm, REG_BINARY, t, 44); }
    }
}

/* ---- what a 32-bit program sees (WOW6432Node) ----
 * HKLM\SOFTWARE\x is HKLM\SOFTWARE\WOW6432Node\x for it (and for KEY_WOW64_32KEY), except for the keys both kinds share;
 * in the Classes keys only the ones about in-process objects differ. Looked at while a path is walked, key by key. */
static int view32;                                         /* for the walk() that is going on (cm_lock held) */
static const wchar wow_node[] = { 'W', 'O', 'W', '6', '4', '3', '2', 'N', 'o', 'd', 'e', 0 };
static const char *const shared_keys[] = {                 /* below SOFTWARE: with everything below them */
    "Classes", "Clients", "Policies", "RegisteredApplications", "Microsoft\\Cryptography\\Services", "Microsoft\\CTF\\SystemShared", "Microsoft\\CTF\\TIP",
    "Microsoft\\EnterpriseCertificates", "Microsoft\\SystemCertificates", "Microsoft\\Windows\\CurrentVersion\\App Paths",
    "Microsoft\\Windows\\CurrentVersion\\Control Panel\\Cursors\\Schemes", "Microsoft\\Windows\\CurrentVersion\\Explorer\\AutoplayHandlers",
    "Microsoft\\Windows\\CurrentVersion\\Explorer\\DriveIcons", "Microsoft\\Windows\\CurrentVersion\\Explorer\\KindMap",
    "Microsoft\\Windows\\CurrentVersion\\Group Policy", "Microsoft\\Windows\\CurrentVersion\\Policies", "Microsoft\\Windows\\CurrentVersion\\PreviewHandlers",
    "Microsoft\\Windows\\CurrentVersion\\Setup", "Microsoft\\Windows\\CurrentVersion\\Telephony\\Locations",
    "Microsoft\\Windows NT\\CurrentVersion\\Console", "Microsoft\\Windows NT\\CurrentVersion\\FontDpi", "Microsoft\\Windows NT\\CurrentVersion\\FontLink",
    "Microsoft\\Windows NT\\CurrentVersion\\FontMapper", "Microsoft\\Windows NT\\CurrentVersion\\Fonts", "Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes",
    "Microsoft\\Windows NT\\CurrentVersion\\Gre_Initialize", "Microsoft\\Windows NT\\CurrentVersion\\Language Pack", "Microsoft\\Windows NT\\CurrentVersion\\NetworkCards",
    "Microsoft\\Windows NT\\CurrentVersion\\Perflib", "Microsoft\\Windows NT\\CurrentVersion\\Ports", "Microsoft\\Windows NT\\CurrentVersion\\Print",
    "Microsoft\\Windows NT\\CurrentVersion\\ProfileList", "Microsoft\\Windows NT\\CurrentVersion\\Time Zones",
};
static int is_classes(const cm_key *k)                     /* HKLM\SOFTWARE\Classes, or \Software\Classes of a user */
{
    if (!k || !eqa(k->name, k->nlen, "Classes") || !k->parent) return 0;
    const cm_key *s = k->parent;
    return s == software || (eqa(s->name, s->nlen, "Software") && s->parent && s->parent->parent && !s->parent->parent->parent->parent);
}
static int in_classes(const wchar *c, u16 cl)              /* below a Classes key: what each kind has its own of */
{
    return eqa(c, cl, "CLSID") || eqa(c, cl, "Interface") || eqa(c, cl, "DirectShow") || eqa(c, cl, "Media Type") || eqa(c, cl, "MediaFoundation");
}
static void view_step(kref *r, const wchar *c, u16 cl)     /* r's child c comes next: go to the other place first, where there is one */
{
    if (!view32) return;
    if (r->merged) {
        const int mine = r->k ? is_classes(r->k) : is_classes(r->k2);
        if (!mine || !in_classes(c, cl)) return;
        if (r->k) r->k = child(r->k, wow_node, 11);
        if (r->k2) r->k2 = child(r->k2, wow_node, 11);
        return;
    }
    cm_key *n;
    if (r->k == software) {
        for (int i = 0; i < 4; i++) if (eqa(c, cl, shared_keys[i])) return;
        if (!eqa(c, cl, "WOW6432Node") && (n = child(software, wow_node, 11))) r->k = n;
        if (r->k == software) return;
    } else if (is_classes(r->k)) {
        if (in_classes(c, cl) && ((n = child(r->k, wow_node, 11)) || (n = key_new(r->k, wow_node, 11, 0)))) r->k = n;
        return;
    }
    /* below WOW6432Node: is this one of the shared keys? */
    const cm_key *up[8];
    int d = 0;
    for (const cm_key *k = r->k; k && d < 8; k = k->parent) {
        if (k->parent == software) {
            if (!eqa(k->name, k->nlen, "WOW6432Node")) return;
            char p[160];
            size_t at = 0;
            for (int i = d; i-- > 0; ) { if (up[i]->nlen + at + 2 > sizeof p) return; for (u16 j = 0; j < up[i]->nlen; j++) p[at++] = (char)up[i]->name[j]; p[at++] = '\\'; }
            if (cl + at + 1 > sizeof p) return;
            for (u16 j = 0; j < cl; j++) p[at + j] = (char)c[j];
            p[at + cl] = 0;
            for (size_t i = 0; i < sizeof shared_keys / sizeof shared_keys[0]; i++) if (!stricmp_(p, shared_keys[i])) {
                cm_key *plain = software;
                for (int j = d; j-- > 0 && plain; ) plain = child(plain, up[j]->name, up[j]->nlen);
                if (plain) r->k = plain;
                return;
            }
            return;
        }
        up[d++] = k;
    }
}

/* Walk path below r (create: make missing keys). Returns a status; *created = 1 if the
 * last key was made now. Caller holds cm_lock. */
static u32 walk(kref *r, const wchar *path, u32 len, int create, int is_volatile, int *created)
{
    const wchar *p = path, *end = path + len, *c;
    u16 cl;
    int st;
    *created = 0;
    if (kr_deleted(r)) return CMST_KEY_DELETED;
    while ((st = comp_next(&p, end, &c, &cl)) > 0) {
        *created = 0;
        view_step(r, c, cl);
        if (!r->merged) {
            cm_key *n = child(r->k, c, cl);
            if (!n) {
                if (!create) return CMST_NAME_NOT_FOUND;
                if ((r->k->flags & CK_VOLATILE) && !is_volatile) return CMST_CHILD_MUST_BE_VOLATILE;
                if (create == 2 && key_access(r->k, 4, &(u32){ 0 })) return CMST_ACCESS_DENIED;   /* KEY_CREATE_SUB_KEY */
                n = key_new(r->k, c, cl, is_volatile);
                if (!n) return CMST_NO_MEMORY;
                *created = 1;
                notify(r->k, NF_NAME);
            }
            r->k = n;
            if (n->flags & CK_ZONES) zones_fill(n);
        } else {
            cm_key *u = child(r->k, c, cl), *m = child(r->k2, c, cl);
            if (!u && !m) {
                if (!create) return CMST_NAME_NOT_FOUND;
                cm_key *parent = r->k2 ? r->k2 : r->k;   /* new classes go to HKLM\Software\Classes */
                if (create == 2 && key_access(parent, 4, &(u32){ 0 })) {
                    /* ... or, for someone who may not write there, to the user's own Software\Classes */
                    if (r->k && parent != r->k && !key_access(r->k, 4, &(u32){ 0 })) parent = r->k;
                    else return CMST_ACCESS_DENIED;
                }
                cm_key *n = key_new(parent, c, cl, is_volatile);
                if (!n) return CMST_NO_MEMORY;
                *created = 1;
                notify(parent, NF_NAME);
                if (parent == r->k2) m = n; else u = n;
            }
            r->k = u; r->k2 = m;
        }
    }
    return st < 0 ? CMST_NAME_INVALID : CMST_SUCCESS;
}

/* an absolute NT name: \Registry\... */
static u32 walk_abs(kref *r, const wchar *path, u32 len, int create, int vol, int *created)
{
    const wchar *p = path, *end = path + len, *c;
    u16 cl;
    if (comp_next(&p, end, &c, &cl) <= 0 || !eqa(c, cl, "Registry") || len == 0 || path[0] != '\\') return CMST_NAME_INVALID;
    const wchar *save = p;
    r->k = reg_root; r->k2 = NULL; r->merged = 0;
    if (comp_next(&p, end, &c, &cl) > 0 && eqa(c, cl, "ClassesRoot")) {
        r->k = hkcr_user; r->k2 = hkcr_machine; r->merged = 1;
        char un[64], us[96];                              /* the caller's own Software\Classes, when it has a hive */
        if (se_current_user && !se_current_user(un, sizeof un, us, sizeof us) && strcmp(us, CM_USER_SID)) {
            wchar w[96];
            cm_key *uk = child(users, w, a2wn(us, w, 95));
            cm_key *sw = uk ? child(uk, (const wchar *)L"Software", 8) : NULL, *cls = sw ? child(sw, (const wchar *)L"Classes", 7) : NULL;
            if (cls) r->k = cls;
        }
    } else p = save;
    return walk(r, p, (u32)(end - p), create, vol, created);
}

/* ---- handles ----------------------------------------------------------------------------- */
typedef struct cm_handle { kobj_ext x; kref r; u32 access; } cm_handle;

static void kr_ref(kref *r) { if (r->k) r->k->refs++; if (r->k2) r->k2->refs++; }
static void kr_unref(kref *r)
{
    cm_key *ks[2] = { r->k, r->k2 };
    for (int i = 0; i < 2; i++) {
        cm_key *k = ks[i];
        if (!k) continue;
        if (--k->refs == 0 && (k->flags & CK_DELETED)) key_free(k);
    }
}

static void handle_destroy(kobj_ext *o)
{
    cm_handle *h = (cm_handle *)o;
    cm_lock();
    for (cm_watch **pp = &watches; *pp; ) if ((*pp)->owner == h) watch_fire(pp); else pp = &(*pp)->next;
    kr_unref(&h->r);
    cm_unlock();
    kfree(h);
}

/* the key behind a handle: with cm_lock held, NULL if it is not a key handle */
static cm_handle *get_handle(u64 uh, kobj **ref)
{
    kobj *o = handle_get(current_process(), uh, OBJ_EXT);
    *ref = o;
    if (!o) return NULL;
    if (((kobj_ext *)o)->destroy != handle_destroy) { kobj_unref(o); *ref = NULL; return NULL; }
    return (cm_handle *)o;
}

static u64 new_handle(const kref *r, u32 access)
{
    cm_handle *h = kzalloc(sizeof *h);
    if (!h) return 0;
    obj_init(&h->x.h, OBJ_EXT);
    h->x.h.signaled = 1;
    h->x.destroy = handle_destroy;
    h->r = *r;
    h->access = access;
    kr_ref(&h->r);
    u64 hv = handle_add(current_process(), &h->x.h);
    if (!hv) { kr_unref(&h->r); kfree(h); return 0; }   /* table full (we hold cm_lock: no destroy here) */
    kobj_unref(&h->x.h);                     /* the handle holds it now */
    return hv;
}

/* user strings */
typedef struct { u16 Length, MaximumLength; u32 pad; u64 Buffer; } USTR_;
typedef struct { u32 Length, pad; u64 RootDirectory; u64 ObjectName; u32 Attributes, pad2; u64 sd, qos; } OA_;

/* The two structures of the native API that come to the kernel as the program made them; those of a 32-bit program have 32-bit pointers. */
static int read_ustr(u64 at, USTR_ *s)
{
    if (!current_process()->wow) return copy_from_user(s, (void *)at, sizeof *s);
    struct { u16 Length, MaximumLength; u32 Buffer; } n;
    if (copy_from_user(&n, (void *)at, sizeof n)) return -1;
    *s = (USTR_){ n.Length, n.MaximumLength, 0, WOW_BASE + n.Buffer };
    return 0;
}
static int read_oa(u64 at, OA_ *a)
{
    if (!current_process()->wow) return copy_from_user(a, (void *)at, sizeof *a);
    u32 n[6];
    if (copy_from_user(n, (void *)at, sizeof n)) return -1;
    *a = (OA_){ n[0], 0, n[1], n[2] ? WOW_BASE + n[2] : 0, n[3], 0, n[4] ? WOW_BASE + n[4] : 0, n[5] ? WOW_BASE + n[5] : 0 };
    return 0;
}

/* copy a UNICODE_STRING from user memory (*out kmalloc'd, may be NULL when empty) */
static u32 get_ustr(u64 uptr, wchar **out, u32 *len, u32 maxchars)
{
    *out = NULL; *len = 0;
    if (!uptr) return CMST_SUCCESS;
    USTR_ s;
    if (read_ustr(uptr, &s)) return CMST_ACCESS_VIOLATION;
    if ((s.Length & 1) || s.Length / 2 > maxchars) return CMST_INVALID_PARAMETER;
    if (!s.Length) return CMST_SUCCESS;
    wchar *b = kmalloc(s.Length + 2u);
    if (!b) return CMST_NO_MEMORY;
    if (copy_from_user(b, (void *)s.Buffer, s.Length)) { kfree(b); return CMST_ACCESS_VIOLATION; }
    *out = b; *len = s.Length / 2u;
    return CMST_SUCCESS;
}

/* fill a kernel buffer, copy what fits to the user */
static u32 give(const void *kb, u32 need, u32 minimal, u64 ubuf, u32 len, u64 uret)
{
    if (uret && copy_to_user((void *)uret, &need, 4)) return CMST_ACCESS_VIOLATION;
    if (len < minimal) return CMST_BUFFER_TOO_SMALL;
    u32 n = need < len ? need : len;
    if (n && copy_to_user((void *)ubuf, kb, n)) return CMST_ACCESS_VIOLATION;
    return n < need ? CMST_BUFFER_OVERFLOW : CMST_SUCCESS;
}

/* ---- system calls ------------------------------------------------------------------------- */
#define LOCK_OR_FAIL() cm_lock()

static u64 sys_open(u64 uh, u64 access, u64 uoa, u64 options, u64 udisp, u64 create)
{
    OA_ oa;
    if (!cm_ready) return CMST_NAME_NOT_FOUND;
    if (!uh || read_oa(uoa, &oa)) return CMST_ACCESS_VIOLATION;
    wchar *path; u32 len;
    u32 st = get_ustr(oa.ObjectName, &path, &len, MAX_PATH_CHARS);
    if (st) return st;
    kobj *ref = NULL;
    kref r = { 0, 0, 0 };
    int created = 0;
    LOCK_OR_FAIL();
    view32 = (access & 0x300) == 0x200 || (!(access & 0x300) && current_process()->wow);        /* KEY_WOW64_32KEY, KEY_WOW64_64KEY */
    if (oa.RootDirectory) {
        cm_handle *h = get_handle(oa.RootDirectory, &ref);
        if (!h) st = CMST_INVALID_HANDLE;
        else { r = h->r; st = walk(&r, path ? path : (const wchar *)L"", len, create ? 2 : 0, options & 1, &created); }
    } else st = path ? walk_abs(&r, path, len, create ? 2 : 0, options & 1, &created) : CMST_NAME_INVALID;
    view32 = 0;
    u64 hv = 0;
    u32 granted = 0;
    if (!st && kr_deleted(&r)) st = CMST_KEY_DELETED;
    if (!st && created) {                             /* the creator gets what it asked for */
        granted = se_map_generic((u32)access & ~0x300u, &se_map_key);
        if (!granted || (granted & SE_MAXIMUM_ALLOWED)) granted = 0xF003F;
        thread_t *th = current_thread();              /* lpSecurityAttributes of RegCreateKeyEx (se.c SE_SYS_CREATE_SD) */
        if (th && th->create_sd && se_new_object_sd && kr_main(&r)) {
            u32 sl = 0;
            u8 *nsd = se_new_object_sd(&sl, 0);
            if (nsd) { key_set_sd(kr_main(&r), nsd, sl); kfree(nsd); }
        }
    } else if (!st) st = key_access(kr_main(&r), (u32)access, &granted);
    if (!st) { hv = new_handle(&r, granted); if (!hv) st = CMST_NO_MEMORY; }
    cm_unlock();
    if (ref) kobj_unref(ref);
    kfree(path);
    if (st) return st;
    u32 disp = created ? 1 : 2;                       /* REG_CREATED_NEW_KEY / REG_OPENED_EXISTING_KEY */
    if (copy_to_user((void *)uh, &hv, 8)) { handle_close(current_process(), hv); return CMST_ACCESS_VIOLATION; }
    if (udisp) copy_to_user((void *)udisp, &disp, 4);
    return CMST_SUCCESS;
}

/* KEY_VALUE_*_INFORMATION for v into a kmalloc'd buffer */
static u8 *value_info(const cm_value *v, u32 cls, u32 *need, u32 *minimal, u32 *st)
{
    u32 nb = 2u * v->nlen, hdr, total, doff = 0;
    *st = CMST_SUCCESS;
    switch (cls) {
    case 0: hdr = 12; total = hdr + nb; break;                                  /* Basic */
    case 1: case 3: hdr = 20; doff = (hdr + nb + 7) & ~7u; total = doff + v->size; break;   /* Full (Align64) */
    case 2: hdr = 12; total = hdr + v->size; break;                             /* Partial */
    case 4: hdr = 8; total = hdr + v->size; break;                              /* PartialAlign64 */
    default: *st = CMST_INVALID_INFO_CLASS; return NULL;
    }
    u8 *b = kzalloc(total ? total : 1);
    if (!b) { *st = CMST_NO_MEMORY; return NULL; }
    u32 *w = (u32 *)b;
    switch (cls) {
    case 0: w[1] = v->type; w[2] = nb; memcpy(b + 12, v->name, nb); break;
    case 1: case 3: w[1] = v->type; w[2] = doff; w[3] = v->size; w[4] = nb; memcpy(b + 20, v->name, nb); memcpy(b + doff, v->data, v->size); break;
    case 2: w[1] = v->type; w[2] = v->size; memcpy(b + 12, v->data, v->size); break;
    case 4: w[0] = v->type; w[1] = v->size; memcpy(b + 8, v->data, v->size); break;
    }
    *need = total; *minimal = hdr;
    return b;
}

static u64 sys_query_value(u64 uh, u64 uname, u64 cls, u64 ubuf, u64 len, u64 uret)
{
    wchar *n; u32 nl;
    u32 st = get_ustr(uname, &n, &nl, MAX_VALUE_NAME);
    if (st) return st;
    kobj *ref;
    LOCK_OR_FAIL();
    cm_handle *h = get_handle(uh, &ref);
    u8 *b = NULL; u32 need = 0, minimal = 0;
    if (!h) st = CMST_INVALID_HANDLE;
    else if (kr_deleted(&h->r)) st = CMST_KEY_DELETED;
    else if (!(h->access & 1)) st = CMST_ACCESS_DENIED;        /* KEY_QUERY_VALUE */
    else {
        const wchar *nn = n ? n : (const wchar *)L"";
        cm_value *v = val_find(h->r.k, nn, (u16)nl);
        if (!v && h->r.merged) v = val_find(h->r.k2, nn, (u16)nl);
        if (!v) st = CMST_NAME_NOT_FOUND;
        else b = value_info(v, (u32)cls, &need, &minimal, &st);
    }
    cm_unlock();
    if (ref) kobj_unref(ref);
    kfree(n);
    if (!st) st = give(b, need, minimal, ubuf, (u32)len, uret);
    kfree(b);
    return st;
}

static u64 sys_set_value(u64 uh, u64 uname, u64 type, u64 udata, u64 size, u64 a6)
{
    (void)a6;
    wchar *n; u32 nl;
    if (size > MAX_DATA) return CMST_INVALID_PARAMETER;
    u32 st = get_ustr(uname, &n, &nl, MAX_VALUE_NAME);
    if (st) return st;
    u8 *d = size ? kmalloc(size) : NULL;
    if (size && !d) { kfree(n); return CMST_NO_MEMORY; }
    if (size && copy_from_user(d, (void *)udata, size)) { kfree(n); kfree(d); return CMST_ACCESS_VIOLATION; }
    kobj *ref;
    cm_lock();
    cm_handle *h = get_handle(uh, &ref);
    if (!h) st = CMST_INVALID_HANDLE;
    else if (kr_deleted(&h->r)) st = CMST_KEY_DELETED;
    else if (!(h->access & 2)) st = CMST_ACCESS_DENIED;        /* KEY_SET_VALUE */
    else {
        cm_key *k = h->r.k ? h->r.k : h->r.k2;
        if (val_set(k, n ? n : (const wchar *)L"", (u16)nl, (u32)type, d, (u32)size)) st = CMST_NO_MEMORY;
        else notify(k, NF_LAST_SET);
    }
    cm_unlock();
    if (ref) kobj_unref(ref);
    kfree(n); kfree(d);
    return st;
}

static u64 sys_delete_value(u64 uh, u64 uname, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    wchar *n; u32 nl;
    u32 st = get_ustr(uname, &n, &nl, MAX_VALUE_NAME);
    if (st) return st;
    kobj *ref;
    LOCK_OR_FAIL();
    cm_handle *h = get_handle(uh, &ref);
    const wchar *nn = n ? n : (const wchar *)L"";
    if (!h) st = CMST_INVALID_HANDLE;
    else if (kr_deleted(&h->r)) st = CMST_KEY_DELETED;
    else if (!(h->access & 2)) st = CMST_ACCESS_DENIED;
    else if (h->r.k && !val_del(h->r.k, nn, (u16)nl)) notify(h->r.k, NF_LAST_SET);
    else if (h->r.merged && h->r.k2 && !val_del(h->r.k2, nn, (u16)nl)) notify(h->r.k2, NF_LAST_SET);
    else st = CMST_NAME_NOT_FOUND;
    cm_unlock();
    if (ref) kobj_unref(ref);
    kfree(n);
    return st;
}

static u64 sys_delete_key(u64 uh, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    kobj *ref;
    u32 st = CMST_SUCCESS;
    LOCK_OR_FAIL();
    cm_handle *h = get_handle(uh, &ref);
    if (!h) st = CMST_INVALID_HANDLE;
    else if (kr_deleted(&h->r)) st = CMST_KEY_DELETED;
    else if (!(h->access & 0x10000)) st = CMST_ACCESS_DENIED;  /* DELETE */
    else {
        cm_key *k = h->r.k ? h->r.k : h->r.k2;
        if (!k->parent || !k->hive || k == k->hive->root || k == hkcr_user || k == hkcr_machine) st = CMST_ACCESS_DENIED;
        else if (k->nkids) st = CMST_CANNOT_DELETE;
        else {
            cm_key *p = k->parent;
            notify(k, NF_NAME | NF_LAST_SET | NF_ATTRIBUTES);
            key_unlink(k);                               /* the handle keeps it (refs > 0) */
            notify(p, NF_NAME);
            if (h->r.merged) { if (h->r.k == k) h->r.k = NULL; else h->r.k2 = NULL; kr_unref(&(kref){ k, NULL, 0 }); }
        }
    }
    cm_unlock();
    if (ref) kobj_unref(ref);
    return st;
}

/* the i-th subkey (merged: of the sorted union) */
static cm_key *nth_kid(const kref *r, u32 i)
{
    if (!r->merged) return r->k && i < r->k->nkids ? r->k->kids[i] : NULL;
    cm_key *a = r->k, *b = r->k2;
    u32 ia = 0, ib = 0, na = a ? a->nkids : 0, nb = b ? b->nkids : 0;
    for (u32 n = 0;; n++) {
        cm_key *x = ia < na ? a->kids[ia] : NULL, *y = ib < nb ? b->kids[ib] : NULL, *pick;
        if (!x && !y) return NULL;
        int c = !x ? 1 : !y ? -1 : ncmp(x->name, x->nlen, y->name, y->nlen);
        if (c <= 0) { pick = x; ia++; if (!c) ib++; } else { pick = y; ib++; }
        if (n == i) return pick;
    }
}
static u32 kid_count(const kref *r)
{
    u32 n = 0;
    if (!r->merged) return r->k ? r->k->nkids : 0;
    while (nth_kid(r, n)) n++;
    return n;
}
static cm_value *nth_val(const kref *r, u32 i)
{
    if (r->k && i < r->k->nvals) return &r->k->vals[i];
    if (!r->merged || !r->k2) return NULL;
    u32 n = r->k ? r->k->nvals : 0;
    for (u32 j = 0; j < r->k2->nvals; j++) {
        cm_value *v = &r->k2->vals[j];
        if (r->k && val_find(r->k, v->name, v->nlen)) continue;
        if (n++ == i) return v;
    }
    return NULL;
}

static u32 key_path(cm_key *k, wchar *out, u32 max)     /* "\REGISTRY\MACHINE\..." */
{
    if (!k) return 0;
    u32 n = key_path(k->parent, out, max);
    if (n + 1 + k->nlen > max) return n;
    out[n++] = '\\';
    memcpy(out + n, k->name, 2u * k->nlen);
    return n + k->nlen;
}

/* KEY_*_INFORMATION for a key (cls 0 basic, 1 node, 2 full, 3 name, 4 cached) */
static u8 *key_info(const kref *r, cm_key *k, u32 cls, u32 *need, u32 *minimal, u32 *st)
{
    *st = CMST_SUCCESS;
    u32 subkeys = 0, maxname = 0, values = 0, maxvname = 0, maxdata = 0;
    if (cls == 2 || cls == 4) {
        kref one = { k, NULL, 0 };
        const kref *q = r ? r : &one;
        subkeys = kid_count(q);
        for (u32 i = 0; i < subkeys; i++) { cm_key *c = nth_kid(q, i); if (2u * c->nlen > maxname) maxname = 2u * c->nlen; }
        cm_value *v;
        for (u32 i = 0; (v = nth_val(q, i)); i++) {
            values++;
            if (2u * v->nlen > maxvname) maxvname = 2u * v->nlen;
            if (v->size > maxdata) maxdata = v->size;
        }
    }
    wchar *path = NULL;
    u32 nb = 2u * k->nlen;
    if (cls == 3) {
        path = kmalloc(MAX_PATH_CHARS * 2);
        if (!path) { *st = CMST_NO_MEMORY; return NULL; }
        nb = 2u * key_path(k, path, MAX_PATH_CHARS);
    }
    u32 hdr, total;
    switch (cls) {
    case 0: hdr = 16; total = hdr + nb; break;
    case 1: hdr = 24; total = hdr + nb; break;
    case 2: hdr = 44; total = hdr; break;
    case 3: hdr = 4; total = hdr + nb; break;
    case 4: hdr = 40; total = hdr; break;
    default: *st = CMST_INVALID_INFO_CLASS; kfree(path); return NULL;
    }
    u8 *b = kzalloc(total);
    if (!b) { kfree(path); *st = CMST_NO_MEMORY; return NULL; }
    u32 *w = (u32 *)b;
    switch (cls) {
    case 0: memcpy(b, &k->last_write, 8); w[3] = nb; memcpy(b + 16, k->name, nb); break;
    case 1: memcpy(b, &k->last_write, 8); w[3] = ~0u; w[4] = 0; w[5] = nb; memcpy(b + 24, k->name, nb); break;
    case 2: memcpy(b, &k->last_write, 8); w[3] = ~0u; w[4] = 0; w[5] = subkeys; w[6] = maxname; w[7] = 0;
            w[8] = values; w[9] = maxvname; w[10] = maxdata; break;
    case 3: w[0] = nb; memcpy(b + 4, path, nb); break;
    case 4: memcpy(b, &k->last_write, 8); w[3] = subkeys; w[4] = maxname; w[5] = values; w[6] = maxvname;
            w[7] = maxdata; w[8] = 2u * k->nlen; break;
    }
    kfree(path);
    *need = total; *minimal = hdr;
    return b;
}

static u64 sys_enum_key(u64 uh, u64 index, u64 cls, u64 ubuf, u64 len, u64 uret)
{
    kobj *ref;
    u32 st = CMST_SUCCESS, need = 0, minimal = 0;
    u8 *b = NULL;
    LOCK_OR_FAIL();
    cm_handle *h = get_handle(uh, &ref);
    if (!h) st = CMST_INVALID_HANDLE;
    else if (kr_deleted(&h->r)) st = CMST_KEY_DELETED;
    else if (!(h->access & 8)) st = CMST_ACCESS_DENIED;        /* KEY_ENUMERATE_SUB_KEYS */
    else if (cls > 2) st = CMST_INVALID_INFO_CLASS;
    else {
        cm_key *c = nth_kid(&h->r, (u32)index);
        if (!c) st = CMST_NO_MORE_ENTRIES;
        else b = key_info(NULL, c, (u32)cls, &need, &minimal, &st);
    }
    cm_unlock();
    if (ref) kobj_unref(ref);
    if (!st) st = give(b, need, minimal, ubuf, (u32)len, uret);
    kfree(b);
    return st;
}

static u64 sys_enum_value(u64 uh, u64 index, u64 cls, u64 ubuf, u64 len, u64 uret)
{
    kobj *ref;
    u32 st = CMST_SUCCESS, need = 0, minimal = 0;
    u8 *b = NULL;
    LOCK_OR_FAIL();
    cm_handle *h = get_handle(uh, &ref);
    if (!h) st = CMST_INVALID_HANDLE;
    else if (kr_deleted(&h->r)) st = CMST_KEY_DELETED;
    else if (!(h->access & 1)) st = CMST_ACCESS_DENIED;
    else {
        cm_value *v = nth_val(&h->r, (u32)index);
        if (!v) st = CMST_NO_MORE_ENTRIES;
        else b = value_info(v, (u32)cls, &need, &minimal, &st);
    }
    cm_unlock();
    if (ref) kobj_unref(ref);
    if (!st) st = give(b, need, minimal, ubuf, (u32)len, uret);
    kfree(b);
    return st;
}

static u64 sys_query_key(u64 uh, u64 cls, u64 ubuf, u64 len, u64 uret, u64 a6)
{
    (void)a6;
    kobj *ref;
    u32 st = CMST_SUCCESS, need = 0, minimal = 0;
    u8 *b = NULL;
    LOCK_OR_FAIL();
    cm_handle *h = get_handle(uh, &ref);
    if (!h) st = CMST_INVALID_HANDLE;
    else if (kr_deleted(&h->r)) st = CMST_KEY_DELETED;
    else b = key_info(&h->r, kr_main(&h->r), (u32)cls, &need, &minimal, &st);
    cm_unlock();
    if (ref) kobj_unref(ref);
    if (!st) st = give(b, need, minimal, ubuf, (u32)len, uret);
    kfree(b);
    return st;
}

static u64 sys_flush(u64 uh, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    kobj *ref;
    cm_hive *hv[2] = { 0, 0 };
    LOCK_OR_FAIL();
    cm_handle *h = get_handle(uh, &ref);
    if (h) { if (h->r.k) hv[0] = h->r.k->hive; if (h->r.k2) hv[1] = h->r.k2->hive; }
    cm_unlock();
    if (!h) return CMST_INVALID_HANDLE;
    kobj_unref(ref);
    for (int i = 0; i < 2; i++) if (hv[i]) hive_save(hv[i]);
    return CMST_SUCCESS;
}

static u64 sys_notify(u64 uh, u64 uev, u64 filter, u64 subtree, u64 async, u64 a6)
{
    (void)a6;
    kobj *ref, *ev = NULL;
    if (uev) { ev = handle_get(current_process(), uev, OBJ_EVENT); if (!ev) return CMST_INVALID_HANDLE; }
    if (!uev && async) return CMST_INVALID_PARAMETER;
    cm_watch *w = kzalloc(sizeof *w);
    kevent_t own;
    if (!w) { if (ev) kobj_unref(ev); return CMST_NO_MEMORY; }
    int sync = !uev;
    cm_lock();
    cm_handle *h = get_handle(uh, &ref);
    u32 st = CMST_SUCCESS;
    if (!h) st = CMST_INVALID_HANDLE;
    else if (kr_deleted(&h->r)) st = CMST_KEY_DELETED;
    else {
        w->k = kr_main(&h->r);
        w->owner = h;
        w->filter = (u32)filter ? (u32)filter : 0xF;
        w->subtree = subtree != 0;
        if (ev) { kevent_reset((kevent_t *)ev); w->ev = (kevent_t *)ev; ev = NULL; }
        else { kevent_init(&own, 1, 0); w->ev = &own; w->internal = 1; }
        w->next = watches;
        watches = w;
    }
    cm_unlock();
    if (ref) kobj_unref(ref);
    if (st) { if (ev) kobj_unref(ev); kfree(w); return st; }
    if (!sync) return 0x103;                              /* STATUS_PENDING: the event says when (w may be gone) */
    int r = kevent_wait(&own, KWAIT_INFINITE);
    cm_lock();
    if (!w->done) for (cm_watch **pp = &watches; *pp; pp = &(*pp)->next) if (*pp == w) { *pp = w->next; break; }
    cm_unlock();
    kfree(w);
    return r ? 0x101u /* STATUS_ALERTED */ : CMST_SUCCESS;
}

static u64 sys_info(u64 op, u64 ubuf, u64 chars, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    const char *s = op == CMI_USER_NAME ? CM_USER_NAME : op == CMI_USER_SID ? CM_USER_SID :
                    op == CMI_PROFILE_DIR ? PROFILE_DIR : op == CMI_COMPUTER_NAME ? "PORTALS" : NULL;
    if (!s) return ~0ull;
    char un[64], us[96], prof[96];
    if (op <= CMI_PROFILE_DIR && se_current_user && !se_current_user(un, sizeof un, us, sizeof us)) {   /* the caller's token */
        if (op == CMI_USER_NAME) s = un;
        else if (op == CMI_USER_SID) s = us;
        else if (strcmp(us, CM_USER_SID)) { fmt_snprintf(prof, sizeof prof, "C:\\Users\\%s", !strcmp(us, "S-1-5-18") ? "Public" : un); s = prof; }
    }
    wchar w[128];
    u32 n = a2wn(s, w, 127);
    w[n] = 0;
    if (ubuf && chars > n && copy_to_user((void *)ubuf, w, 2ull * (n + 1))) return ~0ull;
    return n;
}

/* ---- for the rest of the kernel (se.c: accounts, file security, services) ------------------
 * Paths are relative to \REGISTRY ("MACHINE\SAM\Users\x"); no access checks. */
static cm_key *kpath(const char *path, int create)
{
    kref r = { reg_root, NULL, 0 };
    wchar *w = kmalloc(MAX_PATH_CHARS * 2);
    if (!w || !cm_ready) { kfree(w); return NULL; }
    u32 n = (u32)utf8_to_utf16(path, strlen(path), w, MAX_PATH_CHARS);
    int created;
    /* below HARDWARE everything is rebuilt at every start: only volatile keys may be there */
    u32 st = walk(&r, w, n, create, !strncmp(path, "MACHINE\\HARDWARE", 16), &created);
    kfree(w);
    return st ? NULL : r.k;
}
int cm_kget(const char *path, const char *value, u32 *type, void *buf, u32 *size)
{
    wchar vn[260];
    int r = -1;
    cm_lock();
    cm_key *k = kpath(path, 0);
    cm_value *v = k ? val_find(k, vn, a2wn(value, vn, 259)) : NULL;
    if (v) {
        if (type) *type = v->type;
        if (buf && *size >= v->size) { memcpy(buf, v->data, v->size); r = 0; } else r = buf ? -2 : 0;
        *size = v->size;
    }
    cm_unlock();
    return r;
}
int cm_kset(const char *path, const char *value, u32 type, const void *data, u32 size)
{
    wchar vn[260];
    cm_lock();
    cm_key *k = kpath(path, 1);
    int r = k ? (value ? val_set(k, vn, a2wn(value, vn, 259), type, data, size) : 0) : -1;
    if (k && value) notify(k, NF_LAST_SET);
    cm_unlock();
    return r;
}
int cm_kdel(const char *path, const char *value)           /* value NULL: the key (and what is below) */
{
    wchar vn[260];
    int r = -1;
    cm_lock();
    cm_key *k = kpath(path, 0);
    if (k && value) r = val_del(k, vn, a2wn(value, vn, 259));
    else if (k && k->parent && k->hive && k != k->hive->root) {
        for (;;) {
            cm_key *x = k;
            while (x->nkids) x = x->kids[0];
            cm_key *pp = x->parent;
            key_unlink(x);
            notify(pp, NF_NAME);
            if (x == k) break;
        }
        r = 0;
    }
    cm_unlock();
    return r;
}
int cm_kenum(const char *path, u32 i, int values, char *name, u32 max)
{
    int r = -1;
    cm_lock();
    cm_key *k = kpath(path, 0);
    if (k && !values && i < k->nkids) { name[utf16_to_utf8(k->kids[i]->name, k->kids[i]->nlen, name, max - 1)] = 0; r = 0; }
    if (k && values && i < k->nvals) { name[utf16_to_utf8(k->vals[i].name, k->vals[i].nlen, name, max - 1)] = 0; r = 0; }
    cm_unlock();
    return r;
}
/* a key under \REGISTRY\USER for another account's token (kept in memory only for now) */
void cm_user_key(const char *sid)
{
    char sddl[400];
    wchar w[96];
    cm_lock();
    u16 n = a2wn(sid, w, 95);
    cm_key *k = child(users, w, n);
    if (!k) { k = key_new(users, w, n, 1); if (k) k->flags &= (u16)~CK_VOLATILE; }   /* no hive: lives until the restart */
    fmt_snprintf(sddl, sizeof sddl, "O:%sG:SYD:P(A;CI;KA;;;%s)(A;CI;KA;;;SY)(A;CI;KA;;;BA)", sid, sid);
    key_sddl(k, sddl);
    if (k) { dk(k, "Software\\Classes"); dk(k, "Environment"); dk(k, "Volatile Environment"); }
    cm_unlock();
}
/* ---- the profiles of the other accounts ----------------------------------------------------
 * An account's HKEY_CURRENT_USER is the hive file C:\Users\<name>\NTUSER.DAT (our hive format, saved
 * like the others: lazily, atomically), mounted as HKEY_USERS\<SID>. cm_user_profile(create = 1) - the
 * logon screen, "runas /user:", LoadUserProfile - makes the profile on the first logon: the folders, and
 * a hive that starts as a copy of the default profile's (C:\Users\Default\NTUSER.DAT, written at the
 * first boot; an administrator may change it). create = 0 (LogonUser alone) loads the hive if the
 * profile exists and otherwise gives the user a key that lives in memory until the restart.
 * Returns 0 when the key is backed by a hive file, 1 when it is in memory only. */
static int file_exists(const char *path)
{
    vfs_file *f;
    if (!vfs_open || vfs_open(path, V_READ, V_OPEN_EXISTING, 0, &f)) return 0;
    vfs_close(f);
    return 1;
}
static void mkdir_p(const char *path)
{
    char p[200];
    size_t n = strlen(path);
    if (n >= sizeof p || !vfs_mkdir) return;
    for (size_t i = 3; i <= n; i++) if (path[i] == '\\' || !path[i]) { memcpy(p, path, i); p[i] = 0; vfs_mkdir(p); }
}
static int tree_busy(cm_key *k)                             /* open handles anywhere below? */
{
    if (k->refs) return 1;
    for (u32 i = 0; i < k->nkids; i++) if (tree_busy(k->kids[i])) return 1;
    return 0;
}
static void set_hive_rec(cm_key *k, cm_hive *h)
{
    k->hive = h;
    for (u32 i = 0; i < k->nkids; i++) set_hive_rec(k->kids[i], h);
}
static int hive_write(const char *path, cm_key *root)
{
    u64 body = ser_size(root), seq = 1;
    u8 *b = kmalloc(HV_HEADER + body);
    if (!b) return -1;
    memset(b, 0, HV_HEADER);
    ser_key(b + HV_HEADER, root);
    u32 magic = HV_MAGIC, ver = 2, len = (u32)body, crc = crc32(b + HV_HEADER, body);
    memcpy(b, &magic, 4); memcpy(b + 4, &ver, 4); memcpy(b + 8, &len, 4); memcpy(b + 12, &crc, 4); memcpy(b + 16, &seq, 8);
    int e = write_file(path, b, HV_HEADER + body);
    kfree(b);
    return e;
}
#define DEFAULT_PROFILE "C:\\Users\\Default"
static void default_profile(void)                          /* cm_lock held: the template of new users' hives */
{
    if (!cm_files || file_exists(DEFAULT_PROFILE "\\NTUSER.DAT")) return;
    cm_key *t = key_new(NULL, (const wchar *)L"Default", 7, 0);
    if (!t) return;
    user_defaults(t, DEFAULT_PROFILE, 0);
    mkdir_p(DEFAULT_PROFILE);
    if (!hive_write(DEFAULT_PROFILE "\\NTUSER.DAT", t)) kprintf("[registry] default profile: " DEFAULT_PROFILE "\\NTUSER.DAT written\n");
    hive_clear(t);
    key_free(t);
}
int cm_user_profile(const char *sid, const char *name, int create)
{
    char dir[128], file[176], buf[220], sddl[400];
    wchar w[96];
    if (!cm_ready) return 1;
    fmt_snprintf(dir, sizeof dir, "C:\\Users\\%s", name);
    fmt_snprintf(file, sizeof file, "%s\\NTUSER.DAT", dir);
    cm_lock();
    u16 n = a2wn(sid, w, 95);
    cm_key *k = child(users, w, n);
    if (k && k->hive) { cm_unlock(); return 0; }           /* mounted already */
    int have = 0, fresh = !k, loaded = 0, first = 0, backed;
    /* a key that only lived in memory (LogonUser without a profile) and that nobody has open starts over
     * as a real profile; one that is in use keeps what it has and gets the file attached */
    if (k && create && cm_files && !tree_busy(k)) { hive_clear(k); fresh = 1; }
    if (cm_files && fresh) {
        have = file_exists(file);
        if (!have) { fmt_snprintf(buf, sizeof buf, "%s.NEW", file); have = file_exists(buf); }
        if (!have) { fmt_snprintf(buf, sizeof buf, "%s.OLD", file); have = file_exists(buf); }
    }
    backed = cm_files && nhives < MAXHIVES && (create || have);
    if (!k) { k = key_new(users, w, n, 1); if (k) k->flags &= (u16)~CK_VOLATILE; }
    if (!k) { cm_unlock(); return 1; }
    if (backed) {
        cm_hive *h = &hives[nhives];
        memset(h, 0, sizeof *h);
        h->file = "NTUSER.DAT";
        h->path = kmalloc(strlen(file) + 1);
        if (!h->path) backed = 0;
        else {
            strcpy(h->path, file);
            h->root = k;
            k->hive = h;
            if (create) {
                mkdir_p(dir);
                for (unsigned i = 0; i < sizeof shell_folders / sizeof shell_folders[0]; i++) { fmt_snprintf(buf, sizeof buf, "%s\\%s", dir, shell_folders[i].rel); mkdir_p(buf); }
                fmt_snprintf(buf, sizeof buf, "%s\\AppData\\Local\\Temp", dir); mkdir_p(buf);
            }
            if (have) loaded = hive_try_load(h, "") || hive_try_load(h, ".NEW") || hive_try_load(h, ".OLD");
            if (!loaded && fresh) { hive_load_file(DEFAULT_PROFILE "\\NTUSER.DAT", k, NULL); first = 1; }   /* the first logon: the default profile's settings */
            set_hive_rec(k, h);                             /* (a key that was in memory until now keeps what it has) */
            h->loaded_from_file = loaded;
            h->dirty = !loaded; h->changed_ms = tick_ms();
            nhives++;
        }
    }
    fmt_snprintf(sddl, sizeof sddl, "O:%sG:SYD:P(A;CI;KA;;;%s)(A;CI;KA;;;SY)(A;CI;KA;;;BA)", sid, sid);
    key_sddl(k, sddl);
    user_defaults(k, dir, !loaded);
    cm_key *ve = child(k, (const wchar *)L"Volatile Environment", 20);
    if (!ve) ve = key_new(k, (const wchar *)L"Volatile Environment", 20, 1);
    if (ve) {
        ve->flags |= CK_VOLATILE;
        dsz(ve, "USERNAME", name); dsz(ve, "USERDOMAIN", "PORTALS"); dsz(ve, "USERPROFILE", dir);
        dsz(ve, "HOMEDRIVE", "C:"); dsz(ve, "HOMEPATH", dir + 2);
        fmt_snprintf(buf, sizeof buf, "%s\\AppData\\Roaming", dir); dsz(ve, "APPDATA", buf);
        fmt_snprintf(buf, sizeof buf, "%s\\AppData\\Local", dir); dsz(ve, "LOCALAPPDATA", buf);
        dsz(ve, "LOGONSERVER", "\\\\PORTALS");
    }
    cm_unlock();
    if (backed && first) kprintf("[registry] first logon of %s: profile %s made, its hive NTUSER.DAT starts from the default profile\n", name, dir);
    else if (backed && loaded) kprintf("[registry] %s: hive loaded from %s\n", name, file);
    else if (backed) kprintf("[registry] %s: hive %s attached to the key in memory\n", name, file);
    return backed ? 0 : 1;
}

/* GetSecurityInfo / SetSecurityInfo on a key handle of the caller: Windows error or 0 */
u32 cm_key_security(u64 uh, int set, u32 info, u8 *sd, u32 *len, u32 max)
{
    kobj *ref;
    u32 e = 0;
    cm_lock();
    cm_handle *h = get_handle(uh, &ref);
    cm_key *k = h ? kr_main(&h->r) : NULL;
    if (!h || kr_deleted(&h->r)) e = 6;
    else {
        u32 el, need = (info & (SE_INFO_OWNER)) ? SE_WRITE_OWNER : 0;
        if (set && (info & SE_INFO_DACL)) need |= SE_WRITE_DAC;
        if (!set) need = SE_READ_CONTROL;
        u8 *eff = key_sd(k, &el);
        if (!eff) e = 8;
        else if ((h->access & need) != need && se_check && se_check(eff, el, need, &se_map_key, &(u32){ 0 })) e = 5;
        else if (!set) { *len = el; if (el <= max) memcpy(sd, eff, el); else e = 122; }
        else {
            u8 *m = kmalloc(KSD_MAX);
            u32 ml = m ? se_sd_merge(eff, el, sd, *len, info, m, KSD_MAX) : 0;
            if (!ml || ml > KSD_MAX) e = 1338;                /* ERROR_INVALID_SECURITY_DESCR */
            else { key_set_sd(k, m, ml); notify(k, NF_SECURITY); }
            kfree(m);
        }
        kfree(eff);
    }
    cm_unlock();
    if (ref) kobj_unref(ref);
    return e;
}

/* ---- the shell: reg query|add|delete|flush --------------------------------------------- */
static const char *word(const char *s, char *out, size_t max)
{
    while (*s == ' ') s++;
    size_t n = 0;
    if (*s == '"') { s++; while (*s && *s != '"') { if (n + 1 < max) out[n++] = *s; s++; } if (*s) s++; }
    else while (*s && *s != ' ') { if (n + 1 < max) out[n++] = *s; s++; }
    out[n] = 0;
    return s;
}

static const struct { const char *s, *l; } roots[] = {
    { "HKLM", "HKEY_LOCAL_MACHINE" }, { "HKCU", "HKEY_CURRENT_USER" }, { "HKCR", "HKEY_CLASSES_ROOT" },
    { "HKU", "HKEY_USERS" }, { "HKCC", "HKEY_CURRENT_CONFIG" },
};

/* "HKLM\SOFTWARE\X" -> a kref (cm_lock held); *disp_name = the long root name */
static u32 shell_key(const char *spec, int create, kref *r, int *root_i, const char **rest)
{
    const char *bs = strchr(spec, '\\');
    size_t rl = bs ? (size_t)(bs - spec) : strlen(spec);
    char rn[32];
    if (rl >= sizeof rn) return CMST_NAME_INVALID;
    memcpy(rn, spec, rl); rn[rl] = 0;
    int ri = -1;
    for (int i = 0; i < 5; i++) if (!stricmp_(rn, roots[i].s) || !stricmp_(rn, roots[i].l)) ri = i;
    if (ri < 0) return CMST_NAME_INVALID;
    *root_i = ri;
    *rest = bs ? bs + 1 : "";
    r->merged = 0; r->k2 = NULL;
    switch (ri) {
    case 0: r->k = machine; break;
    case 1: r->k = hkcu; break;
    case 2: r->k = hkcr_user; r->k2 = hkcr_machine; r->merged = 1; break;
    case 3: r->k = users; break;
    default: r->k = dk(hives[0].root, "CurrentControlSet\\Control\\Hardware Profiles\\Current"); break;
    }
    wchar *w = kmalloc(MAX_PATH_CHARS * 2);
    if (!w) return CMST_NO_MEMORY;
    u32 n = (u32)utf8_to_utf16(*rest, strlen(*rest), w, MAX_PATH_CHARS);
    int created;
    u32 st = walk(r, w, n, create, 0, &created);
    kfree(w);
    return st;
}

static void print_w(const wchar *s, u32 n)
{
    char *a = kmalloc(3ull * n + 1);
    if (!a) return;
    size_t k = utf16_to_utf8(s, n, a, 3ull * n);
    a[k] = 0;
    kprintf("%s", a);
    kfree(a);
}

static const char *type_name(u32 t)
{
    static const char *const n[] = { "REG_NONE", "REG_SZ", "REG_EXPAND_SZ", "REG_BINARY", "REG_DWORD",
                                      "REG_DWORD_BIG_ENDIAN", "REG_LINK", "REG_MULTI_SZ", "REG_RESOURCE_LIST",
                                      "REG_FULL_RESOURCE_DESCRIPTOR", "REG_RESOURCE_REQUIREMENTS_LIST", "REG_QWORD" };
    return t < 12 ? n[t] : "REG_UNKNOWN";
}

static void print_value(const cm_value *v)
{
    kprintf("    ");
    if (v->nlen) print_w(v->name, v->nlen); else kprintf("(Default)");
    kprintf("    %s    ", type_name(v->type));
    const wchar *w = (const wchar *)v->data;
    u32 nw = v->size / 2;
    switch (v->type) {
    case REG_SZ: case REG_EXPAND_SZ: case REG_LINK:
        while (nw && !w[nw - 1]) nw--;
        print_w(w, nw);
        break;
    case REG_MULTI_SZ:
        while (nw && !w[nw - 1]) nw--;
        for (u32 i = 0; i < nw; i++) { if (w[i]) print_w(&w[i], 1); else kprintf("\\0"); }
        break;
    case REG_DWORD: if (v->size >= 4) kprintf("0x%x", *(u32 *)v->data); break;
    case REG_QWORD: if (v->size >= 8) kprintf("0x%llx", *(u64 *)v->data); break;
    default: for (u32 i = 0; i < v->size && i < 256; i++) kprintf("%02X", v->data[i]); if (v->size > 256) kprintf("..."); break;
    }
    kprintf("\n");
}

static void print_key(const kref *r, const char *name, const wchar *only, u16 onl, int only_default, int recurse, int depth)
{
    kprintf("\n%s\n", name);
    cm_value *v;
    for (u32 i = 0; (v = nth_val(r, i)); i++) {
        if (only && ncmp(v->name, v->nlen, only, onl)) continue;
        if (only_default && v->nlen) continue;
        print_value(v);
    }
    if (only || only_default) return;
    cm_key *c;
    for (u32 i = 0; (c = nth_kid(r, i)); i++) {
        size_t l = strlen(name);
        char *sub = kmalloc(l + 3ull * c->nlen + 2);
        if (!sub) return;
        memcpy(sub, name, l); sub[l] = '\\';
        size_t k = utf16_to_utf8(c->name, c->nlen, sub + l + 1, 3ull * c->nlen);
        sub[l + 1 + k] = 0;
        if (recurse && depth < 32) {
            kref cr = *r;
            int created;
            walk(&cr, c->name, c->nlen, 0, 0, &created);
            print_key(&cr, sub, NULL, 0, 0, 1, depth + 1);
        } else kprintf("%s\n", sub);
        kfree(sub);
    }
}

static int parse_data(const char *type, const char *data, u32 *t, u8 *out, u32 *size)
{
    *t = REG_SZ;
    if (type[0]) {
        int found = 0;
        for (u32 i = 0; i < 12; i++) if (!stricmp_(type, type_name(i))) { *t = i; found = 1; }
        if (!found) return -1;
    }
    switch (*t) {
    case REG_DWORD: { u32 v = (u32)strtoull(data, NULL, 0); memcpy(out, &v, 4); *size = 4; return 0; }
    case REG_QWORD: { u64 v = strtoull(data, NULL, 0); memcpy(out, &v, 8); *size = 8; return 0; }
    case REG_BINARY: case REG_NONE: {
        u32 n = 0;
        for (const char *p = data; p[0] && p[1] && n < 1024; p += 2) {
            char h[3] = { p[0], p[1], 0 };
            out[n++] = (u8)strtoull(h, NULL, 16);
        }
        *size = n;
        return 0;
    }
    case REG_MULTI_SZ: {
        wchar *w = (wchar *)out;
        u32 n = 0;
        for (const char *p = data; *p && n < 1000; ) {
            if (p[0] == '\\' && p[1] == '0') { w[n++] = 0; p += 2; continue; }
            n += (u32)utf8_to_utf16(p, 1, w + n, 4);
            p++;
        }
        w[n++] = 0; w[n++] = 0;
        *size = n * 2;
        return 0;
    }
    default: {
        u32 n = (u32)utf8_to_utf16(data, strlen(data), (wchar *)out, 1000);
        ((wchar *)out)[n] = 0;
        *size = 2 * n + 2;
        return 0;
    }
    }
}

static void reg_cmd(const char *args)
{
    typedef struct { char op[16], key[512], a[256], vname[256], type[32], data[1024]; u8 bin[2100]; char full[600]; } sc;
    sc *S = kzalloc(sizeof *S);
    if (!S) return;
    const char *p = word(args, S->op, sizeof S->op);
    p = word(p, S->key, sizeof S->key);
    int have_v = 0, ve = 0, va = 0, rec = 0;
    while (*p) {
        p = word(p, S->a, sizeof S->a);
        if (!S->a[0]) break;
        if (!stricmp_(S->a, "/v")) { p = word(p, S->vname, sizeof S->vname); have_v = 1; }
        else if (!stricmp_(S->a, "/ve")) ve = 1;
        else if (!stricmp_(S->a, "/va")) va = 1;
        else if (!stricmp_(S->a, "/s")) rec = 1;
        else if (!stricmp_(S->a, "/t")) p = word(p, S->type, sizeof S->type);
        else if (!stricmp_(S->a, "/d")) p = word(p, S->data, sizeof S->data);
        else if (!stricmp_(S->a, "/f")) ;
    }
    if (!strcmp(S->op, "flush")) { save_all(); kprintf("The registry was written to " CONFIG_DIR ".\n"); kfree(S); return; }
    if (!S->key[0] || (strcmp(S->op, "query") && strcmp(S->op, "add") && strcmp(S->op, "delete"))) {
        kprintf("usage: reg query <key> [/v name | /ve] [/s]\n"
                "       reg add <key> [/v name | /ve] [/t REG_SZ|REG_EXPAND_SZ|REG_MULTI_SZ|REG_DWORD|REG_QWORD|REG_BINARY] [/d data]\n"
                "       reg delete <key> [/v name | /ve | /va]\n"
                "       reg flush\n"
                "  <key>: HKLM|HKCU|HKCR|HKU|HKCC\\path  (quote it if it has spaces)\n");
        kfree(S);
        return;
    }
    cm_lock();
    kref r;
    int ri;
    const char *rest;
    int add = !strcmp(S->op, "add");
    u32 st = shell_key(S->key, add, &r, &ri, &rest);
    wchar vn[256];
    u16 vl = have_v ? (u16)utf8_to_utf16(S->vname, strlen(S->vname), vn, 255) : 0;
    if (st == CMST_NAME_INVALID) kprintf("ERROR: Invalid key name.\n");
    else if (st) kprintf("ERROR: The system was unable to find the specified registry key or value.\n");
    else {
        fmt_snprintf(S->full, sizeof S->full, "%s%s%s", roots[ri].l, rest[0] ? "\\" : "", rest);
        size_t fl = strlen(S->full);
        while (fl && S->full[fl - 1] == '\\') S->full[--fl] = 0;
        if (!strcmp(S->op, "query")) {
            if (have_v && !val_find(r.k, vn, vl) && !(r.merged && val_find(r.k2, vn, vl)))
                kprintf("ERROR: The system was unable to find the specified registry key or value.\n");
            else print_key(&r, S->full, have_v ? vn : NULL, vl, ve, rec, 0);
        } else if (add) {
            u32 t, size = 0;
            cm_key *k = r.k ? r.k : r.k2;
            if (!have_v && !ve) kprintf("The operation completed successfully.\n");
            else if (parse_data(S->type, S->data, &t, S->bin, &size)) kprintf("ERROR: Invalid type %s.\n", S->type);
            else if (val_set(k, vn, vl, t, S->bin, size)) kprintf("ERROR: out of memory\n");
            else { notify(k, NF_LAST_SET); kprintf("The operation completed successfully.\n"); }
        } else {
            cm_key *k = r.k ? r.k : r.k2;
            if (have_v || ve) {
                if (val_del(k, vn, vl) && !(r.merged && r.k2 && !val_del(r.k2, vn, vl)))
                    kprintf("ERROR: The system was unable to find the specified registry key or value.\n");
                else { notify(k, NF_LAST_SET); kprintf("The operation completed successfully.\n"); }
            } else if (va) {
                while (k->nvals) val_del(k, k->vals[0].name, k->vals[0].nlen);
                notify(k, NF_LAST_SET);
                kprintf("The operation completed successfully.\n");
            } else if (!k->hive || k == k->hive->root || !k->parent || k == hkcr_user || k == hkcr_machine) {
                kprintf("ERROR: Access is denied.\n");
            } else {
                /* delete the whole tree, deepest keys first */
                for (;;) {
                    cm_key *x = k;
                    while (x->nkids) x = x->kids[0];
                    cm_key *pp = x->parent;
                    notify(x, NF_NAME | NF_LAST_SET);
                    key_unlink(x);
                    notify(pp, NF_NAME);
                    if (x == k) break;
                }
                kprintf("The operation completed successfully.\n");
            }
        }
    }
    cm_unlock();
    kfree(S);
}

/* ---- start-up, the lazy writer, shutdown --------------------------------------------------- */
void time_settings_loaded(void) __attribute__((weak));
void kbd_settings_loaded(void) __attribute__((weak));
static void lazy_writer(void *arg)
{
    (void)arg;
    for (;;) {
        sleep_ms(500);
        for (int i = 0; i < nhives; i++) if (hives[i].dirty && !hives[i].failed && tick_ms() - hives[i].changed_ms >= 1000) hive_save(&hives[i]);
    }
}

/* main.c, after the disks are mounted (shell thread, before STARTUP.TXT) */
void usb_registry_ready(void) __attribute__((weak));
void cm_boot(void)
{
    if (cm_ready) return;
    cm_lock();
    cm_build();
    default_profile();
    wchar tz[12];
    cm_key *nt = dk(hives[1].root, "Microsoft\\Windows NT\\CurrentVersion"), *z = nt && nls_tz_count ? key_new(nt, tz, a2wn("Time Zones", tz, 12), 1) : NULL;
    if (z && !z->nkids) z->flags |= CK_ZONES;
    cm_unlock();
    if (time_settings_loaded) time_settings_loaded();     /* the time zone, the board's clock (win32/nls/kernel/time_sys.c) */
    if (kbd_settings_loaded) kbd_settings_loaded();       /* the sign-in screen's keyboard layouts (win32/nls/kernel/kbd.c) */
    if (usb_registry_ready) usb_registry_ready();         /* the list of USB devices (drivers/usb/usb.c) */
    save_all();                                           /* defaults of a first start: on disk now */
    kthread_create("registry", lazy_writer, NULL);
}

/* main.c sys_reset: write what changed before the disks are synced */
void cm_shutdown(void)
{
    if (cm_ready) save_all();
}

static int cm_init(void)
{
    kevent_init(&cm_lk.ev, 0, 0);
    kevent_init(&save_lk.ev, 0, 0);
    static const struct { u32 nr; ksyscall_fn fn; } tab[] = {
        { CM_SYS_OPEN, sys_open }, { CM_SYS_QUERY_VALUE, sys_query_value }, { CM_SYS_SET_VALUE, sys_set_value },
        { CM_SYS_DELETE_VALUE, sys_delete_value }, { CM_SYS_DELETE_KEY, sys_delete_key }, { CM_SYS_ENUM_KEY, sys_enum_key },
        { CM_SYS_ENUM_VALUE, sys_enum_value }, { CM_SYS_QUERY_KEY, sys_query_key }, { CM_SYS_FLUSH, sys_flush },
        { CM_SYS_NOTIFY, sys_notify }, { CM_SYS_INFO, sys_info },
    };
    for (unsigned i = 0; i < sizeof tab / sizeof tab[0]; i++) ksyscall_register(tab[i].nr, tab[i].fn);
    kapi_shell_command("reg", "the registry: reg query|add|delete <key> [/v name] [/t type] [/d data], reg flush", reg_cmd);
    return 0;
}
static driver_t cm_driver = { "registry", cm_init, NULL };
KAPI_DRIVER(cm_driver);
