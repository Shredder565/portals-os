/*
 * mm.c - memory: physical pages, page tables, address spaces, kernel heap.
 *
 * Physical pages: one bit per 4 KB page (1 = in use), built from the UEFI
 * memory map. Free at first: "conventional" memory above 1 MB. The
 * firmware's boot-services memory joins later (mm_release_boot_memory).
 * page_alloc() (kernel use) returns pages inside the identity map, so the
 * physical address is also the kernel pointer; page_alloc_any() (user
 * memory) returns pages anywhere, reached through the direct map.
 *
 * The kernel's view (the same in every address space, supervisor-only):
 *   0 .. ident_top (>= 4 GB)   identity map with 2 MB pages (split to 4 KB
 *                              where rights differ: page 0 unmapped, guard
 *                              pages under kernel stacks, the framebuffer
 *                              write-combining)
 *   DMAP_BASE ..               all RAM (direct map, no-execute)
 *   MMIO_BASE ..               map_mmio() windows (uncached / WC)
 * User space of each process: user_min (= ident_top) .. USER_TOP, with its
 * own page tables. Pages are committed lazily: a committed but untouched
 * page is a not-present PTE marked SW_COMMIT; the first touch allocates a
 * zeroed page (demand-zero). Stacks get SW_GUARD pages below them.
 *
 * Heap: kmalloc/kfree, a first-fit list of free blocks inside 1 MB arenas
 * taken from the page allocator; big requests get their own pages.
 *
 * Mapped views (MapViewOfFile, fs/win32/section.c): a VAD of type
 * MEM_MAPPED whose PTEs carry SW_VIEW. The frames belong to the section,
 * never to the process (decommit/as_destroy do not free them). A fault on
 * such a page (not present, or a write to a read-only one) goes to
 * mmview_fault() with the process lock dropped and interrupts on, because
 * it may read the file; it installs the page with uvm_view_set(). Dirty
 * pages are found by the PTE dirty bits (uvm_view_harvest). mmview_exit()
 * drops a dying process's views before its page tables go.
 *
 * Programs and DLLs (image.c) are mapped the same way: a VAD of type
 * MEM_IMAGE, SW_VIEW pages that image_fault() brings in, and private copies
 * where the process writes.
 *
 * Commit accounting: there is no page file, so a committed page must fit
 * into RAM. `unbacked` counts the committed private pages of all processes
 * that have no frame yet; a commit that would make them more than the free
 * memory (and what image.c could give back, less a reserve for the kernel)
 * fails, so touching committed memory normally does not. Thread stacks are
 * reserved whole and charged page by page, as they grow (SW_LAZY).
 */
#include "core.h"
#include "image.h"

/* ---- physical page allocator ------------------------------------------- */
static u8    *bitmap;
static size_t n_pages, free_count, total_count, hint, hint_any, ident_pages;
static spinlock_t pg_lock = SPINLOCK_INIT;
u64 user_min = 4ull << 30;
static u64 ident_top = 4ull << 30, ram_top;
#define KUSER_PAGE (0x7FFE0000ull / PAGE_SIZE)  /* KUSER_SHARED_DATA's address as a physical page: see kuser_map_init */
static int paging_ready;

static int  bit_get(size_t p) { return bitmap[p >> 3] & (1 << (p & 7)); }
static void bit_set(size_t p) { bitmap[p >> 3] |= (u8)(1 << (p & 7)); }
static void bit_clr(size_t p) { bitmap[p >> 3] &= (u8)~(1 << (p & 7)); }

static void mark_free(u64 addr, u64 pages)
{
    for (u64 p = addr / PAGE_SIZE; p < addr / PAGE_SIZE + pages && p < n_pages; p++)
        if (p >= 256 && p != KUSER_PAGE && bit_get(p)) { bit_clr(p); free_count++; }   /* keep the first 1 MB (and KUSER's twin) */
}

static void mark_used(u64 addr, u64 pages)
{
    for (u64 p = addr / PAGE_SIZE; p < addr / PAGE_SIZE + pages && p < n_pages; p++)
        if (!bit_get(p)) { bit_set(p); free_count--; }
}

void *phys_to_virt(u64 phys)
{
    if (!paging_ready || phys + 1 <= ident_top) return (void *)phys;
    return (void *)(DMAP_BASE + phys);
}

static u64 alloc_range(size_t pages, size_t lo, size_t hi, size_t *hintp)
{
    u64 f = spin_lock_irqsave(&pg_lock);
    for (int pass = 0; pass < 2; pass++) {
        size_t start = pass ? lo : (*hintp > lo ? *hintp : lo), run = 0;
        for (size_t p = start; p < hi; p++) {
            if (bit_get(p)) { run = 0; continue; }
            if (++run == pages) {
                size_t first = p + 1 - pages;
                for (size_t q = first; q <= p; q++) bit_set(q);
                free_count -= pages;
                if (pages == 1) *hintp = p + 1;
                spin_unlock_irqrestore(&pg_lock, f);
                memset(phys_to_virt(first * PAGE_SIZE), 0, pages * PAGE_SIZE);
                return first * PAGE_SIZE;
            }
        }
    }
    spin_unlock_irqrestore(&pg_lock, f);
    return 0;
}

u64 page_alloc(size_t pages)
{
    if (!pages) return 0;
    return alloc_range(pages, 256, ident_pages < n_pages ? ident_pages : n_pages, &hint);
}

u64 page_alloc_any(size_t pages)
{
    if (!pages) return 0;
    if (n_pages > ident_pages) {                   /* prefer memory the kernel does not need */
        u64 r = alloc_range(pages, ident_pages, n_pages, &hint_any);
        if (r) return r;
    }
    return page_alloc(pages);
}

void page_free(u64 addr, size_t pages)
{
    u64 f = spin_lock_irqsave(&pg_lock);
    for (size_t p = addr / PAGE_SIZE; p < addr / PAGE_SIZE + pages && p < n_pages; p++)
        if (bit_get(p)) { bit_clr(p); free_count++; }
    if (addr / PAGE_SIZE < hint) hint = addr / PAGE_SIZE;
    spin_unlock_irqrestore(&pg_lock, f);
}

/* ---- memory for programs ---- */
#define KERNEL_RESERVE 1024                        /* pages programs cannot have: page tables, stacks, I/O buffers */
static volatile s64 unbacked;                      /* committed private pages without a frame (all processes) */

u64 page_alloc_user(void) { return free_count > KERNEL_RESERVE / 2 ? page_alloc_any(1) : 0; }
int image_low_memory(void) { return free_count < (total_count / 32 > 2 * KERNEL_RESERVE ? total_count / 32 : 2 * KERNEL_RESERVE); }
u64 uvm_commit_avail(void)
{
    s64 a = (s64)(free_count + image_cached_pages()) - KERNEL_RESERVE - unbacked;
    return a > 0 ? (u64)a : 0;
}
u64 uvm_commit_limit(void) { return total_count > KERNEL_RESERVE ? total_count - KERNEL_RESERVE : 0; }
static void charge(s64 n) { __atomic_add_fetch(&unbacked, n, __ATOMIC_RELAXED); }

size_t mm_free_pages(void) { return free_count; }
size_t mm_total_pages(void) { return total_count; }

#define FOR_EACH_DESC(d) \
    for (u8 *p_ = boot.mmap; p_ + boot.desc_size <= boot.mmap + boot.mmap_size; p_ += boot.desc_size) \
        for (EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)p_; d; d = NULL)

static int usable_now(u32 t)   { return t == EfiConventionalMemory; }
static int usable_later(u32 t) { return t == EfiBootServicesCode || t == EfiBootServicesData; }

