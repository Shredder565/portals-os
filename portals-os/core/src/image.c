/*
 * image.c - program images (.exe and .dll files) mapped into processes.
 *
 * A program is not copied into memory when it starts. Its file is opened
 * and checked once (image_open), and the process gets a region whose pages
 * come in when they are touched (image_fault, called by mm.c):
 *
 *   - the pages of a file are read into frames that belong to the image
 *     (img_t.pages, 16 pages at a time) and are shared, read-only, by every
 *     process that runs it;
 *   - a write to a page of a writable section - or to any page a program
 *     made writable with VirtualProtect - gives that process a copy of its
 *     own (copy-on-write);
 *   - an image that is not at its preferred address has a delta: the pages
 *     with relocations in them become private copies with the relocations
 *     applied when they are first touched, all others stay shared;
 *   - page rights come from the sections (code read + execute, data never
 *     executable).
 *
 * The frames of an image are only a cache of its file: when memory runs
 * low, image_reclaim() takes back those that were not used lately, and the
 * next touch reads them again. So a program can be bigger than the free
 * memory. If the file cannot be read any more (a stick was pulled out), the
 * thread gets STATUS_IN_PAGE_ERROR, like on Windows.
 *
 * While an image is mapped its file stays open: it can be renamed, but not
 * written to or deleted (files_sys.c asks image_file_busy).
 *
 * portals.dll (embedded in the kernel) and files of the RAM disk are images
 * too; their "file" is in memory.
 */
#include "core.h"
#include "image.h"

/* the file systems (fs/vfs.c), if they are linked in */
typedef struct vfs_file vfs_file;
int vfs_open(const char *path, int access, int disposition, u32 attr, vfs_file **out) __attribute__((weak));
int vfs_read(vfs_file *f, void *buf, u32 len, u32 *done) __attribute__((weak));
int vfs_seek(vfs_file *f, long long off, int whence, u64 *newpos) __attribute__((weak));
int vfs_close(vfs_file *f) __attribute__((weak));

#pragma pack(push, 1)
typedef struct { u16 e_magic; u8 pad[58]; u32 e_lfanew; } dos_header;
typedef struct { u16 Machine, NumberOfSections; u32 TimeDateStamp, PointerToSymbolTable, NumberOfSymbols;
                 u16 SizeOfOptionalHeader, Characteristics; } file_header;
typedef struct { u32 VirtualAddress, Size; } data_dir;
typedef struct {
    u16 Magic; u8 MajorLinker, MinorLinker; u32 SizeOfCode, SizeOfInitData, SizeOfUninitData;
    u32 AddressOfEntryPoint, BaseOfCode; u64 ImageBase; u32 SectionAlignment, FileAlignment;
    u16 MajorOS, MinorOS, MajorImage, MinorImage, MajorSubsys, MinorSubsys;
    u32 Win32Version, SizeOfImage, SizeOfHeaders, CheckSum; u16 Subsystem, DllCharacteristics;
    u64 SizeOfStackReserve, SizeOfStackCommit, SizeOfHeapReserve, SizeOfHeapCommit;
    u32 LoaderFlags, NumberOfRvaAndSizes; data_dir dir[16];
} opt_header64;
typedef struct { u32 Signature; file_header fh; opt_header64 oh; } nt_headers;
typedef struct {                               /* PE32: a 32-bit program */
    u16 Magic; u8 MajorLinker, MinorLinker; u32 SizeOfCode, SizeOfInitData, SizeOfUninitData;
    u32 AddressOfEntryPoint, BaseOfCode, BaseOfData, ImageBase, SectionAlignment, FileAlignment;
    u16 MajorOS, MinorOS, MajorImage, MinorImage, MajorSubsys, MinorSubsys;
    u32 Win32Version, SizeOfImage, SizeOfHeaders, CheckSum; u16 Subsystem, DllCharacteristics;
    u32 SizeOfStackReserve, SizeOfStackCommit, SizeOfHeapReserve, SizeOfHeapCommit;
    u32 LoaderFlags, NumberOfRvaAndSizes; data_dir dir[16];
} opt_header32;
typedef struct { char Name[8]; u32 VirtualSize, VirtualAddress, SizeOfRawData, PointerToRawData;
                 u32 PtrReloc, PtrLines; u16 NReloc, NLines; u32 Characteristics; } section_header;
