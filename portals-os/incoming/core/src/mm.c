/*
 * mm.c - memory: physical pages, page tables and the kernel heap.
 *
 * Physical pages: one bit per 4 KB page (1 = in use), built from the UEFI
 * memory map. Free at first: "conventional" memory above 1 MB. The
 * firmware's boot-services memory joins later (mm_release_boot_memory),
 * once nothing of the firmware's (old page tables, ACPI root pointer) is
 * needed any more. Our own image and everything boot.c allocated (the RAM
 * disk, the memory map) is "loader" memory and stays reserved.
 *
 * Page tables: an identity map (virtual address = physical address) of
 * everything up to the highest address the machine reports (at least
 * 4 GB, at most 512 GB), with 2 MB pages. A 2 MB page is split into 4 KB
 * pages when part of it needs different rights:
 *   - page 0 is not mapped, so a NULL pointer access faults;
 *   - program code is read-only + executable, program data no-execute;
 *   - a guard page under each program stack;
 *   - the framebuffer uses write-combining (much faster on real PCs).
 *
 * Heap: kmalloc/kfree, a first-fit list of free blocks inside 1 MB arenas
 * taken from the page allocator; big requests get their own pages.
 */
#include "core.h"

/* ---- physical page allocator ------------------------------------------- */
static u8    *bitmap;
static size_t n_pages, free_count, total_count, hint;

static int  bit_get(size_t p) { return bitmap[p >> 3] & (1 << (p & 7)); }
static void bit_set(size_t p) { bitmap[p >> 3] |= (u8)(1 << (p & 7)); }
static void bit_clr(size_t p) { bitmap[p >> 3] &= (u8)~(1 << (p & 7)); }

static void mark_free(u64 addr, u64 pages)
{
    for (u64 p = addr / PAGE_SIZE; p < addr / PAGE_SIZE + pages && p < n_pages; p++)
        if (p >= 256 && bit_get(p)) { bit_clr(p); free_count++; }      /* keep the first 1 MB */
}

static void mark_used(u64 addr, u64 pages)
{
    for (u64 p = addr / PAGE_SIZE; p < addr / PAGE_SIZE + pages && p < n_pages; p++)
        if (!bit_get(p)) { bit_set(p); free_count--; }
}

u64 page_alloc(size_t pages)
{
    if (!pages) return 0;
    u64 f = irq_save();
    for (int pass = 0; pass < 2; pass++) {
        size_t start = pass ? 256 : hint, run = 0;
        for (size_t p = start; p < n_pages; p++) {
            if (bit_get(p)) { run = 0; continue; }
            if (++run == pages) {
                size_t first = p + 1 - pages;
                for (size_t q = first; q <= p; q++) bit_set(q);
                free_count -= pages;
                if (pages == 1) hint = p + 1;
                irq_restore(f);
                memset((void *)(first * PAGE_SIZE), 0, pages * PAGE_SIZE);
                return first * PAGE_SIZE;
            }
        }
    }
    irq_restore(f);
    return 0;
}

void page_free(u64 addr, size_t pages)
{
    u64 f = irq_save();
    for (size_t p = addr / PAGE_SIZE; p < addr / PAGE_SIZE + pages && p < n_pages; p++)
        if (bit_get(p)) { bit_clr(p); free_count++; }
    if (addr / PAGE_SIZE < hint) hint = addr / PAGE_SIZE;
    irq_restore(f);
}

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
#define PTE_PWT 0x008ull
#define PTE_PCD 0x010ull
#define PTE_PS  0x080ull                 /* 2 MB page (in a page directory) */
#define PTE_PAT 0x080ull                 /* PAT bit (in a 4 KB page table entry) */
#define PTE_NX  (1ull << 63)
#define ADDR_MASK 0x000FFFFFFFFFF000ull

static u64 *pml4, *pdpt;
static u64 nx_bit;                        /* PTE_NX if the CPU supports it, else 0 */

static void invlpg(u64 a) { __asm__ volatile("invlpg (%0)" : : "r"(a) : "memory"); }

/* The 4 KB page table entry for an address, splitting a 2 MB page if needed. */
static u64 *pte_of(u64 addr)
{
    u64 *pd = (u64 *)(pdpt[(addr >> 30) & 511] & ADDR_MASK);
    if (!(pdpt[(addr >> 30) & 511] & PTE_P)) return NULL;
    u64 *pde = &pd[(addr >> 21) & 511];
    if (*pde & PTE_PS) {
        u64 *pt = (u64 *)page_alloc(1);
        if (!pt) return NULL;
        u64 base = *pde & 0x000FFFFFFFE00000ull, flags = *pde & (PTE_W | PTE_NX | PTE_PCD | PTE_PWT);
        for (int i = 0; i < 512; i++) pt[i] = (base + i * PAGE_SIZE) | flags | PTE_P;
        *pde = (u64)pt | PTE_P | PTE_W;
        for (int i = 0; i < 512; i++) invlpg(base + i * PAGE_SIZE);
    }
    return &((u64 *)(*pde & ADDR_MASK))[(addr >> 12) & 511];
}

void vm_protect(u64 addr, size_t size, int flags)
{
    for (u64 a = addr & ~(PAGE_SIZE - 1); a < addr + size; a += PAGE_SIZE) {
        u64 *e = pte_of(a);
        if (!e) continue;
        u64 v = (a & ADDR_MASK) | (*e & (PTE_PAT | PTE_PCD | PTE_PWT));
        if (flags & VM_PRESENT) v |= PTE_P;
        if (flags & VM_WRITE) v |= PTE_W;
        if (!(flags & VM_EXEC)) v |= nx_bit;
        *e = v;
        invlpg(a);
    }
}

