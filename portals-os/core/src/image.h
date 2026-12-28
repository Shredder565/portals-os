/* image.h - program images (image.c) for process.c, mm.c, se.c and the file API (fs/win32). */
#ifndef PORTALS_IMAGE_H
#define PORTALS_IMAGE_H
#include "core.h"

typedef struct image image_t;
typedef struct { u64 base, size, entry, stack_reserve; int is32, large; } image_info;    /* large: LARGE_ADDRESS_AWARE */

int  image_open(const char *path, const u8 *mem, u64 size, image_t **out);   /* 0 or a Win32 error; mem NULL: the file */
void image_close(image_t *im);
#define IMAGE_IS_EXE   1                     /* a program, not a DLL */
#define IMAGE_FIXED    2                     /* at its preferred address if it is free, whatever it allows */
#define IMAGE_ANY_KIND 4                     /* also a 32-bit file in a 64-bit process and the other way round: for its resources */
int  image_map(process_t *p, image_t *im, int flags, image_info *ii);        /* 0 or a Win32 error */
int  image_is32(image_t *im);
struct image_view *image_view_take(process_t *p, u64 base);
void image_view_put(struct image_view *v);
void image_exit(process_t *p);
u8  *image_manifest(image_t *im, u32 *size);
int  image_path_at(process_t *p, u64 addr, char *out, size_t n);
int  image_file_busy(const char *path);
void image_file_renamed(const char *from, const char *to);

/* a touched page is not there: 0 = it is now (or look again), else IMG_E_* */
#define IMG_E_NOT_MINE 1
#define IMG_E_IO       2                     /* STATUS_IN_PAGE_ERROR */
#define IMG_E_MEM      3                     /* no memory left */
int  image_fault(process_t *p, u64 addr, int write);
u32  image_reclaim(u32 want);                /* pages freed; may block */
u32  image_reclaim_locked(u32 want);
u64  image_cached_pages(void);

/* mm.c */
#define UVM_VIEW_W       1                   /* uvm_view_set: the shared frame, writable */
#define UVM_VIEW_PRIVATE 2                   /* a page of the process's own */
#define UVM_VIEW_NEW     4                   /* only if nothing is mapped there yet */
int  uvm_view_set(process_t *p, u64 va, u64 frame, int flags);
int  uvm_view_evict(process_t *p, u64 va, u64 frame, int force);   /* unmap it; 1 = it was used lately (and stays unless force) */
u64  page_alloc_user(void);                  /* a zeroed page for a program; leaves the kernel a reserve */
int  image_low_memory(void);
void tlb_shootdown(process_t *p);
#endif
