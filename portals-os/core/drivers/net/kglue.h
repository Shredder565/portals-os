/*
 * kglue.h - the thin adapter between the network code and the kernel.
 *
 * Everything in core/drivers/net and core/net uses only what is named here.
 * In the kernel it maps onto core/src/kapi.h (KAPI v1); built with
 * -DNET_HOST (unit tests in core/tests/net) onto the host's C library.
 * Names start with ng_ ("net glue") so they never clash with other glue.
 *
 * What kapi.h does not have (yet), kglue.c adds on top of it:
 *   - MSI-X (virtio-net has no plain MSI);
 *   - a recursive lock (a stack function holding the lock may call another
 *     that takes it again);
 *   - strchr/strstr/strtoul/case-insensitive compare.
 */
#ifndef PORTALS_NET_KGLUE_H
#define PORTALS_NET_KGLUE_H

#ifdef NET_HOST
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int64_t s64;
#define kmalloc malloc
#define kfree free
#define kprintf printf
#define fmt_snprintf snprintf
#else
#include "../../src/kapi.h"
#endif

/* ---- time and waiting -------------------------------------------------- */
u64  ng_now_ms(void);                   /* milliseconds since boot */
void ng_wait(void);                     /* a blocked caller sleeps a little (about 1 ms) */
u32  ng_random(void);                   /* not cryptographic: TCP ISNs, DNS ids */
u32  ng_time2000(void);                 /* wall clock: seconds since 2000-01-01 UTC (0 if unknown) */

/* ---- the stack's lock: recursive, interrupts off while held ------------- */
u64  ng_lock(void);
void ng_unlock(u64 flags);

/* ---- the network thread: runs fn() whenever ng_wake() is called (from a
 * NIC interrupt) or every 10 ms. Without kernel threads (test harness) it
 * returns -1 and the stack is driven by whoever waits on it. */
int  ng_thread_start(void (*fn)(void));
void ng_wake(void);                     /* safe in interrupt handlers */

/* ---- small string helpers kapi.h does not list ------------------------- */
const char *ng_strchr(const char *s, int c);
const char *ng_strstr(const char *h, const char *n);
unsigned long long ng_strtoul(const char *s, const char **end, int base);
int  ng_stricmp(const char *a, const char *b);
const char *ng_process_name(void);      /* the calling process's program name ("" in kernel threads) */

#ifndef NET_HOST
/* ---- DMA memory: contiguous, zeroed, below 4 GB (page_alloc) ----------- */
void *ng_dma_alloc(size_t bytes, u64 *phys);
static inline u8   ng_rd8(volatile void *p)  { return *(volatile u8 *)p; }
static inline u16  ng_rd16(volatile void *p) { return *(volatile u16 *)p; }
static inline u32  ng_rd32(volatile void *p) { return *(volatile u32 *)p; }
static inline void ng_wr8(volatile void *p, u8 v)   { *(volatile u8 *)p = v; }
static inline void ng_wr16(volatile void *p, u16 v) { *(volatile u16 *)p = v; }
static inline void ng_wr32(volatile void *p, u32 v) { *(volatile u32 *)p = v; }

/* ---- interrupts --------------------------------------------------------
 * ng_irq_pci(): MSI-X table entry 0 if allow_msix and the device has MSI-X,
 * else what irq_register_pci does (MSI, or the legacy INTx line: shared and
 * level-triggered, so the handler must check that its device interrupted).
 * Returns 2 for MSI-X, 1 for MSI/INTx, 0 for none (then the network thread
 * polls the card). */
int  ng_irq_pci(pci_dev_t *d, irq_handler_t h, void *ctx, int allow_msix);
#endif

#endif
