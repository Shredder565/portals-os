/*
 * section.c - memory-mapped files and shared memory: the kernel half of
 * CreateFileMapping / OpenFileMapping / MapViewOfFile(Ex) / UnmapViewOfFile
 * / FlushViewOfFile (system calls WF_SECTION_* / WF_*_VIEW, files_abi.h).
 *
 * A section object (a handle) names a segment: the pages of one file (all
 * sections of the same file share it, so every process mapping that file
 * sees the same physical pages) or of nothing (pagefile-backed shared
 * memory, found by name). Pages come in on demand: a fault on a view page
 * (src/mm.c sends it here) reads that page of the file through the VFS and
 * block cache. Views map the segment's frames themselves; FILE_MAP_COPY
 * views map them read-only and give the process its own copy on the first
 * write. Dirty pages are found by the page tables' dirty bits and written
 * back to the file on FlushViewOfFile, UnmapViewOfFile, when the last
 * section handle and view go, and before a ReadFile of the same file;
 * WriteFile updates pages already in memory (so both stay coherent).
 *
 * src/mm.c provides: views are MEM_MAPPED regions whose PTEs carry SW_VIEW
 * (uvm_alloc), uvm_view_set (install a page), uvm_view_harvest (dirty
 * bits), uvm_free(UVM_FREE_VIEW); it calls mmview_fault on a fault and
 * mmview_exit when a process's address space goes.
 */
#include "core.h"
#include "../fs.h"
#include "files_abi.h"

#define ERROR_FILE_NOT_FOUND     2
#define ERROR_ACCESS_DENIED      5
#define ERROR_INVALID_HANDLE     6
#define ERROR_NOT_ENOUGH_MEMORY  8
#define ERROR_NOT_SUPPORTED      50
#define ERROR_INVALID_PARAMETER  87
#define ERROR_ALREADY_EXISTS     183
#define ERROR_INVALID_ADDRESS    487
#define ERROR_NOACCESS           998
#define ERROR_FILE_INVALID       1006
#define ERROR_MAPPED_ALIGNMENT   1132

#define MEM_MAPPED       0x40000
#define UVM_FREE_VIEW    0x80000000u
#define UVM_VIEW_W       1
#define UVM_VIEW_PRIVATE 2
int uvm_view_set(process_t *p, u64 va, u64 frame, int flags);         /* src/mm.c */
u64 page_alloc_user(void);
u32 image_reclaim(u32 want);                                          /* src/image.c */
int uvm_view_harvest(process_t *p, u64 va, u64 n, u8 *dirty);
u32 winfile_handle_path(u64 h, char *path, u32 size, u32 *access);   /* files_sys.c */
/* src/se.c: named sections have a security descriptor (lpSecurityAttributes, or the creator + SYSTEM +
 * administrators); opening one is an access check and the handle carries what was granted
 * (SECTION_QUERY 1, MAP_WRITE 2, MAP_READ 4, MAP_EXECUTE 8). */
typedef struct { u32 read, write, execute, all; } se_mapping_;
extern const se_mapping_ se_map_section;
u32 se_check(const void *sd, u32 len, u32 desired, const se_mapping_ *m, u32 *granted) __attribute__((weak));
u8 *se_new_object_sd(u32 *len, int everyone) __attribute__((weak));
int se_priv_enabled(u32 luid) __attribute__((weak));
u32 se_sd_merge(const void *old, u32 oldlen, const void *nsd, u32 nlen, u32 info, void *out, u32 max);
#define SECTION_ALL 0xF001Fu

#define FILE_MAP_COPY    0x01
#define FILE_MAP_WRITE   0x02
#define FILE_MAP_READ    0x04
#define FILE_MAP_EXECUTE 0x20
#define SEC_IMAGE        0x01000000
#define PG               4096ull
#define MAX_SECTION      (4ull << 30)

