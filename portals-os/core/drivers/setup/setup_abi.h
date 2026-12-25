/*
 * setup_abi.h - system call 0x1E70: installing Portals to a disk (kernel half
 * drivers/setup/setup_sys.c, program apps/setup). Elevated administrators only.
 *
 *   u64 setup(op, arg, buffer, size)      0 = ok, else a Win32 error code
 *
 * Nothing is written before SU_FORMAT, and SU_FORMAT only does what a plan said:
 *   SU_PLAN    looks at the disk again and says in words what will be erased.
 *              The user reads exactly these lines and confirms them.
 *   SU_FORMAT  with that plan's number, once, within ten minutes, and only if the disk
 *              is still the one the plan was made for. Saves the first and last sectors,
 *              takes the disk's volumes away (refused while files on it are open)
 *              and formats the new partitions, which get drive letters. The partition
 *              table on the disk is still the old one.
 *   ... the program copies the files ...
 *   SU_COMMIT  everything written out, then the new partition table (second copy first)
 *   SU_ABORT   instead: forget it; the old table stays
 */
#ifndef PORTALS_SETUP_ABI_H
#define PORTALS_SETUP_ABI_H
#ifndef PORTALS_SETUP_T
#define PORTALS_SETUP_T
typedef unsigned char su8; typedef unsigned int su32; typedef unsigned long long su64;
#endif

#define SETUP_SYS 0x1E70

#define SU_INFO    0                    /* su_info */
#define SU_DISKS   1                    /* arg: index; su_disk; ERROR_NO_MORE_ITEMS (259) after the last */
#define SU_PARTS   2                    /* arg: disk << 16 | index; su_part; 259 */
#define SU_PLAN    3                    /* su_plan, in and out */
#define SU_FORMAT  4                    /* su_step */
#define SU_COMMIT  5                    /* su_step */
#define SU_ABORT   6                    /* - */
#define SU_BOOTVAR 7                    /* arg: 1 write, 0 remove; su_step.disk, .part_guid */
#define SU_HEAL    8                    /* arg: disk; writes the damaged copy of a GPT again from the good one */

typedef struct su_info {
    su32 vars;                          /* 1: the firmware's boot entries can be written */
    su32 secure_boot;                   /* 1: on (Portals is not signed: it would not start) */
    su32 disk_drives;                   /* bit 2 = C: is a disk: there is something to install from */
    su32 installed;                     /* 1: this Portals runs from its own partition, not from an installation stick */
} su_info;

/* su_disk.flags */
#define SUD_RUNNING   1                 /* Portals runs from it */
#define SUD_WHOLE_OK  2                 /* may be erased as a whole (after confirming) */
#define SUD_FREE_OK   4                 /* has free space that can be used */
#define SUD_PORTALS   8                 /* has a Portals installation */
#define SUD_DAMAGED   16                /* one copy of the partition table is damaged: SU_HEAL */
typedef struct su_disk {
    su32 flags, contents;               /* contents: PC_* bits (setup.h) of everything on it */
    su64 bytes, free_bytes;             /* free_bytes: the largest piece of free space */
    char name[16], model[48], serial[24];
    char table[8];                      /* "GPT", "MBR", "none", "?" */
    char what[160];                     /* in one line: "Windows (C:), EFI system partition ..." */
    char why_not_whole[160], why_not_free[160];
} su_disk;

typedef struct su_part {
    su32 no, flags;                     /* flags: PC_* ; no 0: free space */
    su64 bytes, offset;
    char letter;                        /* drive letter or 0 */
    char pad[7];
    char name[40], fs[24], what[96];
    su8  guid[16];
} su_part;

#define SUM_WHOLE   1                   /* erase the whole disk and install */
#define SUM_FREE    2                   /* install into the largest free space */
#define SUM_REMOVE  3                   /* take Portals' partitions out of the table */
#define SUM_ESP     4                   /* repair: format Portals' own EFI system partition anew */
#define SU_LINES 40
typedef struct su_plan {
    su32 mode, disk;                    /* in */
    su64 need;                          /* in: bytes the copied files take */
    su64 id;                            /* out: for SU_FORMAT / SU_COMMIT */
    su32 lines, erases;                 /* erases: lines that say what will be lost */
    char line[SU_LINES][160];           /* what will happen, as the user must see it */
} su_plan;
typedef struct su_step {
    su64 id;
    su32 disk, pad;
    char esp, root;                     /* SU_FORMAT, out: drive letters of the new partitions */
    char pad2[6];
    su8  part_guid[16];                 /* the Portals partition's (CORE.CFG, root=) */
    char part_text[40];                 /* the same as text */
    char backup[128];                   /* SU_FORMAT, out: where the old first and last sectors were saved */
} su_step;
#endif
