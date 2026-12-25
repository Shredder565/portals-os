/*
 * setup.h - what installing Portals to a disk is made of (see README.md in
 * this folder for the safety rules).
 *
 *   disktab.c  partition tables: reading and judging them (GPT, MBR), free
 *              space, planning, building a new table and writing it in an order
 *              that never leaves the disk without a valid one
 *   probe.c    what is in a partition: Windows, Linux, encrypted, RAID ...
 *   mkfs.c     our own formatters: NTFS and FAT32
 *   upcase.c   NTFS's case table (tools/mkupcase.py)
 *   setup_sys.c  the kernel side: which disks may be used and why not, the
 *              plan / confirm / format / commit steps, boot entries; system call
 *
 * All but setup_sys.c are plain C without kernel services: tests/setup/host
 * runs them on disk images, with a power cut after every single write.
 */
#ifndef PORTALS_SETUP_H
#define PORTALS_SETUP_H
#include "../storage/kglue.h"
#ifdef KG_HOST
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
#endif

/* A disk as the code here sees it (512-byte sectors). 0 = ok. */
typedef struct sio {
    void *ctx;
    int (*read)(void *ctx, u64 lba, u32 n, void *buf);
    int (*write)(void *ctx, u64 lba, u32 n, const void *buf);
    int (*flush)(void *ctx);
    u64 sectors;
} sio;

/* ---- disktab.c ---------------------------------------------------------------- */
typedef struct tpart {
    int  no;                            /* 1.. (GPT: table slot + 1; MBR: 1-4, logical ones from 5) */
    u64  first, last;
    u8   type[16], uniq[16];            /* GPT */
    u8   mbr;                           /* MBR type byte */
    char name[40];                      /* GPT name, ASCII for the display */
} tpart;
#define TAB_NONE 0                      /* no table (an empty disk, or a file system / something else right at the start) */
#define TAB_GPT  1
#define TAB_MBR  2
#define TAB_ODD  3                      /* something we do not understand: hands off */
#define TAB_PARTS 128
#define TAB_ENT_LBAS 32                 /* 128 entries of 128 bytes */
typedef struct disktab {
    int  kind;
    char why[120];                      /* TAB_ODD, or why the free space cannot be used ("" = it can) */
    int  damaged;                       /* GPT: 1 = the first copy is broken (the second one is used), 2 = the second one is */
    u8   disk_guid[16];
    u64  first_usable, last_usable, sectors;
    int  n;
    tpart p[TAB_PARTS];
    u8   ent[TAB_ENT_LBAS * 512];       /* the GPT entries as they are on the disk */
    u8   hdr[512];                      /* the header they came with */
} disktab;
int  tab_read(const sio *d, disktab *t);                                        /* -1: the disk cannot be read */
typedef struct tregion { u64 first, count; } tregion;
#define TAB_ALIGN 2048                                                          /* 1 MiB */
int  tab_free(const disktab *t, tregion *r, int max);                           /* free pieces, aligned, largest first */
/* A new table in memory: whole = 1 starts from nothing. */
int  tab_new(disktab *t, u64 sectors, const u8 disk_guid[16]);
int  tab_add(disktab *t, const u8 type[16], const u8 uniq[16], u64 first, u64 count, const char *name);   /* slot + 1, or -1 (no slot, overlap, out of range) */
int  tab_del(disktab *t, int no);
/* Write it. Second copy first, then the first one; `fresh`: also a protective MBR, last. Every step is flushed, so whenever the power goes
 * there is the old table or the new one. */
int  tab_commit(const sio *d, disktab *t, int fresh);
int  tab_heal(const sio *d, disktab *t);                                        /* t->damaged: write the broken copy again */
extern const u8 part_type_esp[16], portals_part_type[16];
u64  fnv64(const void *p, u64 n, u64 h);

/* ---- probe.c -------------------------------------------------------------------- */
#define PC_WINDOWS 1
#define PC_LINUX   2
#define PC_CRYPT   4                    /* BitLocker, LUKS ... */
#define PC_RAID    8                    /* one of several disks that belong together: RAID, LVM, Storage Spaces, dynamic disk, ZFS */
#define PC_EMPTY   16
#define PC_PORTALS 32
#define PC_ESP     64
#define PC_DATA    128                  /* a file system with (probably) somebody's files */
typedef struct probe { u32 flags; char fs[24]; char what[80]; } probe;
/* first / count: the partition (or the whole disk). type may be NULL. */
void probe_part(const sio *d, u64 first, u64 count, const u8 *type, u8 mbr, probe *o);
void probe_disk(const sio *d, probe *o);                                        /* signatures of the disk as a whole: RAID, a file system without a table */
const char *part_type_name(const u8 type[16]);

/* ---- mkfs.c ----------------------------------------------------------------------- */
int  mkfs_ntfs(const sio *d, u64 first, u64 count, const char *label, u64 serial, u64 now);      /* now: FILETIME */
int  mkfs_fat32(const sio *d, u64 first, u64 count, const char *label, u32 serial);
void setup_upcase(u16 *t);              /* upcase.c: 65536 entries */

/* ---- the sizes -------------------------------------------------------------------------- */
#define ESP_SECTORS (100ull * 2048)     /* 100 MB for our own EFI system partition */
#endif
