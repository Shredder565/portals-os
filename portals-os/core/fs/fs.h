/*
 * fs.h - what a file system driver gives the VFS (internal to core/fs).
 *
 * The VFS walks paths itself (readdir + case-insensitive compare), so a
 * file system only deals with nodes: one file or directory, described by
 * an fs_node the driver fills in. id[] is the driver's own (e.g. FAT:
 * first cluster and where the directory entry is; NTFS: MFT record).
 * id[1..3] must identify the node (the VFS compares them to find other
 * open handles of the same file); id[0] may change (FAT first cluster).
 */
#ifndef PORTALS_FS_H
#define PORTALS_FS_H
#include "vfs.h"

typedef struct {
    u32 attr;                               /* VFS_ATTR_* */
    u64 size;
    u64 ctime, atime, mtime;                /* FILETIME */
    u64 id[4];
} fs_node;

typedef struct fs_type {
    const char *name;
    int  (*mount)(blkdev *dev, void **vol);              /* VFS_E_NOT_SUPPORTED if not ours */
    void (*unmount)(void *vol);
    void (*volinfo)(void *vol, vfs_volinfo *out);
    void (*root)(void *vol, fs_node *out);
    /* Next entry of a directory from *pos on (skipping "." and ".."):
     * fills info (name, attr, size, times) and node; VFS_E_NO_MORE_FILES at the end. */
    int  (*readdir)(void *vol, const fs_node *dir, u64 *pos, vfs_info *info, fs_node *node);
    int  (*read)(void *vol, fs_node *n, u64 off, void *buf, u32 len, u32 *done);
    /* Write support (NULL = read-only file system). */
    int  (*write)(void *vol, fs_node *n, u64 off, const void *buf, u32 len, u32 *done);
    int  (*truncate)(void *vol, fs_node *n, u64 size);
    int  (*create)(void *vol, const fs_node *dir, const char *name, u32 attr, fs_node *out);
    int  (*remove)(void *vol, fs_node *n);               /* entry + data (directories: caller checks empty) */
    int  (*rename)(void *vol, fs_node *n, const fs_node *newdir, const char *newname);
    int  (*update)(void *vol, fs_node *n);               /* write attr and times back */
    int  (*sync)(void *vol);
} fs_type;

extern const fs_type fat_fs, ntfs_fs;

/* fsutil.c */
u32  utf8_next(const char **s);                          /* next code point, 0 at the end */
int  utf8_put(u32 c, char *out);                         /* bytes written (1..4) */
int  utf16_to_utf8z(const wchar *s, int n, char *out, int size);   /* 0-terminated; length */
int  utf8_to_utf16z(const char *s, wchar *out, int max);           /* length, -1 if too long */
u32  fs_upcase(u32 c);
int  fs_name_eq(const char *a, const char *b);           /* Windows: case-insensitive */
u64  dos_to_filetime(u16 date, u16 time, u8 tenths);
void filetime_to_dos(u64 ft, u16 *date, u16 *time, u8 *tenths);
#endif