#pragma pack(pop)
#define DIR_RESOURCE 2
#define DIR_RELOC    5
#define SCN_EXECUTE  0x20000000u
#define SCN_WRITE    0x80000000u

#define MAX_HEADERS   (1024u * 1024)
#define MAX_IMAGE     0x7FFF0000u              /* SizeOfImage: under 2 GB, like Windows */
#define MAX_SECTIONS  96
#define MAX_RELOC     (64u * 1024 * 1024)
#define MAX_MANIFEST  (256u * 1024)
#define CLUSTER       16                       /* pages read at once */

typedef struct { u32 va, size, raw, rawsize, ch; } img_sec;     /* rawsize: bytes that come from the file */

struct image {
    struct image *next;
    int refs;                                  /* views + image_open references */
    char *path;                                /* full path (portals.dll: its name) */
    vfs_file *f;                               /* our handle on the file, or: */
    const u8 *mem;                             /* its contents in memory */
    u64 fsize;
    u8 *hdr; u32 hdrsize, nt_off;
    int is32;                                  /* PE32, i386 */
    u16 fch, subsystem, dllch;                 /* what the headers say, whichever kind they are */
    u32 entry, ndirs; data_dir dir[16];
    u64 pref, stack_reserve;
    u32 base_field, base_len;                  /* where ImageBase is (an RVA), and its size */
    int nsec; img_sec sec[MAX_SECTIONS];
    u32 size, npages;                          /* SizeOfImage, rounded up */
    u64 *pages;                                /* frame of each page, 0 = not in memory */
    u32 ncached;
    u8 *reloc; u32 relocsize;                  /* the relocation table (read when first needed) */
    u32 *relpage;                              /* page -> 1 + offset of its block in reloc, 0 = none */
    struct image_view *views;
};

struct image_view {
    struct image_view *next_in_proc, *next_in_image;
    process_t *p;
    image_t *im;
    u64 base;
    s64 delta;                                 /* base - preferred base */
};

static image_t *images;
static u8 *bounce;                             /* CLUSTER pages, for reading */
static volatile u64 cached_pages;              /* all images: what image_reclaim could free at most */
u64 image_cached_pages(void) { return cached_pages; }

static klock_t lk;                             /* everything here; held while the file is read */
static void lock(void) { klock(&lk); }
static void unlock(void) { kunlock(&lk); }

/* ---- reading ---------------------------------------------------------------------- */
static int read_at(image_t *im, u64 off, void *buf, u32 n)       /* 0 or -1 */
{
    if (off > im->fsize || n > im->fsize - off) return -1;
    if (im->mem) { memcpy(buf, im->mem + off, n); return 0; }
    if (vfs_seek(im->f, (long long)off, 0, NULL)) return -1;
    while (n) {
        u32 got = 0;
        if (vfs_read(im->f, buf, n, &got) || !got) return -1;
        buf = (u8 *)buf + got; n -= got;
    }
    return 0;
}

/* The contents of the image at [rva, rva + n) as the file gives them (no relocations). */
static int read_rva(image_t *im, u32 rva, u8 *buf, u32 n)
{
    memset(buf, 0, n);
    if (rva < im->hdrsize) memcpy(buf, im->hdr + rva, im->hdrsize - rva < n ? im->hdrsize - rva : n);
    for (int i = 0; i < im->nsec; i++) {
        const img_sec *s = &im->sec[i];
        u32 a = s->va > rva ? s->va : rva, e = s->va + s->rawsize, b = e < rva + n ? e : rva + n;
        if (a < b && read_at(im, (u64)s->raw + (a - s->va), buf + (a - rva), b - a)) return -1;
    }
    return 0;
}