/* ---- page tables ------------------------------------------------------- */
#define PTE_P   0x001ull
#define PTE_W   0x002ull
#define PTE_U   0x004ull
#define PTE_PWT 0x008ull
#define PTE_PCD 0x010ull
#define PTE_PS  0x080ull                 /* 2 MB page (in a page directory) */
#define PTE_PAT 0x080ull                 /* PAT bit (in a 4 KB page table entry) */
#define SW_COMMIT   0x200ull             /* user page is committed */
#define SW_GUARD    0x400ull             /* PAGE_GUARD: first touch raises an exception */
#define SW_FRAME    0x800ull             /* the address bits hold a page */
#define SW_NOACCESS (1ull << 52)         /* PAGE_NOACCESS */
#define SW_VIEW     (1ull << 53)         /* page of a mapped view: the frame is the section's */
#define SW_WANTW    (1ull << 54)         /* view page that may become writable (PTE_W comes on a write fault) */
#define SW_LAZY     (1ull << 55)         /* committed but not charged yet: a stack page nobody touched */
#define PTE_A       0x020ull
#define PTE_D       0x040ull
#define MEM_MAPPED  0x40000
#define UVM_FREE_VIEW 0x80000000u        /* uvm_free flag: section.c unmapping a view */
int  mmview_fault(process_t *p, u64 addr, int write) __attribute__((weak));   /* fs/win32/section.c */
void mmview_exit(process_t *p) __attribute__((weak));
#define PTE_NX  (1ull << 63)
#define ADDR_MASK 0x000FFFFFFFFFF000ull
#define MMIO_BASE 0xFFFFC00000000000ull

u64 *kernel_pml4;
static u64 *kpdpt;
static u64 nx_bit;                        /* PTE_NX if the CPU supports it, else 0 */
static u64 mmio_next = MMIO_BASE;

static void invlpg(u64 a) { __asm__ volatile("invlpg (%0)" : : "r"(a) : "memory"); }
static u64 *tab(u64 e) { return (u64 *)(e & ADDR_MASK); }       /* tables live in the identity map */

static void kuser_pd_mirror(u64 va, u64 pde);

/* The 4 KB page table entry for va in the page tables rooted at pml4.
 * create: allocate missing tables (with the given flags on the upper levels).
 * A 2 MB page on the way is split into 4 KB pages with the same rights. */
static u64 *walk(u64 *pml4, u64 va, int create, u64 upper)
{
    if (!pml4) return NULL;                            /* the process is gone */
    u64 *t = pml4;
    for (int level = 39; level >= 21; level -= 9) {
        u64 *e = &t[(va >> level) & 511];
        if (!(*e & PTE_P)) {
            if (!create) return NULL;
            u64 n = page_alloc(1);
            if (!n) return NULL;
            *e = n | upper;
        } else if (level == 21 && (*e & PTE_PS)) {
            u64 *pt = (u64 *)page_alloc(1);
            if (!pt) return NULL;
            u64 base = *e & 0x000FFFFFFFE00000ull, flags = *e & (PTE_W | PTE_U | PTE_NX | PTE_PCD | PTE_PWT);
            for (int i = 0; i < 512; i++) pt[i] = (base + i * PAGE_SIZE) | flags | PTE_P;
            *e = (u64)pt | PTE_P | PTE_W | (*e & PTE_U);
            for (int i = 0; i < 512; i++) invlpg(base + i * PAGE_SIZE);
            if (pml4 == kernel_pml4) kuser_pd_mirror(va, *e);
        } else if (upper & PTE_U) *e |= PTE_U;
        t = tab(*e);
    }
    return &t[(va >> 12) & 511];
}

void vm_protect(u64 addr, size_t size, int flags)
{
    for (u64 a = addr & ~(PAGE_SIZE - 1); a < addr + size; a += PAGE_SIZE) {
        u64 *e = walk(kernel_pml4, a, 0, 0);
        if (!e) continue;
        u64 v = (a & ADDR_MASK) | (*e & (PTE_PAT | PTE_PCD | PTE_PWT));
        if (flags & VM_PRESENT) v |= PTE_P;
        if (flags & VM_WRITE) v |= PTE_W;
        if (!(flags & VM_EXEC)) v |= nx_bit;
        *e = v;
        invlpg(a);
    }
}

u64 virt_to_phys(const void *v)
{
    u64 a = (u64)v;
    if (a < ident_top) return a;
    if (a >= DMAP_BASE && a < DMAP_BASE + ram_top) return a - DMAP_BASE;
    u64 cr3; __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    u64 *e = walk((u64 *)(cr3 & ADDR_MASK), a, 0, 0);
    if (!e || !(*e & (PTE_P | SW_FRAME))) return 0;
    return (*e & ADDR_MASK) | (a & 4095);
}

static void *map_dev(u64 phys, size_t size, u64 cache)
{
    u64 off = phys & 4095, base = phys - off;
    size_t pages = (off + size + 4095) / 4096;
    u64 f = spin_lock_irqsave(&pg_lock);
    u64 va = mmio_next;
    mmio_next += (pages + 1) * PAGE_SIZE;          /* one unmapped page between windows */
    spin_unlock_irqrestore(&pg_lock, f);
    for (size_t i = 0; i < pages; i++) {
        u64 *e = walk(kernel_pml4, va + i * PAGE_SIZE, 1, PTE_P | PTE_W);
        if (!e) return NULL;
        *e = (base + i * PAGE_SIZE) | PTE_P | PTE_W | nx_bit | cache;
        invlpg(va + i * PAGE_SIZE);
    }
    return (void *)(va + off);
}

void *map_mmio(u64 phys, size_t size)    { return map_dev(phys, size, PTE_PCD | PTE_PWT); }
void *map_mmio_wc(u64 phys, size_t size) { return map_dev(phys, size, PTE_PAT); }   /* PAT entry 4 = WC */

static int has_pat;

static void setup_pat(void)
{
    u32 a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(d & (1u << 16))) return;
    u64 pat = rdmsr(0x277);
    pat = (pat & ~(0xFFull << 32)) | (0x01ull << 32);     /* PAT entry 4 = write-combining */
    __asm__ volatile("wbinvd" ::: "memory");
    wrmsr(0x277, pat);
    has_pat = 1;
}

