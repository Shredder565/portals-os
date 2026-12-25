/*
 * kglue.h - the thin adapter between the storage code and the kernel.
 *
 * Storage code (core/drivers/storage, core/fs) uses only what is named
 * here. In the kernel it maps 1:1 onto core/src/kapi.h (KAPI v1); on the
 * build machine (KG_HOST, unit tests) onto the C library. Names start with
 * sg_ ("storage glue") so they never clash with other drivers' glue.
 *
 * What kapi.h does not have (yet), kglue.c adds on top of it:
 *   - iterating several PCI capabilities with the same id (virtio);
 *   - the boot partition GUID (to make the boot volume C:).
 */
#ifndef PORTALS_KGLUE_H
#define PORTALS_KGLUE_H

#ifdef KG_HOST
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef uint16_t wchar;
#define sg_malloc(n)   calloc(1, (n))
#define sg_free(p)     free(p)
#define sg_log(...)    printf(__VA_ARGS__)
u64 sg_now_filetime(void);                    /* tests/storage/host_glue.c */
#else
#include "../../src/kapi.h"
#define sg_malloc(n)   kzalloc(n)             /* zeroed */
#define sg_free(p)     kfree(p)
#define sg_log(...)    kprintf(__VA_ARGS__)
#define sg_now_filetime() filetime_now()      /* 100 ns units since 1601 (Windows FILETIME) */
#endif

/* Small string helpers kapi.h does not list (the storage code needs
 * nothing beyond memcpy/memset/memcmp/strlen/strcmp/strcpy + these). */
static inline const char *sg_strchr(const char *s, int c)
{
    for (; *s; s++) if (*s == (char)c) return s;
    return c ? NULL : s;
}
static inline const char *sg_strrchr(const char *s, int c)
{
    const char *r = NULL;
    for (; *s; s++) if (*s == (char)c) r = s;
    return r;
}

/* A sleeping lock for file system state (the VFS, the block cache): a
 * thread that waits for it blocks (disk I/O may happen while it is held,
 * so it cannot be a spinlock). Recursive: the owner may take it again.
 * Free and uncontended it costs one atomic operation. Zero-initialised
 * (static) locks are ready to use. On the build machine
 * (unit tests, one thread) it does nothing. */
typedef struct {
#ifndef KG_HOST
    kevent_t ev[4];                           /* auto-reset: "it is the turn of ticket n", n % 4 */
#endif
    volatile u32 state;                       /* 0 = not set up yet, 1 = setting up, 2 = ready */
    volatile u32 owner;                       /* thread id, 0 = free */
    volatile u32 next, serving;               /* tickets: the next one to give out, the one that has the lock */
    int depth;
} sg_lock_t;
#ifdef KG_HOST
static inline void sg_lock(sg_lock_t *l) { l->depth++; }
static inline void sg_unlock(sg_lock_t *l) { l->depth--; }
#else
void sg_lock(sg_lock_t *l);
void sg_unlock(sg_lock_t *l);
#endif

/* The partition we booted from (GPT unique partition GUID), if known. */
int sg_boot_part_guid(u8 guid[16]);           /* 1 if known */

/* ---- kernel only: hardware -------------------------------------------- */
#ifndef KG_HOST
#define SG_TIMEOUT 5000                       /* ms for one disk command */

/* MMIO registers at base + offset. */
static inline u32  reg_r32(volatile void *b, u32 o) { return mmio_read32((volatile u8 *)b + o); }
static inline void reg_w32(volatile void *b, u32 o, u32 v) { mmio_write32((volatile u8 *)b + o, v); }
static inline u64  reg_r64(volatile void *b, u32 o) { return reg_r32(b, o) | (u64)reg_r32(b, o + 4) << 32; }
static inline void reg_w64(volatile void *b, u32 o, u64 v) { reg_w32(b, o, (u32)v); reg_w32(b, o + 4, (u32)(v >> 32)); }
static inline u16  reg_r16(volatile void *b, u32 o) { return *(volatile u16 *)((volatile u8 *)b + o); }
static inline void reg_w16(volatile void *b, u32 o, u16 v) { *(volatile u16 *)((volatile u8 *)b + o) = v; }
static inline u8   reg_r8(volatile void *b, u32 o) { return *((volatile u8 *)b + o); }
static inline void reg_w8(volatile void *b, u32 o, u8 v) { *((volatile u8 *)b + o) = v; }

/* Wait until cond is true or ms pass; 1 if it became true (busy wait). */
#define sg_wait(cond, ms) ({ u64 t_ = tick_ms() + (ms); int ok_ = 1; \
    while (!(cond)) { if (tick_ms() > t_) { ok_ = 0; break; } cpu_relax(); } ok_; })

/* Interrupts: MSI-X (every table entry -> one vector) or MSI. Returns the
 * vector, or -1 if the device has neither: the driver then polls. Legacy
 * INTx is not used (needs shared, level-triggered handling). */
int sg_irq_setup(pci_dev_t *d, irq_handler_t h, void *ctx);
extern volatile u64 storage_irqs;             /* interrupts handled (for tests) */

/* Wait for a command to complete: sleep on the driver's event if it has an
 * interrupt (re-checking cond every 10 ms in case one is lost), else poll. */
#define sg_wait_irq(ev, irq, cond, ms) ({ u64 t_ = tick_ms() + (ms); int ok_ = 1; \
    while (!(cond)) { u64 n_ = tick_ms(); if (n_ > t_) { ok_ = 0; break; } \
        if ((irq) >= 0) kevent_wait(ev, t_ - n_ < 10 ? t_ - n_ + 1 : 10); else cpu_relax(); } ok_; })

/* Next capability with this id after offset `after` (0 = first); 0 if none. */
u8    sg_pci_cap(pci_dev_t *d, u8 id, u8 after);
/* DMA memory: zeroed, page aligned, physically contiguous, below 4 GB. */
void *sg_dma_alloc(u64 size, u64 *phys);
#endif

#endif