/* The frame of page pg: *err = 0, IMG_E_IO or IMG_E_MEM. */
static u64 cached_page(image_t *im, u32 pg, int *err)
{
    *err = 0;
    if (pg >= im->npages) { *err = IMG_E_IO; return 0; }
    if (im->pages[pg]) return im->pages[pg];
    u32 first = pg & ~(CLUSTER - 1u), last = first + CLUSTER;
    if (last > im->npages) last = im->npages;
    while (first < pg && im->pages[first]) first++;               /* only what is missing around it */
    while (last > pg + 1 && im->pages[last - 1]) last--;
    if (image_low_memory()) { image_reclaim_locked(CLUSTER * 4); first = pg; last = pg + 1; }
    if (read_rva(im, first * 4096u, bounce, (last - first) * 4096u)) {
        first = pg; last = pg + 1;                                /* maybe only a neighbour is unreadable */
        if (read_rva(im, pg * 4096u, bounce, 4096)) { *err = IMG_E_IO; return 0; }
    }
    for (u32 i = first; i < last; i++) {
        if (im->pages[i]) continue;
        u64 f = page_alloc_user();
        if (!f && i == pg && image_reclaim_locked(CLUSTER * 4)) f = page_alloc_user();
        if (!f) continue;
        memcpy(phys_to_virt(f), bounce + (u64)(i - first) * 4096, 4096);
        im->pages[i] = f;
        im->ncached++;
        __atomic_add_fetch(&cached_pages, 1, __ATOMIC_RELAXED);
    }
    if (!im->pages[pg]) *err = IMG_E_MEM;
    return im->pages[pg];
}

/* ---- relocations ------------------------------------------------------------------- */
static int reloc_load(image_t *im)                                /* 0, or a Win32 error */
{
    if (im->relpage) return 0;
    const data_dir *d = &im->dir[DIR_RELOC];
    if (im->fch & 1) return 193;                                  /* IMAGE_FILE_RELOCS_STRIPPED */
    u32 size = im->ndirs > DIR_RELOC ? d->Size : 0;
    if (size > MAX_RELOC || (u64)d->VirtualAddress + size > im->size) return 193;
    u8 *r = kmalloc((u64)size + 16);
    u32 *map = kzalloc((u64)im->npages * sizeof *map);
    if (!r || !map) { kfree(r); kfree(map); return 8; }
    for (u32 o = 0; o < size; ) {
        u32 n = size - o < 65536 ? size - o : 65536;
        if (read_rva(im, d->VirtualAddress + o, r + o, n)) { kfree(r); kfree(map); return 30; }
        o += n;
    }
    for (u32 o = 0; o + 8 <= size; ) {
        u32 page = *(u32 *)(r + o), bsize = *(u32 *)(r + o + 4);
        if (bsize < 8 || bsize > size - o) break;
        if (!(page & 4095) && page / 4096 < im->npages && !map[page / 4096]) map[page / 4096] = o + 1;
        o += (bsize + 3) & ~3u;
    }
    im->reloc = r; im->relocsize = size; im->relpage = map;
    return 0;
}

/* Does page pg change when the image moves? (a value may begin on the page before) */
static int page_has_relocs(image_t *im, u32 pg)
{
    u32 field = im->base_field;
    if (field / 4096 == pg || (field + im->base_len - 1) / 4096 == pg || im->relpage[pg]) return 1;
    if (!pg || !im->relpage[pg - 1]) return 0;
    const u8 *b = im->reloc + im->relpage[pg - 1] - 1;
    for (u32 i = 0, n = (*(u32 *)(b + 4) - 8) / 2; i < n; i++) {
        u16 e = ((const u16 *)(b + 8))[i];
        if (((e >> 12) == 10 && (e & 4095) > 4088) || ((e >> 12) == 3 && (e & 4095) > 4092)) return 1;
    }
    return 0;
}

/* Add delta to the value at rva, but change only the bytes on page pg (buf = that page, already
 * as in the file; the rest of a value that crosses the edge comes from the neighbour's page). */
static int fix_value(image_t *im, u32 pg, u8 *buf, u32 rva, u32 n, u64 delta)
{
    u32 start = pg * 4096u;
    if (rva + n > im->size) return 0;
    if (rva >= start && rva + n <= start + 4096) {
        if (n == 8) *(u64 *)(buf + (rva - start)) += delta; else *(u32 *)(buf + (rva - start)) += (u32)delta;
        return 0;
    }
    u8 v[8];
    u32 other = rva < start ? pg - 1 : pg + 1;
    int err;
    u64 f = cached_page(im, other, &err);
    if (!f) return err;
    const u8 *o = phys_to_virt(f);
    for (u32 i = 0; i < n; i++) { u32 a = rva + i; v[i] = a / 4096 == pg ? buf[a & 4095] : o[a & 4095]; }
    if (n == 8) *(u64 *)v += delta; else *(u32 *)v += (u32)delta;
    for (u32 i = 0; i < n; i++) if ((rva + i) / 4096 == pg) buf[(rva + i) & 4095] = v[i];
    return 0;
}