/* The same PAT on the other CPUs, and after S3 (suspend.c). */
void mm_load_pat(void)
{
    if (!has_pat) return;
    u64 pat = rdmsr(0x277), want = (pat & ~(0xFFull << 32)) | (0x01ull << 32);
    if (pat == want) return;
    __asm__ volatile("wbinvd" ::: "memory");
    wrmsr(0x277, want);
    __asm__ volatile("wbinvd; mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
}

static void enable_write_combining(void)
{
    if (!has_pat || !boot.fb_base || boot.fb_base + boot.fb_size > ident_top) return;
    for (u64 a2 = boot.fb_base & ~(PAGE_SIZE - 1); a2 < boot.fb_base + boot.fb_size; a2 += PAGE_SIZE) {
        u64 *e = walk(kernel_pml4, a2, 0, 0);
        if (e) *e = (*e & ~(PTE_PCD | PTE_PWT)) | PTE_PAT;     /* index 4 */
    }
}

static void build_page_tables(void)
{
    kernel_pml4 = (u64 *)page_alloc(1);
    kpdpt = (u64 *)page_alloc(1);
    if (!kernel_pml4 || !kpdpt) panic("out of memory for page tables");
    kernel_pml4[0] = (u64)kpdpt | PTE_P | PTE_W;
    for (u64 g = 0; g < ident_top >> 30; g++) {
        u64 *pd = (u64 *)page_alloc(1);
        if (!pd) panic("out of memory for page tables");
        for (u64 i = 0; i < 512; i++) pd[i] = ((g << 30) + (i << 21)) | PTE_P | PTE_W | PTE_PS;
        kpdpt[g] = (u64)pd | PTE_P | PTE_W;
    }
    /* direct map of all RAM, 2 MB pages, no-execute */
    for (u64 g = 0; g < (ram_top + (1ull << 30) - 1) >> 30; g++) {
        u64 va = DMAP_BASE + (g << 30);
        u64 *l4 = &kernel_pml4[(va >> 39) & 511];
        if (!(*l4 & PTE_P)) *l4 = page_alloc(1) | PTE_P | PTE_W;
        u64 *pd = (u64 *)page_alloc(1);
        if (!pd) panic("out of memory for page tables");
        for (u64 i = 0; i < 512; i++) pd[i] = ((g << 30) + (i << 21)) | PTE_P | PTE_W | PTE_PS | nx_bit;
        tab(*l4)[(va >> 30) & 511] = (u64)pd | PTE_P | PTE_W;
    }
    /* the MMIO window's top table exists from the start, so every address
     * space (which copies the kernel half of the PML4) sees later mappings */
    kernel_pml4[(MMIO_BASE >> 39) & 511] = page_alloc(1) | PTE_P | PTE_W;
}

/* The entry code of arch.S once more, in the upper half (read and execute): 32-bit processes run without the lower one. */
static void map_entry(void)
{
    for (u64 o = 0; o < (u64)(entry_text_end - entry_text_start); o += PAGE_SIZE) {
        u64 *e = walk(kernel_pml4, KENTRY_BASE + o, 1, PTE_P | PTE_W);
        if (!e) panic("out of memory for page tables");
        *e = ((u64)entry_text_start + o) | PTE_P;
    }
}

/* ---- KUSER_SHARED_DATA at 0x7FFE0000 (kuser.c fills it) -------------------------------
 * The address lies in the kernel's identity map (user space starts at
 * user_min >= 4 GB), so every process gets its own view of 1..2 GB: one
 * shared page directory (user_pd1) = the kernel's, except the last 2 MB,
 * which go through a page table with the identity map and, at 0x7FFE0000,
 * the KUSER page readable from ring 3. boot.c reserves physical 0x7FFE0000
 * when it is free RAM: then that page is the KUSER page and the kernel's
 * identity view of it stays right in every address space. Otherwise (no RAM
 * there, e.g. 256 MB) another page is used, and physical 0x7FFE0000 is never
 * handed out (mark_free), so nothing of ours lives behind the alias. */
u8 *kuser_page;                          /* kernel pointer to the KUSER page */
static u64 *user_pd1;                    /* page directory for 1..2 GB in every process */

static void kuser_map_init(void)
{
    u64 *kpd = tab(kpdpt[1]);
    u64 frame = boot.kuser_phys ? boot.kuser_phys : page_alloc(1);
    u64 *pd = (u64 *)page_alloc(1), *pt = (u64 *)page_alloc(1);
    if (!frame || !pd || !pt) panic("out of memory for KUSER_SHARED_DATA");
    memset(phys_to_virt(frame), 0, PAGE_SIZE);
    for (int i = 0; i < 512; i++) pd[i] = kpd[i];
    u64 e = kpd[511];                    /* 0x7FE00000..0x7FFFFFFF: identity, 4 KB pages */
    if (e & PTE_PS) {
        for (int i = 0; i < 512; i++)
            pt[i] = ((e & 0x000FFFFFFFE00000ull) + (u64)i * PAGE_SIZE) | PTE_P | PTE_W | (e & (PTE_NX | PTE_PCD | PTE_PWT));
    } else for (int i = 0; i < 512; i++) pt[i] = tab(e)[i];
    pt[(0x7FFE0000ull >> 12) & 511] = frame | PTE_P | PTE_U | nx_bit;   /* read-only for programs */
    pd[511] = (u64)pt | PTE_P | PTE_W | PTE_U;
    kuser_page = phys_to_virt(frame);
    user_pd1 = pd;
}

/* walk() split a 2 MB page of the kernel's identity map: the processes' copy
 * of the 1..2 GB directory follows (guard pages under kernel stacks there). */
static void kuser_pd_mirror(u64 va, u64 pde)
{
    if (user_pd1 && va >= (1ull << 30) && va < (2ull << 30) && ((va >> 21) & 511) != 511)
        user_pd1[(va >> 21) & 511] = pde;
}

void mm_init(void)
{
    /* How far do memory and the regions the kernel must reach go? */
    u64 top = 4ull << 30;
    FOR_EACH_DESC(d) {
        u64 end = d->PhysicalStart + d->NumberOfPages * PAGE_SIZE;
        u32 t = d->Type;
        if ((usable_now(t) || usable_later(t) || t == EfiLoaderCode || t == EfiLoaderData ||
             t == EfiACPIReclaimMemory || t == EfiACPIMemoryNVS || t == EfiRuntimeServicesCode ||
             t == EfiRuntimeServicesData) && end > ram_top) ram_top = end;
        /* what the kernel itself uses (our image, boot allocations, ACPI) must be identity mapped */
        if ((t == EfiLoaderCode || t == EfiLoaderData || t == EfiACPIReclaimMemory || t == EfiACPIMemoryNVS ||
             t == EfiRuntimeServicesCode || t == EfiRuntimeServicesData) && end > top) top = end;
    }
    top = (top + (1ull << 30) - 1) & ~((1ull << 30) - 1);
    if (top > (256ull << 30)) top = 256ull << 30;
    if (ram_top > (256ull << 30)) ram_top = 256ull << 30;
    ident_top = top;
    user_min = top;

    /* Place the bitmap in the first conventional region big enough for it. */
    n_pages = ram_top / PAGE_SIZE;
    ident_pages = ident_top / PAGE_SIZE;
    size_t bm_bytes = (n_pages + 7) / 8, bm_pages = (bm_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    FOR_EACH_DESC(d) {
        if (!bitmap && usable_now(d->Type) && d->PhysicalStart >= 0x100000 && d->NumberOfPages >= bm_pages &&
            d->PhysicalStart + bm_bytes <= ident_top)
            bitmap = (u8 *)d->PhysicalStart;
    }
    if (!bitmap) panic("no memory for the page bitmap");
    memset(bitmap, 0xFF, bm_bytes);
    free_count = 0;
    FOR_EACH_DESC(d) {
        if (usable_now(d->Type)) mark_free(d->PhysicalStart, d->NumberOfPages);
        if (usable_now(d->Type) || usable_later(d->Type)) total_count += d->NumberOfPages;
    }
    mark_used((u64)bitmap, bm_pages);
    hint = 256; hint_any = ident_pages;

    u32 a, b, c, dd;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(dd) : "a"(0x80000001), "c"(0));
    nx_bit = (dd & (1u << 20)) ? PTE_NX : 0;

    setup_pat();
    build_page_tables();
    __asm__ volatile("mov %0, %%cr3" : : "r"(kernel_pml4) : "memory");
    paging_ready = 1;
    /* The screen has a window of its own, wherever it is: PCs with "Above 4G decoding" / Resizable BAR put the graphics
     * card at hundreds of GB, far outside the identity map. First of all, so that everything after this can be seen. */
    if (boot.fb_base) {
        u64 seen = (u64)boot.fb_stride * boot.fb_height * 4;
        boot.fb_virt = map_dev(boot.fb_base, seen, has_pat ? PTE_PAT : PTE_PCD | PTE_PWT);
        if (!boot.fb_virt) panic("out of memory for the screen's page tables");
        con_fb_moved();
    }
    vm_protect(0, PAGE_SIZE, 0);                          /* NULL pointers fault */
    enable_write_combining();
#ifdef TEST_HIGH_FB                                       /* TEST_HIGH_FB=1 ./build.sh: as if the screen were out of the identity map's reach */
    if (boot.fb_base && boot.fb_base + boot.fb_size <= ident_top) vm_protect(boot.fb_base, (u64)boot.fb_stride * boot.fb_height * 4, 0);
#endif
    kuser_map_init();
    map_entry();
    __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
    kprintf("[portals] memory: %llu MB usable, identity map %llu GB, direct map %llu MB%s\n",
            (u64)total_count * PAGE_SIZE >> 20, ident_top >> 30, ram_top >> 20, nx_bit ? " (no-execute on)" : "");
    cpu_high();
}

void mm_release_boot_memory(void)
{
    FOR_EACH_DESC(d) if (usable_later(d->Type)) mark_free(d->PhysicalStart, d->NumberOfPages);
}

/* Kernel stacks: a guard page below, so an overflow faults (double fault). */
void *kstack_alloc(size_t pages, u64 *top)
{
    u64 b = page_alloc(pages + 1);
    if (!b) return NULL;
    vm_protect(b, PAGE_SIZE, 0);
    *top = b + (pages + 1) * PAGE_SIZE;
    return (void *)b;
}

void kstack_free(void *base, size_t pages)
{
    vm_protect((u64)base, PAGE_SIZE, VM_PRESENT | VM_WRITE);
    page_free((u64)base, pages + 1);
}

/* ---- user address spaces ------------------------------------------------- */
/* 32-bit processes. Their code needs its memory below 4 GB, where the kernel has its identity map. So they have a second set
 * of upper tables, which the CPU uses only while their code runs (arch.S changes CR3 on the way in and out):
 *
 *     the kernel's view (p->pml4)            the program's view (p->pml4_user)
 *     0 .. ident_top    identity map         0 .. 4 GB     the program
 *     WOW_BASE .. +4 GB the program          nothing else below the kernel's half
 *     the upper half                         the upper half
 *
 * Both reach the program through the same table (the PDPT), so there is one set of entries to keep, and a user address is
 * a user address above user_min for all of the kernel, checked as ever. The other view's translations are gone from a TLB as soon as
 * its CPU enters the kernel (no page is global, there are no PCIDs), so a shootdown needs nothing more. */
u64 *as_create(int wow, u64 **user_pml4)
{
    u64 *pml4 = (u64 *)page_alloc(1), *pdpt = (u64 *)page_alloc(1), *low = wow ? (u64 *)page_alloc(1) : NULL, *user = wow ? (u64 *)page_alloc(1) : NULL;
    if (!pml4 || !pdpt || (wow && (!low || !user))) {
        if (pml4) page_free((u64)pml4, 1);
        if (pdpt) page_free((u64)pdpt, 1);
        if (low) page_free((u64)low, 1);
        if (user) page_free((u64)user, 1);
        return NULL;
    }
    for (int i = 256; i < 512; i++) pml4[i] = kernel_pml4[i];
    for (u64 g = 0; g < ident_top >> 30; g++) pdpt[g] = kpdpt[g];      /* the identity map, supervisor */
    if (user_pd1) pdpt[1] = (u64)user_pd1 | PTE_P | PTE_W | PTE_U;    /* KUSER_SHARED_DATA */
    pml4[0] = (u64)pdpt | PTE_P | PTE_W | PTE_U;
    if (wow) {
        for (int i = 256; i < 512; i++) user[i] = kernel_pml4[i];
        user[0] = pml4[(WOW_BASE >> 39) & 511] = (u64)low | PTE_P | PTE_W | PTE_U;
        *user_pml4 = user;
    }
    return pml4;
}

/* A 32-bit process: KUSER_SHARED_DATA at its 0x7FFE0000, as a view page (its frame is nobody's to free, and it never
 * becomes writable: there is no section behind it that would bring a writable page). */
int as_map_kuser(process_t *p)
{
    u64 a = uvm_alloc(p, WOW_BASE + 0x7FFE0000ull, PAGE_SIZE, MEM_RESERVE | MEM_COMMIT, 0x02, MEM_MAPPED);
    u64 f = spin_lock_irqsave(&p->lock);
    u64 *e = a ? walk(p->pml4, a, 0, 0) : NULL;
    if (e) *e |= virt_to_phys(kuser_page) | SW_FRAME | PTE_P;
    spin_unlock_irqrestore(&p->lock, f);
    return e ? 0 : -1;
}

void as_switch(u64 *pml4)
{
    u64 cur;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cur));
    if ((cur & ADDR_MASK) != (u64)pml4) __asm__ volatile("mov %0, %%cr3" : : "r"(pml4) : "memory");
}