typedef struct segment {
    struct segment *next;
    int refs;                          /* sections + views */
    char *path;                        /* file-backed: its full path; NULL: pagefile-backed */
    vfs_file *f;                       /* our own handle on the file */
    int fwrite;                        /* f may write */
    u64 size, npages;
    u64 *pages;                        /* frame of each page (0: not in memory yet) */
    u8  *dirty;
} segment_t;

typedef struct section {
    kobj_ext x;
    segment_t *seg;
    u64 size;
    u32 prot;                          /* PAGE_* */
    char name[128];                    /* "" = unnamed */
    struct section *next;              /* named sections */
    u8 *sd; u32 sdlen;                 /* named: who may open it (NULL: no check) */
} section_t;

typedef struct view {
    struct view *next;
    process_t *p;
    u64 base, size, off;               /* off: byte offset in the segment */
    segment_t *seg;
    int write, copy;
} view_t;

static sg_lock_t sec_lk;               /* everything here; taken before the VFS lock */
static segment_t *segs;
static section_t *named;
static view_t *views;

/* ---- segments ---------------------------------------------------------------- */
static int seg_grow(segment_t *s, u64 size)
{
    u64 np = (size + PG - 1) / PG;
    if (np > s->npages) {
        u64 *pg = kzalloc(np * sizeof *pg);
        u8 *d = kzalloc(np);
        if (!pg || !d) { kfree(pg); kfree(d); return ERROR_NOT_ENOUGH_MEMORY; }
        if (s->npages) { memcpy(pg, s->pages, s->npages * sizeof *pg); memcpy(d, s->dirty, s->npages); }
        kfree(s->pages); kfree(s->dirty);
        s->pages = pg; s->dirty = d; s->npages = np;
    }
    if (size > s->size) s->size = size;
    return 0;
}

/* The frame of page pg (read from the file the first time). */
static u64 seg_page(segment_t *s, u64 pg)
{
    if (pg >= s->npages) return 0;
    if (s->pages[pg]) return s->pages[pg];
    u64 f = page_alloc_user();                                  /* zeroed */
    if (!f && image_reclaim(256)) f = page_alloc_user();
    if (!f) return 0;
    if (s->f) {
        vfs_info vi;
        u32 got;
        if (!vfs_fstat(s->f, &vi) && pg * PG < vi.size) {
            u32 n = vi.size - pg * PG < PG ? (u32)(vi.size - pg * PG) : (u32)PG;
            if (vfs_seek(s->f, (long long)(pg * PG), VFS_SEEK_SET, NULL) || vfs_read(s->f, phys_to_virt(f), n, &got)) {
                page_free(f, 1);
                return 0;
            }
        }
    }
    s->pages[pg] = f;
    return f;
}

/* Collect the dirty bits of every view of s into s->dirty. */
static void seg_harvest(segment_t *s)
{
    for (view_t *v = views; v; v = v->next) {
        if (v->seg != s || v->copy) continue;
        u64 n = v->size / PG;
        u8 *d = kzalloc(n);
        if (!d) continue;
        if (uvm_view_harvest(v->p, v->base, n, d))
            for (u64 i = 0; i < n; i++) if (d[i]) s->dirty[v->off / PG + i] = 1;
        kfree(d);
    }
}

/* Write dirty pages [from, to) back to the file. */
static u32 seg_writeback(segment_t *s, u64 from, u64 to)
{
    if (!s->f || !s->fwrite) return 0;
    seg_harvest(s);
    u32 err = 0;
    if (to > s->npages) to = s->npages;
    for (u64 pg = from; pg < to; pg++) {
        if (!s->dirty[pg] || !s->pages[pg]) continue;
        u64 off = pg * PG;
        if (off >= s->size) { s->dirty[pg] = 0; continue; }
        u32 n = s->size - off < PG ? (u32)(s->size - off) : (u32)PG, done;
        int e = vfs_seek(s->f, (long long)off, VFS_SEEK_SET, NULL);
        if (!e) e = vfs_write(s->f, phys_to_virt(s->pages[pg]), n, &done);
        if (e) err = (u32)e; else s->dirty[pg] = 0;
    }
    return err;
}