static int relocate_page(image_t *im, u32 pg, u8 *buf, s64 delta)
{
    int err = 0;
    for (u32 q = pg ? pg - 1 : 0; q <= pg && !err; q++) {
        if (!im->relpage[q]) continue;
        for (u32 o = im->relpage[q] - 1; !err && o + 8 <= im->relocsize; ) {     /* (a page may have several blocks) */
            const u8 *b = im->reloc + o;
            u32 bsize = *(const u32 *)(b + 4);
            if (*(const u32 *)b != q * 4096u || bsize < 8 || bsize > im->relocsize - o) break;
            for (u32 i = 0; i < (bsize - 8) / 2 && !err; i++) {
                u16 e = ((const u16 *)(b + 8))[i];
                u32 type = e >> 12, n = type == 10 ? 8 : type == 3 ? 4 : 0, rva = q * 4096u + (e & 4095);   /* DIR64, HIGHLOW */
                if (n && (q == pg || rva + n > pg * 4096u)) err = fix_value(im, pg, buf, rva, n, (u64)delta);
            }
            o += (bsize + 3) & ~3u;
        }
    }
    u32 field = im->base_field;                                   /* the header says where it is, like on Windows */
    if (!err && (field / 4096 == pg || (field + im->base_len - 1) / 4096 == pg)) err = fix_value(im, pg, buf, field, im->base_len, (u64)delta);
    return err;
}

/* ---- faults (mm.c, thread context, no locks held) --------------------------------------- */
int image_fault(process_t *p, u64 addr, int write)
{
    if (!p->images) return IMG_E_NOT_MINE;
    lock();
    struct image_view *v = p->images;
    while (v && !(addr >= v->base && addr < v->base + (u64)v->im->npages * 4096)) v = v->next_in_proc;
    if (!v) { unlock(); return IMG_E_NOT_MINE; }
    image_t *im = v->im;
    u32 pg = (u32)((addr - v->base) >> 12);
    int err, fix = v->delta && page_has_relocs(im, pg);
    u64 frame = cached_page(im, pg, &err);
    if (frame && (write || fix)) {                                /* a page of its own */
        u64 own = page_alloc_user();
        if (!own && image_reclaim_locked(CLUSTER * 4)) {
            own = page_alloc_user();
            frame = own ? cached_page(im, pg, &err) : 0;          /* (it may have been taken back) */
        }
        if (!own) err = IMG_E_MEM;
        else if (frame) {
            memcpy(phys_to_virt(own), phys_to_virt(frame), 4096);
            if (fix) err = relocate_page(im, pg, phys_to_virt(own), v->delta);
        }
        if (err || uvm_view_set(p, addr, own, UVM_VIEW_PRIVATE)) { if (own) page_free(own, 1); }   /* (not a view page any more: another thread was first) */
    } else if (frame) {
        uvm_view_set(p, addr, frame, 0);
        u32 a = pg & ~(CLUSTER - 1u);                             /* map its neighbours too, if they are here */
        for (u32 i = a; i < a + CLUSTER && i < im->npages; i++)
            if (i != pg && im->pages[i] && !(v->delta && page_has_relocs(im, i)))
                uvm_view_set(p, v->base + (u64)i * 4096, im->pages[i], UVM_VIEW_NEW);
    }
    unlock();
    return err;
}

/* ---- taking memory back ------------------------------------------------------------------- */
/* Free up to `want` pages of the caches (lock held): first those no process touched since the
 * last time, then any. Returns how many. */
u32 image_reclaim_locked(u32 want)
{
    static image_t *hand;                                         /* where to go on */
    static u32 hand_pg;
    u64 list = 0;
    u32 got = 0;
    for (int pass = 0; pass < 2 && got < want; pass++) {
        image_t *im = images;
        for (image_t *q = images; q; q = q->next) if (q == hand) im = q;
        if (im != hand) hand_pg = 0;
        int n = 0;
        for (image_t *q = images; q; q = q->next) n++;
        for (; n >= 0 && im && got < want; n--) {
            for (; hand_pg < im->npages && got < want; hand_pg++) {
                u64 f = im->pages[hand_pg];
                if (!f) continue;
                int used = 0;
                for (struct image_view *v = im->views; v; v = v->next_in_image)
                    used |= uvm_view_evict(v->p, v->base + (u64)hand_pg * 4096, f, pass);
                if (used && !pass) continue;
                im->pages[hand_pg] = 0;
                im->ncached--;
                __atomic_sub_fetch(&cached_pages, 1, __ATOMIC_RELAXED);
                *(u64 *)phys_to_virt(f) = list;                   /* freed after the TLBs forgot them; nobody can see it now but through a TLB */
                list = f;
                got++;
            }
            if (hand_pg >= im->npages) { im = im->next ? im->next : images; hand_pg = 0; }
            hand = im;
        }
    }
    if (list) tlb_shootdown(NULL);
    while (list) { u64 f = list; list = *(u64 *)phys_to_virt(f); page_free(f, 1); }
    return got;
}