void as_destroy(process_t *p)
{
    u64 *pml4 = p->pml4, *user = p->pml4_user;
    if (!pml4) return;
    if (mmview_exit) mmview_exit(p);                   /* views write back and let go of their sections */
    image_exit(p);
    /* Another process may be looking at this one through a handle (under p->lock): from here on it finds nothing. */
    u64 pf = spin_lock_irqsave(&p->lock);
    vad_t *vads = p->vads;
    p->pml4 = p->pml4_user = NULL;
    p->vads = NULL;
    spin_unlock_irqrestore(&p->lock, pf);
    for (int i = 0; i < 256; i++) {
        if (!(pml4[i] & PTE_P)) continue;
        u64 *pdpt = tab(pml4[i]);
        for (int j = (i == 0 ? (int)(ident_top >> 30) : 0); j < 512; j++) {
            if (!(pdpt[j] & PTE_P)) continue;
            u64 *pd = tab(pdpt[j]);
            for (int k = 0; k < 512; k++) {
                if (!(pd[k] & PTE_P)) continue;
                u64 *pt = tab(pd[k]);
                s64 none = 0;
                for (int l = 0; l < 512; l++) {
                    if (pt[l] & SW_VIEW) continue;
                    if (pt[l] & (PTE_P | SW_FRAME)) page_free(pt[l] & ADDR_MASK, 1);
                    else if ((pt[l] & (SW_COMMIT | SW_LAZY)) == SW_COMMIT) none++;
                }
                charge(-none);
                page_free((u64)pt, 1);
            }
            page_free((u64)pd, 1);
        }
        page_free((u64)pdpt, 1);
    }
    page_free((u64)pml4, 1);
    if (user) page_free((u64)user, 1);                 /* (what it leads to went with the other) */
    while (vads) { vad_t *v = vads; vads = v->next; kfree(v); }
}

/* Memory of a process for task managers: pages present in its page tables
 * (working set) and its committed private pages (commit charge). Called with the process list locked, so the tables are there. */
void uvm_usage(process_t *p, u64 *ws_pages, u64 *commit_pages)
{
    u64 ws = 0, commit = 0;
    u64 f = spin_lock_irqsave(&p->lock);
    u64 *pml4 = p->pml4;
    if (pml4) for (int i = 0; i < 256; i++) {
        if (!(pml4[i] & PTE_P)) continue;
        u64 *pdpt = tab(pml4[i]);
        for (int j = (i == 0 ? (int)(ident_top >> 30) : 0); j < 512; j++) {
            if (!(pdpt[j] & PTE_P)) continue;
            u64 *pd = tab(pdpt[j]);
            for (int k = 0; k < 512; k++) {
                if (!(pd[k] & PTE_P)) continue;
                u64 *pt = tab(pd[k]);
                for (int l = 0; l < 512; l++) {
                    if (pt[l] & PTE_P) ws++;
                    if ((pt[l] & SW_COMMIT) && !(pt[l] & (SW_VIEW | SW_LAZY))) commit++;
                }
            }
        }
    }
    spin_unlock_irqrestore(&p->lock, f);
    *ws_pages = ws; *commit_pages = commit;
}

/* Windows PAGE_* protection <-> PTE bits */
static int prot_bits(u32 prot, u64 *bits)
{
    u64 b = PTE_U;
    switch (prot & 0xFF) {
    case 0x01: b |= SW_NOACCESS | nx_bit; break;          /* PAGE_NOACCESS */
    case 0x02: b |= nx_bit; break;                        /* PAGE_READONLY */
    case 0x04: case 0x08: b |= PTE_W | nx_bit; break;     /* PAGE_READWRITE / WRITECOPY */
    case 0x10: case 0x20: break;                          /* PAGE_EXECUTE / EXECUTE_READ */
    case 0x40: case 0x80: b |= PTE_W; break;              /* PAGE_EXECUTE_READWRITE / WRITECOPY */
    default: return -1;
    }
    if (prot & 0x100) b |= SW_GUARD;
    *bits = b;
    return 0;
}