static void seg_unref(segment_t *s)
{
    if (--s->refs > 0) return;
    seg_writeback(s, 0, s->npages);
    for (segment_t **pp = &segs; *pp; pp = &(*pp)->next) if (*pp == s) { *pp = s->next; break; }
    if (s->f) vfs_close(s->f);
    for (u64 i = 0; i < s->npages; i++) if (s->pages[i]) page_free(s->pages[i], 1);
    kfree(s->pages); kfree(s->dirty); kfree(s->path); kfree(s);
}

static segment_t *seg_of_path(const char *path)
{
    for (segment_t *s = segs; s; s = s->next) if (s->path && fs_name_eq(s->path, path)) return s;
    return NULL;
}

/* ---- the file API's side (files_sys.c): keep ReadFile/WriteFile coherent ---------- */
void mmsec_before_read(const char *path)
{
    if (!segs) return;
    sg_lock(&sec_lk);
    segment_t *s = seg_of_path(path);
    if (s) seg_writeback(s, 0, s->npages);
    sg_unlock(&sec_lk);
}

void mmsec_after_write(const char *path, u64 off, const void *buf, u32 len)
{
    if (!segs) return;
    sg_lock(&sec_lk);
    segment_t *s = seg_of_path(path);
    for (u64 pg = s ? off / PG : 0; s && pg < s->npages && pg * PG < off + len; pg++) {
        if (!s->pages[pg]) continue;
        u64 a = pg * PG > off ? pg * PG : off, b = (pg + 1) * PG < off + len ? (pg + 1) * PG : off + len;
        memcpy((u8 *)phys_to_virt(s->pages[pg]) + (a - pg * PG), (const u8 *)buf + (a - off), b - a);
    }
    sg_unlock(&sec_lk);
}

/* ---- faults and process exit (src/mm.c) ------------------------------------------- */
int mmview_fault(process_t *p, u64 addr, int write)
{
    sg_lock(&sec_lk);
    int ok = 0;
    view_t *v = views;
    while (v && !(v->p == p && addr >= v->base && addr < v->base + v->size)) v = v->next;
    if (v && (!write || v->write || v->copy)) {
        u64 pg = (addr - v->base + v->off) / PG;
        u64 frame = pg < v->seg->npages ? seg_page(v->seg, pg) : 0;
        if (frame && write && v->copy) {                        /* copy-on-write: a page of its own */
            u64 own = page_alloc_user();
            if (!own && image_reclaim(256)) own = page_alloc_user();
            if (own) {
                memcpy(phys_to_virt(own), phys_to_virt(frame), PG);
                if (uvm_view_set(p, addr, own, UVM_VIEW_PRIVATE)) page_free(own, 1);   /* (another thread was first) */
                ok = 1;                                         /* look at the page again */
            }
        } else if (frame) ok = uvm_view_set(p, addr, frame, v->write ? UVM_VIEW_W : 0) == 0;
    }
    sg_unlock(&sec_lk);
    return ok;
}

void mmview_exit(process_t *p)
{
    if (!views) return;
    sg_lock(&sec_lk);
    for (view_t **pp = &views; *pp; ) {
        view_t *v = *pp;
        if (v->p != p) { pp = &v->next; continue; }
        segment_t *s = v->seg;
        seg_harvest(s);                                          /* its writes count before it goes */
        *pp = v->next;
        kfree(v);
        seg_unref(s);
    }
    sg_unlock(&sec_lk);
}

/* ---- section objects ------------------------------------------------------------------ */
static void sec_destroy(kobj_ext *x)
{
    section_t *sc = (section_t *)x;
    sg_lock(&sec_lk);
    for (section_t **pp = &named; *pp; pp = &(*pp)->next) if (*pp == sc) { *pp = sc->next; break; }
    if (sc->seg) seg_unref(sc->seg);
    sg_unlock(&sec_lk);
    kfree(sc->sd);
    kfree(sc);
}