u32 image_reclaim(u32 want)
{
    if (!cached_pages) return 0;
    lock();
    u32 r = image_reclaim_locked(want);
    unlock();
    return r;
}

/* ---- opening and checking a file ------------------------------------------------------------ */
static void image_free(image_t *im)
{
    if (im->f) vfs_close(im->f);
    if (im->pages) for (u32 i = 0; i < im->npages; i++) if (im->pages[i]) { page_free(im->pages[i], 1); __atomic_sub_fetch(&cached_pages, 1, __ATOMIC_RELAXED); }
    kfree(im->pages); kfree(im->hdr); kfree(im->reloc); kfree(im->relpage); kfree(im->path);
    kfree(im);
}

static void unref_locked(image_t *im)
{
    if (--im->refs > 0) return;
    for (image_t **pp = &images; *pp; pp = &(*pp)->next) if (*pp == im) { *pp = im->next; break; }
    image_free(im);
}
void image_close(image_t *im) { if (im) { lock(); unref_locked(im); unlock(); } }

#define BAD(...) do { kprintf("[portals] %s: ", name); kprintf(__VA_ARGS__); kprintf("\n"); return 193; } while (0)

/* Read the headers and see whether this can be mapped: 0, or a Win32 error. */
static int image_parse(image_t *im, const char *name)
{
    dos_header dos;
    nt_headers *nt = kmalloc(sizeof *nt);
    if (!nt) return 8;
    int r = 0;
    memset(nt, 0, sizeof *nt);
    if (im->fsize < sizeof dos || read_at(im, 0, &dos, sizeof dos) || dos.e_magic != 0x5A4D) { kfree(nt); BAD("not an executable (no MZ header)"); }
    if (im->fsize < sizeof *nt || dos.e_lfanew > im->fsize - sizeof *nt || dos.e_lfanew > MAX_HEADERS || (dos.e_lfanew & 3) ||
        read_at(im, dos.e_lfanew, nt, sizeof *nt)) {
        u16 sig = 0;
        if (im->fsize >= sizeof dos && dos.e_lfanew < im->fsize - 2) read_at(im, dos.e_lfanew, &sig, 2);
        kfree(nt);
        if (sig == 0x454E) BAD("a 16-bit Windows program: they do not run on 64-bit systems");
        BAD("bad PE header offset");
    }
    file_header fh = nt->fh;
    opt_header64 oh = nt->oh;
    opt_header32 o32 = *(const opt_header32 *)&nt->oh;
    u32 sig = nt->Signature;
    kfree(nt);
    if ((u16)sig == 0x454E) BAD("a 16-bit Windows program: they do not run on 64-bit systems");
    if (sig != 0x00004550) BAD("no PE signature");
    if (fh.Machine == 0x14C && oh.Magic == 0x10B) {
        im->is32 = 1;
        oh.AddressOfEntryPoint = o32.AddressOfEntryPoint; oh.ImageBase = o32.ImageBase;      /* (what lies elsewhere in this kind) */
        oh.SizeOfStackReserve = o32.SizeOfStackReserve;
        oh.NumberOfRvaAndSizes = o32.NumberOfRvaAndSizes; memcpy(oh.dir, o32.dir, sizeof oh.dir);
        if (fh.Characteristics & 0x1000) BAD("a driver, not a program");
    } else if (fh.Machine != 0x8664 || oh.Magic != 0x20B) BAD("a program for another processor (machine 0x%x)", fh.Machine);
    u32 sect = dos.e_lfanew + 24 + fh.SizeOfOptionalHeader, sa = oh.SectionAlignment, fa = oh.FileAlignment;
    if (!oh.SizeOfImage || oh.SizeOfImage > MAX_IMAGE || !oh.SizeOfHeaders || oh.SizeOfHeaders > im->fsize || oh.SizeOfHeaders > MAX_HEADERS ||
        oh.SizeOfHeaders > oh.SizeOfImage || fh.SizeOfOptionalHeader < (im->is32 ? 96 : 112) || fh.NumberOfSections > MAX_SECTIONS ||
        (u64)sect + fh.NumberOfSections * sizeof(section_header) > oh.SizeOfHeaders ||
        !sa || (sa & (sa - 1)) || !fa || (fa & (fa - 1)) || fa > sa || oh.AddressOfEntryPoint >= oh.SizeOfImage) BAD("bad image size");
    im->hdrsize = oh.SizeOfHeaders;
    im->nt_off = dos.e_lfanew;
    im->npages = (oh.SizeOfImage + 4095) / 4096;
    im->size = im->npages * 4096;
    im->fch = fh.Characteristics; im->subsystem = oh.Subsystem; im->dllch = oh.DllCharacteristics;
    im->entry = oh.AddressOfEntryPoint; im->pref = oh.ImageBase; im->stack_reserve = oh.SizeOfStackReserve;
    /* the directories there are: as many as the header says, and as fit into it */
    u32 dirs_at = im->is32 ? 96 : 112, room = (fh.SizeOfOptionalHeader - dirs_at) / 8;
    im->ndirs = oh.NumberOfRvaAndSizes > 16 ? 16 : oh.NumberOfRvaAndSizes;
    if (im->ndirs > room) im->ndirs = room;
    memcpy(im->dir, oh.dir, im->ndirs * sizeof(data_dir));
    im->base_field = im->nt_off + 24 + (im->is32 ? 28 : 24);
    im->base_len = im->is32 ? 4 : 8;
    im->hdr = kmalloc(im->hdrsize < sizeof(nt_headers) + dos.e_lfanew ? sizeof(nt_headers) + dos.e_lfanew : im->hdrsize);
    im->pages = kzalloc((u64)im->npages * 8);
    if (!im->hdr || !im->pages) return 8;
    if (read_at(im, 0, im->hdr, im->hdrsize)) return 30;             /* ERROR_READ_FAULT */
    if (oh.NumberOfRvaAndSizes > 16) *(u32 *)(im->hdr + im->nt_off + 24 + dirs_at - 4) = 16;
    const section_header *h = (const section_header *)(im->hdr + sect);
    u32 end = 0;
    for (int i = 0; i < fh.NumberOfSections; i++) {
        u32 raw = h[i].SizeOfRawData, vsz = h[i].VirtualSize ? h[i].VirtualSize : raw, off = h[i].PointerToRawData;
        if (sa >= 4096) off &= ~0x1FFu;                              /* as Windows rounds it */
        if (!off) raw = 0;
        u32 whole = (vsz + 4095) & ~4095u;                           /* the last page is mapped whole */
        if (raw > whole && whole >= vsz) raw = whole;
        if (sa < 4096 && raw > vsz) raw = vsz;
        if (!vsz && !raw) continue;
        if ((h[i].VirtualAddress & (sa - 1)) || h[i].VirtualAddress < end || (u64)h[i].VirtualAddress + vsz > im->size ||
            (raw && (u64)off + raw > im->fsize)) { r = 193; kprintf("[portals] %s: section %d is outside the file or image (is the file complete?)\n", name, i); break; }
        end = h[i].VirtualAddress + vsz;
        if (raw > im->size - h[i].VirtualAddress) raw = im->size - h[i].VirtualAddress;
        im->sec[im->nsec++] = (img_sec){ h[i].VirtualAddress, vsz, off, raw, h[i].Characteristics };
    }
    return r;
}