static u32 pte_prot(u64 e, u32 type)
{
    if (!(e & SW_COMMIT)) return 0;
    if (e & SW_NOACCESS) return 0x01;
    int exec = nx_bit && !(e & nx_bit), w = !!(e & (PTE_W | SW_WANTW));
    u32 p = exec ? (w ? 0x40 : 0x20) : (w ? 0x04 : 0x02);
    if (w && type == MEM_IMAGE && (e & SW_VIEW)) p <<= 1;          /* not written yet: PAGE_(EXECUTE_)WRITECOPY */
    return p | ((e & SW_GUARD) ? 0x100 : 0);
}

/* Build a PTE from a frame (0 = none yet) and rights bits. */
static u64 make_pte(u64 frame, u64 bits)
{
    u64 e = bits | SW_COMMIT;
    if (frame) e |= frame | SW_FRAME;
    if (frame && !(bits & (SW_NOACCESS | SW_GUARD))) e |= PTE_P;
    return e;
}

/* walk() for scans: NULL and the next address where something may be if the
 * tables for va are missing (reserved regions can be very large). */
static u64 *walk_scan(u64 *pml4, u64 va, u64 *next)
{
    if (!pml4) { *next = USER_TOP; return NULL; }      /* the process is gone */
    u64 *t = pml4;
    for (int level = 39; level >= 21; level -= 9) {
        u64 e = t[(va >> level) & 511];
        if (!(e & PTE_P)) { *next = ((va >> level) + 1) << level; return NULL; }
        t = tab(e);
    }
    *next = va + PAGE_SIZE;
    return &t[(va >> 12) & 511];
}

static vad_t *vad_find(process_t *p, u64 a)
{
    for (vad_t *v = p->vads; v; v = v->next) if (!v->closing && a >= v->base && a < v->base + v->size) return v;
    return NULL;
}

/* 32-bit programs: nothing from the shared page of the kernel (0x7FFE0000) to 2 GB - Windows keeps that free, and user32's
 * standard cursors are numbers in it - and nothing below 2 MB that did not ask to be there: small numbers are handles. */
#define WOW_HOLE     (WOW_BASE + 0x7FFE0000ull)
#define WOW_HOLE_END (WOW_BASE + 0x80000000ull)
static int range_free(process_t *p, u64 base, u64 size)
{
    if (base < p->va_min || base + size > p->va_max || base + size < base) return 0;
    if (p->wow && base < WOW_HOLE_END && base + size > WOW_HOLE && (base != WOW_HOLE || size != PAGE_SIZE)) return 0;      /* (as_map_kuser) */
    for (vad_t *v = p->vads; v; v = v->next)
        if (base < v->base + v->size && v->base < base + size) return 0;
    return 1;
}

static void vad_insert(process_t *p, vad_t *n)
{
    vad_t **pp = &p->vads;
    while (*pp && (*pp)->base < n->base) pp = &(*pp)->next;
    n->next = *pp;
    *pp = n;
}

static u64 find_gap(process_t *p, u64 size)
{
    u64 a = p->wow ? WOW_BASE + 0x200000 : p->va_min;
    for (vad_t *v = p->vads; v; v = v->next) {
        if (v->base >= a + size) break;
        if (v->base + v->size > a) a = (v->base + v->size + 0xFFFF) & ~0xFFFFull;
    }
    if (p->wow && a < WOW_HOLE_END && a + size > WOW_HOLE) {
        a = WOW_HOLE_END;
        for (vad_t *v = p->vads; v; v = v->next) {
            if (v->base >= a + size) break;
            if (v->base + v->size > a) a = (v->base + v->size + 0xFFFF) & ~0xFFFFull;
        }
    }
    return a + size <= p->va_max ? a : 0;
}

/* Commit [a, end) with these rights (or change them); pages keep their contents. The pages must
 * have been charged. Fails only if there is no memory for page tables. */
static int commit(process_t *p, u64 a, u64 end, u64 bits)
{
    int cur = (process_t *)current_process() == p;
    for (; a < end; a += PAGE_SIZE) {
        u64 *e = walk(p->pml4, a, 1, PTE_P | PTE_W | PTE_U);
        if (!e) return -1;
        u64 frame = (*e & SW_FRAME) ? (*e & ADDR_MASK) : 0, view = (*e & SW_COMMIT) ? *e & SW_VIEW : bits & SW_VIEW;
        u64 lazy = (*e & SW_COMMIT) ? *e & SW_LAZY : bits & SW_LAZY, dirty = *e & PTE_D;
        *e = make_pte(frame, bits & ~(SW_VIEW | SW_LAZY)) | lazy;
        if (view) {                                    /* writes to a view page go through view_fault */
            *e |= SW_VIEW | dirty;
            if (bits & PTE_W) *e |= SW_WANTW;
            *e &= ~PTE_W;
        }
        if (cur) invlpg(a);
    }
    return 0;
}

/* How many pages of [a, end) are not committed yet. */
static u64 uncommitted(process_t *p, u64 a, u64 end)
{
    u64 n = 0, next;
    for (; a < end; a = next) {
        u64 *e = walk_scan(p->pml4, a, &next);
        if (next > end) next = end;
        if (!e || !(*e & SW_COMMIT)) n += (next - a) / PAGE_SIZE;
    }
    return n;
}

typedef struct { u64 head; } frame_list;
static int decommit(process_t *p, u64 a, u64 end, frame_list *fl);

u64 uvm_alloc(process_t *p, u64 addr, u64 size, u32 type, u32 prot, u32 memtype)
{
    addr = uaddr(p, addr);
    u64 bits;
    if (!size || size > USER_TOP || addr > USER_TOP || prot_bits(prot, &bits) < 0) return 0;
    int lazy = memtype == MEM_STACK_, view = memtype == MEM_MAPPED || memtype == MEM_IMAGE;
    if (lazy) { memtype = MEM_PRIVATE; bits |= SW_LAZY; }
    if (view) bits |= SW_VIEW;
    u64 r = 0, need = 0, f = spin_lock_irqsave(&p->lock);
    if (!p->pml4) { spin_unlock_irqrestore(&p->lock, f); return 0; }     /* the process is gone */
    if (addr && !(type & MEM_RESERVE)) {                 /* commit inside a reserved region */
        vad_t *v = vad_find(p, addr);
        u64 a = addr & ~4095ull, end = (addr + size + 4095) & ~4095ull;
        if (v && end <= v->base + v->size) {
            int charged = !lazy && v->type == MEM_PRIVATE;
            if (charged) need = uncommitted(p, a, end);
            if (need <= uvm_commit_avail()) {
                charge((s64)need);
                if (commit(p, a, end, bits) == 0) r = a;
                else if (charged) charge(-(s64)uncommitted(p, a, end));     /* no page tables for the rest */
            }
        }
    } else {
        u64 base = addr & ~0xFFFFull;
        u64 end = (addr + size + 4095) & ~4095ull;
        if (!addr) { end = (size + 4095) & ~4095ull; base = find_gap(p, end); end += base; }
        if ((type & MEM_COMMIT) && !lazy && !view) need = (end - base) / PAGE_SIZE;
        vad_t *v = need <= uvm_commit_avail() ? kzalloc(sizeof *v) : NULL;
        if (base && v && range_free(p, base, end - base)) {
            v->base = base; v->size = end - base; v->type = memtype; v->alloc_prot = memtype == MEM_IMAGE ? 0x80 : prot;
            vad_insert(p, v);
            r = base;
            charge((s64)need);
            if ((type & MEM_COMMIT) && commit(p, base, end, bits) < 0) {    /* no memory for the page tables: take it back */
                frame_list none = { 0 };
                if (need) charge(-(s64)uncommitted(p, base, end));
                decommit(p, base, end, &none);
                for (vad_t **pp = &p->vads; *pp; pp = &(*pp)->next) if (*pp == v) { *pp = v->next; break; }
                kfree(v);
                r = 0;
            }
        } else kfree(v);
    }
    spin_unlock_irqrestore(&p->lock, f);
    return r;
}