int vm_query(u64 addr)
{
    u64 *pde = &((u64 *)(pdpt[(addr >> 30) & 511] & ADDR_MASK))[(addr >> 21) & 511];
    u64 e = (*pde & PTE_PS) ? *pde : ((u64 *)(*pde & ADDR_MASK))[(addr >> 12) & 511];
    return (e & PTE_P ? VM_PRESENT : 0) | (e & PTE_W ? VM_WRITE : 0) | (e & nx_bit ? 0 : VM_EXEC);
}

static void build_page_tables(u64 top)
{
    pml4 = (u64 *)page_alloc(1);
    pdpt = (u64 *)page_alloc(1);
    if (!pml4 || !pdpt) panic("out of memory for page tables");
    pml4[0] = (u64)pdpt | PTE_P | PTE_W;
    for (u64 g = 0; g < top >> 30; g++) {
        u64 *pd = (u64 *)page_alloc(1);
        if (!pd) panic("out of memory for page tables");
        for (u64 i = 0; i < 512; i++) pd[i] = ((g << 30) + (i << 21)) | PTE_P | PTE_W | PTE_PS;
        pdpt[g] = (u64)pd | PTE_P | PTE_W;
    }
}

static void enable_write_combining(void)
{
    u32 a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(d & (1u << 16)) || !boot.fb_base) return;       /* no PAT */
    u64 pat = rdmsr(0x277);
    pat = (pat & ~(0xFFull << 32)) | (0x01ull << 32);     /* PAT entry 4 = write-combining */
    __asm__ volatile("wbinvd" ::: "memory");
    wrmsr(0x277, pat);
    for (u64 a2 = boot.fb_base & ~(PAGE_SIZE - 1); a2 < boot.fb_base + boot.fb_size; a2 += PAGE_SIZE) {
        u64 *e = pte_of(a2);
        if (e) *e = (*e & ~(PTE_PCD | PTE_PWT)) | PTE_PAT;     /* index 4 */
    }
}

void mm_init(void)
{
    /* How far do usable memory and all reported addresses go? */
    u64 ram_top = 0, top = 4ull << 30;
    FOR_EACH_DESC(d) {
        u64 end = d->PhysicalStart + d->NumberOfPages * PAGE_SIZE;
        if ((usable_now(d->Type) || usable_later(d->Type) || d->Type == EfiLoaderCode || d->Type == EfiLoaderData) && end > ram_top)
            ram_top = end;
        /* Above 4 GB map only memory, not reserved areas or device windows
         * (64-bit PCI): no driver needs them yet, and they would cost page tables. */
        if (end > top && d->Type != EfiMemoryMappedIO && d->Type != EfiMemoryMappedIOPortSpace &&
            d->Type != EfiReservedMemoryType && d->Type != EfiUnusableMemory) top = end;
    }
    if (boot.fb_base + boot.fb_size > top) top = boot.fb_base + boot.fb_size;
    top = (top + (1ull << 30) - 1) & ~((1ull << 30) - 1);
    if (top > (512ull << 30)) top = 512ull << 30;
    if (ram_top > top) ram_top = top;

    /* Place the bitmap in the first conventional region big enough for it. */
    n_pages = ram_top / PAGE_SIZE;
    size_t bm_bytes = (n_pages + 7) / 8, bm_pages = (bm_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    FOR_EACH_DESC(d) {
        if (!bitmap && usable_now(d->Type) && d->PhysicalStart >= 0x100000 && d->NumberOfPages >= bm_pages)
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
    hint = 256;

    u32 a, b, c, dd;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(dd) : "a"(0x80000001), "c"(0));
    nx_bit = (dd & (1u << 20)) ? PTE_NX : 0;

    build_page_tables(top);
    __asm__ volatile("mov %0, %%cr3" : : "r"(pml4) : "memory");
    vm_protect(0, PAGE_SIZE, 0);                          /* NULL pointers fault */
    enable_write_combining();
    __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
    kprintf("[portals] memory: %llu MB usable, page tables map %llu GB%s\n",
            (u64)total_count * PAGE_SIZE >> 20, top >> 30, nx_bit ? " (no-execute on)" : "");
}

void mm_release_boot_memory(void)
{
    FOR_EACH_DESC(d) if (usable_later(d->Type)) mark_free(d->PhysicalStart, d->NumberOfPages);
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
#define BIG_LIMIT  (256 * 1024)

static hblock *free_list;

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

void *kmalloc(size_t size)
{
    if (size > (1ull << 36)) return NULL;
    u64 f = irq_save();
    void *r = NULL;
    if (size >= BIG_LIMIT) {
        size_t pages = (size + sizeof(hblock) + PAGE_SIZE - 1) / PAGE_SIZE;
        hblock *b = (hblock *)page_alloc(pages);
        if (b) { b->size = pages; b->magic = MAGIC_BIG; r = b + 1; }
        irq_restore(f);
        return r;
    }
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
    irq_restore(f);
    return r;
}

void kfree(void *p)
{
    if (!p) return;
    hblock *b = (hblock *)p - 1;
    u64 f = irq_save();
    if (b->magic == MAGIC_BIG) { b->magic = 0; page_free((u64)b, b->size); }
    else if (b->magic == MAGIC_USED) insert_free(b);
    else kprintf("[portals] kfree: bad pointer %p ignored\n", p);
    irq_restore(f);
}