static section_t *sec_get(u64 h)
{
    kobj *k = handle_get(current_process(), h, OBJ_EXT);
    if (!k) return NULL;
    if (((kobj_ext *)k)->destroy != sec_destroy) { kobj_unref(k); return NULL; }
    return (section_t *)k;
}

/* "Local\\x", "Global\\x" and "x" are the same name here (one session). */
static const char *plain_name(const char *n)
{
    if (!strncmp(n, "Local\\", 6)) return n + 6;
    if (!strncmp(n, "Global\\", 7)) return n + 7;
    return n;
}

/* A named section with a reference taken (only if it is still alive). */
static section_t *find_named(const char *name)
{
    for (section_t *sc = named; sc; sc = sc->next) {
        if (!fs_name_eq(sc->name, name)) continue;
        int r = sc->x.h.refs;
        while (r > 0 && !__atomic_compare_exchange_n(&sc->x.h.refs, &r, r + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { }
        if (r > 0) return sc;
    }
    return NULL;
}

static u32 new_handle(section_t *sc, u64 uout, u32 access)
{
    u64 h = handle_add_access(current_process(), &sc->x.h, access);
    kobj_unref(&sc->x.h);
    if (!h) return 4;
    if (copy_to_user((void *)uout, &h, 8)) { handle_close(current_process(), h); return ERROR_NOACCESS; }
    return 0;
}

static int prot_ok(u32 prot)
{
    switch (prot & 0xFF) { case 0x02: case 0x04: case 0x08: case 0x20: case 0x40: case 0x80: return 1; }
    return 0;
}
static int prot_writes(u32 prot) { return (prot & 0xFF) == 0x04 || (prot & 0xFF) == 0x40; }

#define ARGS u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6

/* (file handle or 0 / ~0, PAGE_* | SEC_*, size, name or 0, u64 *handle) */
static u64 sys_section_create(ARGS)
{
    (void)a6;
    u64 hfile = a1 == ~0ull ? 0 : a1, size = a3;
    u32 prot = (u32)a2;
    char *name = NULL, *path = NULL;
    int global = 0;
    if (!prot_ok(prot)) return ERROR_INVALID_PARAMETER;
    if (prot & SEC_IMAGE) return ERROR_NOT_SUPPORTED;               /* the loader maps images */
    if (size > MAX_SECTION) return ERROR_NOT_ENOUGH_MEMORY;
    u32 e = 0, access = 0;
    if (a4) {
        char *tmp = kmalloc(256);
        if (!tmp) return ERROR_NOT_ENOUGH_MEMORY;
        int n = strncpy_from_user(tmp, (const char *)a4, 256);
        if (n < 0) { kfree(tmp); return ERROR_NOACCESS; }
        if (n >= 127 || !n) { kfree(tmp); return n ? ERROR_INVALID_PARAMETER : 0; }
        if (!strncmp(tmp, "Global\\", 7)) global = 1;
        name = kmalloc(128);
        if (name) strcpy(name, plain_name(tmp));
        kfree(tmp);
        if (!name) return ERROR_NOT_ENOUGH_MEMORY;
    }
    if (hfile) {
        path = kmalloc(VFS_PATH_MAX);
        if (!path) { kfree(name); return ERROR_NOT_ENOUGH_MEMORY; }
        e = winfile_handle_path(hfile, path, VFS_PATH_MAX, &access);
        if (!e && !(access & WF_A_READ)) e = ERROR_ACCESS_DENIED;
        if (!e && prot_writes(prot) && !(access & WF_A_WRITE)) e = ERROR_ACCESS_DENIED;
    } else if (!size) e = ERROR_INVALID_PARAMETER;
    if (e) { kfree(name); kfree(path); return e; }

    sg_lock(&sec_lk);
    section_t *sc = name && name[0] ? find_named(name) : NULL;
    if (sc) {                                                       /* it exists: another handle to it, if its descriptor allows */
        u32 want = 0x5 | (prot_writes(prot) ? 0x2 : 0) | ((prot & 0xF0) ? 0x8 : 0), granted = SECTION_ALL;
        if (se_check && sc->sd) e = se_check(sc->sd, sc->sdlen, want, &se_map_section, &granted);
        sg_unlock(&sec_lk);
        kfree(name); kfree(path);
        if (e) { kobj_unref(&sc->x.h); return ERROR_ACCESS_DENIED; }
        e = new_handle(sc, a5, granted);
        return e ? e : ERROR_ALREADY_EXISTS;
    }
    /* a new name in Global\: SeCreateGlobalPrivilege (services and administrators have it; a standard
     * user's programs share memory under Local\ or a plain name) */
    if (name && name[0] && global && se_priv_enabled && !se_priv_enabled(30)) { sg_unlock(&sec_lk); kfree(name); kfree(path); return ERROR_ACCESS_DENIED; }
    segment_t *s = path ? seg_of_path(path) : NULL;
    int fresh = 0;
    if (path) {
        vfs_info vi;
        int writes = prot_writes(prot);
        if (!s) {
            s = kzalloc(sizeof *s);
            if (!s) e = ERROR_NOT_ENOUGH_MEMORY;
            else { s->path = path; path = NULL; fresh = 1; }
        }
        if (!e && (!s->f || (writes && !s->fwrite))) {            /* (re)open: writable if this section writes */
            vfs_file *f;
            e = (u32)vfs_open(s->path, writes ? VFS_READ | VFS_WRITE : VFS_READ, VFS_OPEN_EXISTING, 0, &f);
            if (!e) { if (s->f) vfs_close(s->f); s->f = f; s->fwrite = writes; }
        }
        if (!e) e = (u32)vfs_fstat(s->f, &vi);
        if (!e) {
            if (!size) size = vi.size;
            if (!size) e = ERROR_FILE_INVALID;                      /* an empty file and no size */
            else if (size > vi.size) {                              /* the file grows to the section's size */
                if (!s->fwrite) e = ERROR_ACCESS_DENIED;
                else e = (u32)vfs_truncate(s->f, size);
            }
        }
    } else {
        s = kzalloc(sizeof *s);
        if (!s) e = ERROR_NOT_ENOUGH_MEMORY;
        fresh = 1;
    }
    if (!e) e = seg_grow(s, size);
    if (!e && !(sc = kzalloc(sizeof *sc))) e = ERROR_NOT_ENOUGH_MEMORY;
    if (e) {
        if (fresh && s) { if (s->f) vfs_close(s->f); kfree(s->pages); kfree(s->dirty); kfree(s->path); kfree(s); }
        sg_unlock(&sec_lk);
        kfree(name); kfree(path);
        return e;
    }
    if (fresh) { s->next = segs; segs = s; }
    s->refs++;
    obj_init(&sc->x.h, OBJ_EXT);
    sc->x.h.signaled = 1;
    sc->x.destroy = sec_destroy;
    sc->x.h.refs = 1;
    sc->seg = s; sc->size = size; sc->prot = prot;
    if (name && name[0]) {
        strcpy(sc->name, name); sc->next = named; named = sc;
        if (se_new_object_sd) sc->sd = se_new_object_sd(&sc->sdlen, 0);   /* lpSecurityAttributes, or the default */
    }
    sg_unlock(&sec_lk);
    kfree(name); kfree(path);
    return new_handle(sc, a5, SECTION_ALL);
}

/* (name, access, u64 *handle) */
static u64 sys_section_open(ARGS)
{
    (void)a4; (void)a5; (void)a6;
    char tmp[256];
    int n = a1 ? strncpy_from_user(tmp, (const char *)a1, sizeof tmp) : -1;
    if (n < 0) return a1 ? ERROR_NOACCESS : ERROR_INVALID_PARAMETER;
    /* FILE_MAP_* are the section rights, except FILE_MAP_COPY (query + read) and FILE_MAP_EXECUTE */
    u32 want = (u32)a2 & 0x1F000Eu, granted = SECTION_ALL, e = 0;
    if ((u32)a2 & FILE_MAP_COPY) want |= 0x5;
    if ((u32)a2 & FILE_MAP_EXECUTE) want |= 0x8;
    if ((u32)a2 & 0xF0000000u) want |= (u32)a2 & 0xF0000000u;
    if ((u32)a2 & 0x02000000u) want |= 0x02000000u;
    if (!want) want = 0x02000000u;                                  /* MAXIMUM_ALLOWED */
    sg_lock(&sec_lk);
    section_t *sc = find_named(plain_name(tmp));
    if (sc && se_check && sc->sd) e = se_check(sc->sd, sc->sdlen, want, &se_map_section, &granted);
    sg_unlock(&sec_lk);
    if (!sc) return ERROR_FILE_NOT_FOUND;
    if (e) { kobj_unref(&sc->x.h); return ERROR_ACCESS_DENIED; }
    return new_handle(sc, a3, granted);
}

/* (section, FILE_MAP_*, offset, size, u64 *base: in = wanted address or 0, out = the view) */
static u64 sys_map_view(ARGS)
{
    (void)a6;
    u64 want;
    if (copy_from_user(&want, (void *)a5, 8)) return ERROR_NOACCESS;
    section_t *sc = sec_get(a1);
    if (!sc) return ERROR_INVALID_HANDLE;
    u32 acc = (u32)a2, e = 0, hacc = handle_access(current_process(), a1);
    u64 off = a3, size = a4;
    int exec = !!(acc & FILE_MAP_EXECUTE), write = !!(acc & FILE_MAP_WRITE), copy = (acc & 0x1F) == FILE_MAP_COPY;
    /* what the handle was opened for */
    if ((write && !(hacc & 0x2)) || (!write && !(hacc & 0x4)) || (exec && !(hacc & 0x8))) { kobj_unref(&sc->x.h); return ERROR_ACCESS_DENIED; }
    if ((sc->prot & 0xFF) == 0x08 || (sc->prot & 0xFF) == 0x80) { if (write) { copy = 1; write = 0; } }   /* PAGE_WRITECOPY sections */
    else if (write && !prot_writes(sc->prot)) e = ERROR_ACCESS_DENIED;
    if (exec && !(sc->prot & 0xF0)) e = ERROR_ACCESS_DENIED;
    if (off & 0xFFFF) e = ERROR_MAPPED_ALIGNMENT;
    if (!e && off >= sc->size) e = ERROR_ACCESS_DENIED;
    if (!e && !size) size = sc->size - off;
    if (!e && size > sc->size - off) e = ERROR_ACCESS_DENIED;
    u32 vprot = copy ? (exec ? 0x80 : 0x08) : write ? (exec ? 0x40 : 0x04) : (exec ? 0x20 : 0x02);
    view_t *v = e ? NULL : kzalloc(sizeof *v);
    if (!e && !v) e = ERROR_NOT_ENOUGH_MEMORY;
    u64 base = 0;
    if (!e) {
        process_t *p = current_process();
        base = uvm_alloc(p, want, size, 0x3000 /* MEM_RESERVE | MEM_COMMIT */, vprot, MEM_MAPPED);
        if (!base || (want && base != (want & ~0xFFFFull))) {
            if (base) uvm_free(p, base, 0, 0x8000 | UVM_FREE_VIEW);
            e = want ? ERROR_INVALID_ADDRESS : ERROR_NOT_ENOUGH_MEMORY;
        }
    }
    if (!e) {
        sg_lock(&sec_lk);
        v->p = current_process(); v->base = base; v->size = (size + PG - 1) / PG * PG; v->off = off;
        v->seg = sc->seg; v->write = write; v->copy = copy;
        v->seg->refs++;
        v->next = views; views = v;
        sg_unlock(&sec_lk);
        if (copy_to_user((void *)a5, &base, 8)) e = ERROR_NOACCESS;
    } else kfree(v);
    kobj_unref(&sc->x.h);
    return e;
}

static view_t *view_at(process_t *p, u64 a, view_t ***where)
{
    for (view_t **pp = &views; *pp; pp = &(*pp)->next)
        if ((*pp)->p == p && a >= (*pp)->base && a < (*pp)->base + (*pp)->size) { if (where) *where = pp; return *pp; }
    return NULL;
}

/* (any address in the view) */
static u64 sys_unmap_view(ARGS)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    process_t *p = current_process();
    sg_lock(&sec_lk);
    view_t **pp, *v = view_at(p, a1, &pp);
    if (!v) { sg_unlock(&sec_lk); return ERROR_INVALID_ADDRESS; }
    segment_t *s = v->seg;
    seg_harvest(s);
    *pp = v->next;
    uvm_free(p, v->base, 0, 0x8000 | UVM_FREE_VIEW);
    seg_writeback(s, v->off / PG, (v->off + v->size) / PG);
    kfree(v);
    seg_unref(s);
    sg_unlock(&sec_lk);
    return 0;
}

/* (address, size: 0 = to the end of the view) */
static u64 sys_flush_view(ARGS)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    process_t *p = current_process();
    sg_lock(&sec_lk);
    view_t *v = view_at(p, a1, NULL);
    u32 e = ERROR_INVALID_ADDRESS;
    if (v) {
        u64 from = (a1 - v->base) / PG, to = a2 ? (a1 - v->base + a2 + PG - 1) / PG : v->size / PG;
        if (to > v->size / PG) to = v->size / PG;
        e = seg_writeback(v->seg, v->off / PG + from, v->off / PG + to);
    }
    sg_unlock(&sec_lk);
    return e;
}