/* Pages taken out of an address space are freed only after the other
 * CPUs have dropped them from their TLBs (smp.c tlb_shootdown). */
static void defer_free(frame_list *l, u64 frame) { *(u64 *)phys_to_virt(frame) = l->head; l->head = frame; }
static void free_deferred(frame_list *l)
{
    while (l->head) { u64 f = l->head; l->head = *(u64 *)phys_to_virt(f); page_free(f, 1); }
}

/* Returns how many view pages were mapped (their frames are the section's:
 * not freed, but other CPUs must forget them). */
static int decommit(process_t *p, u64 a, u64 end, frame_list *fl)
{
    int cur = current_process() == p, views = 0;
    s64 none = 0;
    for (u64 next; a < end; a = next) {
        u64 *e = walk_scan(p->pml4, a, &next);
        if (!e || !*e) continue;
        if (*e & SW_VIEW) { if (*e & PTE_P) views++; }
        else if (*e & (PTE_P | SW_FRAME)) defer_free(fl, *e & ADDR_MASK);
        else if ((*e & (SW_COMMIT | SW_LAZY)) == SW_COMMIT) none++;
        *e = 0;
        if (cur) invlpg(a);
    }
    charge(-none);
    return views;
}

int uvm_free(process_t *p, u64 addr, u64 size, u32 type)
{
    addr = uaddr(p, addr);
    frame_list fl = { 0 };
    struct image_view *iv = NULL;
    u64 f = spin_lock_irqsave(&p->lock);
    int r = -1, views = 0, release = 0;
    vad_t *v = vad_find(p, addr);
    if (v && v->type == MEM_IMAGE) {                                       /* a program or DLL: whole, or not at all */
        int whole = (type & MEM_RELEASE) && addr == v->base && !size;
        spin_unlock_irqrestore(&p->lock, f);
        if (!whole) return -1;
        iv = image_view_take(p, addr);
        f = spin_lock_irqsave(&p->lock);
        v = iv ? vad_find(p, addr) : NULL;
    }
    if (v && v->type == MEM_MAPPED && !(type & UVM_FREE_VIEW)) v = NULL;   /* views go with UnmapViewOfFile */
    if (v && (type & MEM_RELEASE) && addr == v->base && !size) {
        views = decommit(p, v->base, v->base + v->size, &fl);
        v->closing = release = 1;                                    /* the addresses are free when no CPU knows the old pages any more */
        r = 0;
    } else if (v && (type & MEM_DECOMMIT)) {
        u64 end = size ? (addr + size + 4095) & ~4095ull : v->base + v->size;
        if (end <= v->base + v->size) { views = decommit(p, addr & ~4095ull, end, &fl); r = 0; }
    }
    spin_unlock_irqrestore(&p->lock, f);
    if (fl.head || views) { tlb_shootdown(p); free_deferred(&fl); }
    if (release) {
        f = spin_lock_irqsave(&p->lock);
        vad_t *done = NULL;
        for (vad_t **pp = &p->vads; *pp; pp = &(*pp)->next) if (*pp == v) { *pp = v->next; done = v; break; }     /* (or the process ended meanwhile) */
        spin_unlock_irqrestore(&p->lock, f);
        kfree(done);
    }
    image_view_put(iv);
    return r;
}

int uvm_protect(process_t *p, u64 addr, u64 size, u32 prot, u32 *old)
{
    addr = uaddr(p, addr);
    u64 bits;
    if (prot_bits(prot, &bits) < 0) return -1;
    u64 f = spin_lock_irqsave(&p->lock);
    int r = -1;
    u64 a = addr & ~4095ull, end = (addr + (size ? size : 1) + 4095) & ~4095ull;
    vad_t *v = vad_find(p, addr);
    if (v && end <= v->base + v->size) {
        r = 0;
        for (u64 x = a; x < end; x += PAGE_SIZE) {         /* all pages must be committed */
            u64 *e = walk(p->pml4, x, 0, 0);
            if (!e || !(*e & SW_COMMIT)) { r = -1; break; }
            if (x == a && old) *old = pte_prot(*e, v->type);
        }
        if (r == 0) commit(p, a, end, bits);
    }
    spin_unlock_irqrestore(&p->lock, f);
    if (r == 0) tlb_shootdown(p);
    return r;
}

typedef struct {
    u64 BaseAddress, AllocationBase; u32 AllocationProtect; u16 PartitionId, pad;
    u64 RegionSize; u32 State, Protect, Type, pad2;
} MBI;

int uvm_query(process_t *p, u64 addr, void *out)
{
    addr = uaddr(p, addr);
    MBI *m = out;
    memset(m, 0, sizeof *m);
    u64 a = addr & ~4095ull;
    if (addr >= p->va_max) return -1;
    u64 f = spin_lock_irqsave(&p->lock);
    vad_t *v = vad_find(p, a);
    m->BaseAddress = a;
    if (!v) {
        u64 next = p->va_max;
        for (vad_t *w = p->vads; w; w = w->next) if (w->base > a) { next = w->base; break; }
        m->RegionSize = next - a;
        m->State = 0x10000;                                /* MEM_FREE */
        m->Protect = 0x01;
    } else {
        m->AllocationBase = v->base;
        m->AllocationProtect = v->alloc_prot;
        m->Type = v->type;
        u64 *e = walk(p->pml4, a, 0, 0);
        u64 first = e ? *e : 0;
        u32 prot = pte_prot(first, v->type);
        u64 x = a, next;
        for (; x < v->base + v->size; x = next) {
            u64 *e2 = walk_scan(p->pml4, x, &next);
            if (pte_prot(e2 ? *e2 : 0, v->type) != prot) break;
        }
        if (x > v->base + v->size) x = v->base + v->size;
        m->RegionSize = x - a;
        m->State = prot ? 0x1000 : 0x2000;                 /* MEM_COMMIT / MEM_RESERVE */
        m->Protect = prot;
    }
    spin_unlock_irqrestore(&p->lock, f);
    return 0;
}

int uvm_owner_range(process_t *p, u64 addr, u64 *base, u64 *size)
{
    vad_t *v = vad_find(p, addr);
    if (!v) return 0;
    *base = v->base; *size = v->size;
    return 1;
}

/* A view page needs image_fault or mmview_fault (they may sleep: lock dropped, interrupts on).
 * 1 = look at the page again; 0: *why. */
static int view_fault(process_t *p, u64 addr, int write, int *why)
{
    u64 fl = irq_save();
    sti();
    int r = image_fault(p, addr & ~4095ull, write);
    if (r == IMG_E_NOT_MINE) r = mmview_fault && mmview_fault(p, addr & ~4095ull, write) ? 0 : IMG_E_NOT_MINE;
    irq_restore(fl);
    *why = r == IMG_E_IO ? UVM_F_IO : r == IMG_E_MEM ? UVM_F_MEMORY : UVM_F_ACCESS;
    return r == 0;
}

/* Install a view page (section.c, image.c; thread context, no spinlock held): the section's frame
 * (shared; writable if UVM_VIEW_W) or a private copy (UVM_VIEW_PRIVATE: writable if the view's
 * rights say so). UVM_VIEW_NEW: only if nothing is there. -1 if the page is no view page (any more). */