/* The image of the file at full path `path` (or of mem[0..size) with that name). A reference is
 * returned: image_close. 0, or a Win32 error. name is for messages. */
int image_open(const char *path, const u8 *mem, u64 size, image_t **out)
{
    *out = NULL;
    const char *name = path;
    for (const char *q = path; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') name = q + 1;
    lock();
    if (!bounce) bounce = kmalloc(CLUSTER * 4096);
    for (image_t *im = images; im; im = im->next)
        if (!stricmp_(im->path, path) && im->mem == mem) { im->refs++; unlock(); *out = im; return 0; }
    image_t *im = bounce ? kzalloc(sizeof *im) : NULL;
    int r = im ? 0 : 8;
    if (im) {
        im->refs = 1;
        im->path = kmalloc(strlen(path) + 1);
        im->mem = mem; im->fsize = size;
        if (!im->path) r = 8; else strcpy(im->path, path);
        if (!r && !mem) {
            r = vfs_open && vfs_seek && vfs_read && vfs_close ? vfs_open(path, 1, 3, 0, &im->f) : 2;    /* VFS_READ, VFS_OPEN_EXISTING */
            if (!r) { u64 e = 0; r = vfs_seek(im->f, 0, 2, &e); im->fsize = e; }
        }
        if (!r) r = image_parse(im, name);
        if (r) { image_free(im); im = NULL; }
        else { im->next = images; images = im; }
    }
    unlock();
    *out = im;
    return r;
}

/* ---- mapping ------------------------------------------------------------------------------- */
/* Where a 32-bit program or DLL goes that says it may go anywhere (IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE): not always to the same
 * place, so that nobody can know its addresses beforehand. 256 places for programs, 4096 for DLLs; 0 = no luck. */
static u64 random_base(process_t *p, image_t *im, int is_exe)
{
    for (int tries = 0; tries < 8; tries++) {
        u64 r = rdtsc_() * 0x9E3779B97F4A7C15ull >> 40, a = is_exe ? 0x00400000 + (r & 0xFF) * 0x10000 : 0x60000000 + (r & 0xFFF) * 0x10000;
        a = uvm_alloc(p, WOW_BASE + a, im->size, MEM_RESERVE | MEM_COMMIT, 0x02, MEM_IMAGE);
        if (a) return a;
    }
    return 0;
}

int image_is32(image_t *im) { return im->is32; }

int image_map(process_t *p, image_t *im, int flags, image_info *ii)
{
    const char *name = im->path;
    int is_exe = flags & IMAGE_IS_EXE;
    for (const char *q = im->path; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') name = q + 1;
    if (is_exe && (im->fch & 0x2000)) BAD("is a DLL, not a program");
    if (is_exe && im->subsystem != 3 && im->subsystem != 2) BAD("subsystem %u is not a Windows program", im->subsystem);
    if (im->is32 != p->wow && !(flags & IMAGE_ANY_KIND)) return 193;    /* a 32-bit DLL in a 64-bit program, or the other way round */
    struct image_view *v = kzalloc(sizeof *v);
    if (!v) return 8;
    /* at the preferred address if possible, else anywhere (needs relocations) */
    u64 pref = im->pref + (p->wow ? WOW_BASE : 0), base = 0;
    if (p->wow && im->is32 && (im->dllch & 0x40) && !(im->fch & 1) && im->ndirs > DIR_RELOC && im->dir[DIR_RELOC].Size && !(flags & IMAGE_FIXED)) {
        lock();
        int e = reloc_load(im);
        unlock();
        if (!e) base = random_base(p, im, is_exe);
    }
    if (!base && pref >= p->va_min && pref + im->size <= p->va_max && pref + im->size > pref && !(pref & 0xFFFF))
        base = uvm_alloc(p, pref, im->size, MEM_RESERVE | MEM_COMMIT, 0x02, MEM_IMAGE);
    if (!base) {
        lock();
        int e = reloc_load(im);
        unlock();
        if (e == 193) { kfree(v); BAD("cannot load at its preferred address 0x%llx and has no relocations", im->pref); }
        base = e ? 0 : uvm_alloc(p, 0, im->size, MEM_RESERVE | MEM_COMMIT, 0x02, MEM_IMAGE);
        if (!base) { kfree(v); kprintf("[portals] %s: out of memory\n", name); return e ? e : 8; }
    }
    v->p = p; v->im = im; v->base = base; v->delta = (s64)(base - pref);
    lock();
    im->refs++;
    v->next_in_proc = p->images; p->images = v;
    v->next_in_image = im->views; im->views = v;
    unlock();
    for (int i = 0; i < im->nsec; i++) {
        int w = (im->sec[i].ch & SCN_WRITE) != 0, x = (im->sec[i].ch & SCN_EXECUTE) != 0;
        if (w || x) uvm_protect(p, base + im->sec[i].va, im->sec[i].size, x ? (w ? 0x40 : 0x20) : 0x04, NULL);
    }
    ii->base = base;
    ii->size = im->size;
    ii->entry = im->entry ? base + im->entry : 0;
    ii->stack_reserve = im->stack_reserve;
    ii->is32 = im->is32;
    ii->large = (im->fch & 0x20) != 0;
    return 0;
}

static void view_drop(struct image_view *v)                          /* lock held; v is off its process's list */
{
    for (struct image_view **pp = &v->im->views; *pp; pp = &(*pp)->next_in_image) if (*pp == v) { *pp = v->next_in_image; break; }
    unref_locked(v->im);
    kfree(v);
}

/* uvm_free releases the region at base: it takes the view first, clears the page tables, then
 * puts the view back to us (only then may the frames go). */
struct image_view *image_view_take(process_t *p, u64 base)
{
    struct image_view *v = NULL;
    lock();
    for (struct image_view **pp = &p->images; *pp; pp = &(*pp)->next_in_proc)
        if ((*pp)->base == base) { v = *pp; *pp = v->next_in_proc; break; }
    unlock();
    return v;
}
void image_view_put(struct image_view *v) { if (v) { lock(); view_drop(v); unlock(); } }

/* The process ends: its address space goes next. */
void image_exit(process_t *p)
{
    if (!p->images) return;
    lock();
    while (p->images) { struct image_view *v = p->images; p->images = v->next_in_proc; view_drop(v); }
    unlock();
}

/* The file of the image at addr (GetMappedFileName, tools): 0, or -1 if none. */
int image_path_at(process_t *p, u64 addr, char *out, size_t n)
{
    int r = -1;
    lock();
    for (struct image_view *v = p->images; v; v = v->next_in_proc)
        if (addr >= v->base && addr < v->base + v->im->size) { strncpy(out, v->im->path, n - 1); out[n - 1] = 0; r = 0; break; }
    unlock();
    return r;
}

/* ---- the manifest (se.c: requestedExecutionLevel) ------------------------------------------- */
static u32 rsrc_u32(image_t *im, u32 rva, int *bad)
{
    u32 v = 0;
    if ((u64)rva + 4 > im->size || read_rva(im, rva, (u8 *)&v, 4)) *bad = 1;
    return v;
}
/* The program's RT_MANIFEST resource, kmalloc'd; NULL if it has none. */
u8 *image_manifest(image_t *im, u32 *size)
{
    const data_dir *d = &im->dir[DIR_RESOURCE];
    *size = 0;
    if (im->ndirs <= DIR_RESOURCE || !d->Size) return NULL;
    u8 *out = NULL;
    int bad = 0;
    lock();
    u32 dir = 0, off = 0;
    for (int level = 0; level < 3 && !bad; level++) {                 /* type 24 / the first name / the first language */
        u32 cnt = rsrc_u32(im, d->VirtualAddress + dir + 12, &bad), named = cnt & 0xFFFF, n = named + (cnt >> 16), i = 0;
        if (n > 4096) n = 4096;
        if (level == 0) for (i = named; i < n && !bad; i++) if (rsrc_u32(im, d->VirtualAddress + dir + 16 + 8 * i, &bad) == 24) break;
        if (i >= n) { bad = 1; break; }
        off = rsrc_u32(im, d->VirtualAddress + dir + 16 + 8 * i + 4, &bad);
        if (!!(off >> 31) != (level < 2)) bad = 1;
        dir = off & 0x7FFFFFFF;
        if (dir > d->Size) bad = 1;
    }
    if (!bad) {
        u32 rva = rsrc_u32(im, d->VirtualAddress + dir, &bad), n = rsrc_u32(im, d->VirtualAddress + dir + 4, &bad);
        if (!bad && n && n <= MAX_MANIFEST && (u64)rva + n <= im->size && (out = kmalloc(n))) {
            if (read_rva(im, rva, out, n)) { kfree(out); out = NULL; } else *size = n;
        }
    }
    unlock();
    return out;
}

/* May this file be written to or deleted now? (files_sys.c) 1 = a program or DLL is running from it. */
int image_file_busy(const char *path)
{
    int r = 0;
    lock();
    for (image_t *im = images; im && !r; im = im->next) r = !im->mem && !stricmp_(im->path, path);
    unlock();
    return r;
}
/* The file was renamed while it runs (updaters do that). */
void image_file_renamed(const char *from, const char *to)
{
    lock();
    for (image_t *im = images; im; im = im->next)
        if (!im->mem && !stricmp_(im->path, from)) {
            char *n = kmalloc(strlen(to) + 1);
            if (n) { strcpy(n, to); kfree(im->path); im->path = n; }
        }
    unlock();
}