/* se.c Get/SetKernelObjectSecurity on a section handle: 0 / a Windows error, ~0 = not a section */
u32 section_security(kobj *o, int set, u32 info, u8 *sd, u32 *len, u32 max, u32 hacc)
{
    if (o->type != OBJ_EXT || ((kobj_ext *)o)->destroy != sec_destroy) return ~0u;
    section_t *sc = (section_t *)o;
    u32 need = !set ? 0x20000u : ((info & 4) ? 0x40000u : 0) | ((info & 3) ? 0x80000u : 0), e = 0;
    sg_lock(&sec_lk);
    if (!sc->sd) e = ERROR_INVALID_HANDLE;                          /* unnamed sections have no descriptor */
    else if ((hacc & need) != need && se_check && se_check(sc->sd, sc->sdlen, need, &se_map_section, &(u32){ 0 })) e = ERROR_ACCESS_DENIED;
    else if (!set) { if (sc->sdlen <= max) { memcpy(sd, sc->sd, sc->sdlen); *len = sc->sdlen; } else e = 122; }
    else {
        u8 *m = kmalloc(2048);
        u32 ml = m ? se_sd_merge(sc->sd, sc->sdlen, sd, *len, info, m, 2048) : 0;
        if (!ml || ml > 2048) { kfree(m); e = 1338; }
        else { kfree(sc->sd); sc->sd = m; sc->sdlen = ml; }
    }
    sg_unlock(&sec_lk);
    return e;
}

static int section_init(void)
{
    static const struct { u32 nr; ksyscall_fn fn; } tab[] = {
        { WF_SECTION_CREATE, sys_section_create }, { WF_SECTION_OPEN, sys_section_open },
        { WF_MAP_VIEW, sys_map_view }, { WF_UNMAP_VIEW, sys_unmap_view }, { WF_FLUSH_VIEW, sys_flush_view },
    };
    int bad = 0;
    for (unsigned i = 0; i < sizeof tab / sizeof tab[0]; i++) if (ksyscall_register(tab[i].nr, tab[i].fn)) bad++;
    if (bad) klog("section", "%d system call numbers were taken\n", bad);
    return bad ? -1 : 0;
}
static driver_t section_driver = { "win32-sections", section_init, NULL };
KAPI_DRIVER(section_driver);