int uvm_view_set(process_t *p, u64 va, u64 frame, int flags)
{
    va &= ~4095ull;
    u64 f = spin_lock_irqsave(&p->lock);
    u64 *e = walk(p->pml4, va, 0, 0);
    int r = -1, flush = 0;
    if (e && (*e & SW_VIEW) && (*e & SW_COMMIT) && !((flags & UVM_VIEW_NEW) && (*e & (PTE_P | SW_NOACCESS | SW_GUARD)))) {
        u64 keep = *e & (PTE_U | nx_bit | SW_COMMIT | SW_WANTW | SW_NOACCESS | SW_GUARD), was = *e;
        u64 here = keep & (SW_NOACCESS | SW_GUARD) ? 0 : PTE_P;
        if (flags & UVM_VIEW_PRIVATE) *e = (keep & ~SW_WANTW) | frame | SW_FRAME | here | (keep & SW_WANTW ? PTE_W : 0);
        else *e = keep | SW_VIEW | frame | SW_FRAME | here | ((flags & UVM_VIEW_W) ? PTE_W : 0);
        if (current_process() == p) invlpg(va);
        flush = (was & PTE_P) && (was & ADDR_MASK) != frame;    /* the process's other threads must not go on reading the old page */
        r = 0;
    }
    spin_unlock_irqrestore(&p->lock, f);
    if (flush) tlb_shootdown(p);
    return r;
}

/* Take a shared frame out of a process (image.c gives it back; it flushes the TLBs afterwards). */
int uvm_view_evict(process_t *p, u64 va, u64 frame, int force)
{
    int used = 0;
    u64 f = spin_lock_irqsave(&p->lock);
    u64 *e = p->pml4 ? walk(p->pml4, va, 0, 0) : NULL;
    if (e && (*e & SW_VIEW) && (*e & SW_FRAME) && (*e & ADDR_MASK) == frame) {
        used = (*e & (PTE_P | PTE_A)) == (PTE_P | PTE_A);
        if (used && !force) *e &= ~PTE_A;
        else *e &= ~(PTE_P | PTE_A | PTE_D | PTE_W | SW_FRAME | ADDR_MASK);
        if (current_process() == p) invlpg(va);
    }
    spin_unlock_irqrestore(&p->lock, f);
    return used;
}

/* Which view pages [va, va + n pages) were written since last time (PTE
 * dirty bits, cleared here): dirty[i] = 1. Returns how many. */
int uvm_view_harvest(process_t *p, u64 va, u64 n, u8 *dirty)
{
    int found = 0, cur = current_process() == p;
    u64 f = spin_lock_irqsave(&p->lock);
    for (u64 i = 0; i < n; i++) {
        u64 *e = walk(p->pml4, va + i * PAGE_SIZE, 0, 0);
        if (e && (*e & SW_VIEW) && (*e & PTE_P) && (*e & PTE_D)) {
            *e &= ~PTE_D;
            dirty[i] = 1;
            found++;
            if (cur) invlpg(va + i * PAGE_SIZE);
        }
    }
    spin_unlock_irqrestore(&p->lock, f);
    if (found) tlb_shootdown(p);
    return found;
}

/* Give a committed private page its (zeroed) frame; p->lock held. 0 = no memory. */
static int back_page(u64 *e)
{
    if (*e & SW_FRAME) return 1;
    if ((*e & SW_LAZY) && !uvm_commit_avail()) return 0;       /* what others committed comes first */
    u64 pg = page_alloc_user();
    if (!pg) return 0;
    if (!(*e & SW_LAZY)) charge(-1);
    *e = (*e & ~SW_LAZY) | pg | SW_FRAME;
    return 1;
}
/* No memory: take some back from the image caches (thread context, no locks). */
static int make_room(int tries)
{
    if (tries >= 3) return 0;
    u64 fl = irq_save();
    sti();
    u32 n = image_reclaim(256);
    irq_restore(fl);
    return n != 0;
}

/* A page fault in user space: demand-zero pages, guard pages, view pages. */
int uvm_fault(process_t *p, u64 addr, u64 err, int *why)
{
    *why = UVM_F_ACCESS;
    if (addr < user_min || addr >= USER_TOP) return 0;
    for (int tries = 0; ; tries++) {
        u64 f = spin_lock_irqsave(&p->lock);
        int r = 0, room = 1;
        u64 *e = walk(p->pml4, addr, 0, 0);
        if (e && (*e & PTE_P) && (!(err & 2) || (*e & PTE_W)) && !((err & 0x10) && (*e & nx_bit))) {
            /* already resolved (another thread faulted on the same page first, or a stale TLB entry) */
            invlpg(addr & ~4095ull);
            spin_unlock_irqrestore(&p->lock, f);
            return 1;
        }
        if (e && (*e & SW_COMMIT) && !(*e & (PTE_P | SW_NOACCESS)) && (*e & SW_GUARD)) {     /* one-shot: becomes a normal page */
            *e &= ~SW_GUARD;
            if (*e & SW_FRAME) *e |= PTE_P;
            *why = UVM_F_GUARD;
            spin_unlock_irqrestore(&p->lock, f);
            return 0;
        }
        if (e && (*e & SW_VIEW) && (*e & SW_COMMIT) && !(*e & SW_NOACCESS) && !((err & 0x10) && (*e & nx_bit)) &&
            (!(*e & PTE_P) || (err & 2)) && (!(err & 2) || (*e & SW_WANTW))) {
            spin_unlock_irqrestore(&p->lock, f);
            return view_fault(p, addr, (err & 2) != 0, why);
        }
        if (e && (*e & SW_COMMIT) && !(*e & (PTE_P | SW_NOACCESS | SW_VIEW))) {
            room = back_page(e);
            if (room) { *e |= PTE_P; r = 1; }
            invlpg(addr & ~4095ull);
        }
        spin_unlock_irqrestore(&p->lock, f);
        if (room) return r;
        if (!make_room(tries)) { *why = UVM_F_MEMORY; return 0; }
    }
}

/* The address a 32-bit program means by the number a: its 4 GB are at WOW_BASE for the kernel (its low 4 GB of the
 * kernel's own view are something else). Its user32, kernel32 ... pass full addresses, this is for the others. The result
 * is checked like any address. */
u64 uaddr(process_t *p, u64 a)
{
    const u32 hi = (u32)(a >> 32);
    return p && p->wow && (u32)a >= 0x10000 && (hi == 0 || hi == 0xFFFFFFFFu) ? WOW_BASE + (u32)a : a;
}

/* Write into another (or this) process's memory through the direct map,
 * allocating pages as needed. src NULL writes zeros. Ignores page rights
 * (but never changes a frame that is shared with others read-only). */
int uvm_write(process_t *p, u64 va, const void *src, u64 n)
{
    va = uaddr(p, va);
    u64 f = spin_lock_irqsave(&p->lock);
    int r = 0;
    while (n) {
        u64 off = va & 4095, chunk = 4096 - off < n ? 4096 - off : n;
        u64 *e = walk(p->pml4, va, 0, 0);
        if (!e || !(*e & SW_COMMIT) || ((*e & SW_VIEW) && !(*e & PTE_W))) { r = -1; break; }
        if (!(*e & SW_FRAME)) {
            if (!back_page(e)) { r = -1; break; }
            if (!(*e & (SW_NOACCESS | SW_GUARD))) *e |= PTE_P;
        }
        u8 *dst = (u8 *)phys_to_virt(*e & ADDR_MASK) + off;
        if (src) { memcpy(dst, src, chunk); src = (const u8 *)src + chunk; }
        else memset(dst, 0, chunk);
        va += chunk; n -= chunk;
    }
    spin_unlock_irqrestore(&p->lock, f);
    return r;
}

/* ReadProcessMemory / WriteProcessMemory: copy between the calling process's memory (a kernel
 * buffer, here) and p's at va, page rights as the hardware would see them. 0 or -1. */
int uvm_copy(process_t *p, u64 va, void *buf, u64 n, int write)
{
    va = uaddr(p, va);
    if (va < user_min || va + n > USER_TOP || va + n < va) return -1;
    while (n) {
        u64 off = va & 4095, chunk = 4096 - off < n ? 4096 - off : n;
        int why, ok = 0;
        for (int tries = 0; tries < 8 && !ok; tries++) {
            u64 f = spin_lock_irqsave(&p->lock);
            u64 *e = p->pml4 ? walk(p->pml4, va, 0, 0) : NULL;
            if (e && (*e & PTE_P) && (!write || (*e & PTE_W))) {
                u8 *k = (u8 *)phys_to_virt(*e & ADDR_MASK) + off;
                if (write) { memcpy(k, buf, chunk); *e |= PTE_D; } else memcpy(buf, k, chunk);
                ok = 1;
            }
            spin_unlock_irqrestore(&p->lock, f);
            if (!ok && !uvm_fault(p, va, write ? 2 : 0, &why)) return -1;
        }
        if (!ok) return -1;
        va += chunk; buf = (u8 *)buf + chunk; n -= chunk;
    }
    return 0;
}

/* ---- checked access to user memory (current process) ---------------------- */
int user_ok(const void *uaddr, size_t len, int write)
{
    process_t *p = current_process();
    u64 a = (u64)uaddr;
    if (!p || a < user_min || a + len > USER_TOP || a + len < a) return 0;
    if (!len) return 1;
    int tries = 0, why;
    u64 f = spin_lock_irqsave(&p->lock);
    int ok = 1;
    for (u64 x = a & ~4095ull; x < a + len && ok; x += PAGE_SIZE) {
        u64 *e = walk(p->pml4, x, 0, 0);
        if (!e || !(*e & SW_COMMIT) || (*e & (SW_NOACCESS | SW_GUARD))) { ok = 0; break; }
        if ((*e & SW_VIEW) && (!(*e & PTE_P) || (write && !(*e & PTE_W)))) {
            if (write && !(*e & SW_WANTW)) { ok = 0; break; }
            spin_unlock_irqrestore(&p->lock, f);           /* a mapped view: the section brings the page */
            ok = view_fault(p, x, write, &why);
            f = spin_lock_irqsave(&p->lock);
            if (ok) x -= PAGE_SIZE;                        /* look at it again */
            continue;
        }
        if (write && !(*e & PTE_W)) { ok = 0; break; }
        if (!(*e & PTE_P)) {
            if (!back_page(e)) {
                spin_unlock_irqrestore(&p->lock, f);
                ok = make_room(tries++);
                f = spin_lock_irqsave(&p->lock);
                x -= PAGE_SIZE;
                continue;
            }
            *e |= PTE_P;
            invlpg(x);
        }
    }
    spin_unlock_irqrestore(&p->lock, f);
    return ok;
}

int copy_from_user(void *dst, const void *usrc, size_t n)
{
    usrc = (const void *)uaddr(current_process(), (u64)usrc);
    if (!user_ok(usrc, n, 0)) return -1;
    memcpy(dst, usrc, n);
    return 0;
}

int copy_to_user(void *udst, const void *src, size_t n)
{
    udst = (void *)uaddr(current_process(), (u64)udst);
    if (!user_ok(udst, n, 1)) return -1;
    memcpy(udst, src, n);
    return 0;
}

/* Copy a NUL-terminated string (at most max-1 bytes + NUL). -1 on a bad address. */
int strncpy_from_user(char *dst, const char *usrc, size_t max)
{
    size_t i = 0;
    usrc = (const char *)uaddr(current_process(), (u64)usrc);
    for (; i + 1 < max; i++) {
        if (((u64)(usrc + i) & 4095) == 0 || i == 0)
            if (!user_ok(usrc + i, 1, 0)) return -1;
        dst[i] = usrc[i];
        if (!dst[i]) return (int)i;
    }
    dst[i] = 0;
    return (int)i;
}

/* ---- kernel heap --------------------------------------------------------- */
typedef struct hblock {
    size_t size;                  /* whole block including this header; for big blocks: pages */
    struct hblock *next;          /* next free block (address order) */
    u32 magic, pad;
    u64 pad2;
} hblock;                         /* 32 bytes: keeps the payload 16-byte aligned */

#define MAGIC_FREE 0x46524545u
#define MAGIC_USED 0x55534544u
#define MAGIC_BIG  0x42494721u
#define ARENA      (1024 * 1024)
#define BIG_LIMIT  (32 * 1024)        /* from here on: whole pages of their own, which go back when they are freed */

static hblock *free_list;
static spinlock_t heap_lock = SPINLOCK_INIT;

static void insert_free(hblock *b)
{
    hblock **pp = &free_list;
    while (*pp && *pp < b) pp = &(*pp)->next;
    b->magic = MAGIC_FREE;
    b->next = *pp;
    *pp = b;
    if (b->next && (u8 *)b + b->size == (u8 *)b->next) {        /* merge with the next block */
        b->size += b->next->size;
        b->next = b->next->next;
    }
    if (pp != &free_list) {                                      /* merge with the previous one */
        hblock *prev = (hblock *)((u8 *)pp - __builtin_offsetof(hblock, next));
        if ((u8 *)prev + prev->size == (u8 *)b) { prev->size += b->size; prev->next = b->next; }
    }
}

/* KHEAP_JUNK=1 ./build.sh: new memory is full of 0xA5, so that a field somebody forgot to set shows up
 * in the tests and not one day on somebody's computer. */
static inline void junk(void *p, size_t n)
{
#ifdef KHEAP_JUNK
    memset(p, 0xA5, n);
#else
    (void)p; (void)n;
#endif
}

void *kmalloc(size_t size)
{
    if (size > (1ull << 36)) return NULL;
    if (size >= BIG_LIMIT) {
        size_t pages = (size + sizeof(hblock) + PAGE_SIZE - 1) / PAGE_SIZE;
        hblock *b = (hblock *)page_alloc(pages);
        if (!b) return NULL;
        b->size = pages; b->magic = MAGIC_BIG;
        junk(b + 1, size);
        return b + 1;
    }
    u64 f = spin_lock_irqsave(&heap_lock);
    void *r = NULL;
    size_t need = (size + sizeof(hblock) + 15) & ~(size_t)15;
    for (int tries = 0; tries < 2 && !r; tries++) {
        for (hblock **pp = &free_list; *pp; pp = &(*pp)->next) {
            hblock *b = *pp;
            if (b->size < need) continue;
            if (b->size - need >= 64) {                          /* split: keep the tail free */
                hblock *rest = (hblock *)((u8 *)b + need);
                rest->size = b->size - need;
                rest->magic = MAGIC_FREE;
                rest->next = b->next;
                *pp = rest;
                b->size = need;
            } else *pp = b->next;
            b->magic = MAGIC_USED;
            r = b + 1;
            break;
        }
        if (!r) {                                                /* grow: one more arena */
            hblock *a = (hblock *)page_alloc(ARENA / PAGE_SIZE);
            if (!a) break;
            a->size = ARENA;
            insert_free(a);
        }
    }
    spin_unlock_irqrestore(&heap_lock, f);
    if (r) junk(r, size);
    return r;
}

void *kzalloc(size_t size)
{
    void *p = kmalloc(size);
    if (p) memset(p, 0, size);
    return p;
}

void kfree(void *p)
{
    if (!p) return;
    hblock *b = (hblock *)p - 1;
    if (b->magic == MAGIC_BIG) { b->magic = 0; page_free((u64)b, b->size); return; }
    u64 f = spin_lock_irqsave(&heap_lock);
    if (b->magic == MAGIC_USED) insert_free(b);
    else kprintf("[portals] kfree: bad pointer %p ignored\n", p);
    spin_unlock_irqrestore(&heap_lock, f);
}
