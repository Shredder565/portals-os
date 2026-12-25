/*
 * vfs.h - files for Windows programs: drive letters, Windows paths, handles.
 *
 * Paths are UTF-8, absolute, Windows style: "C:\Users\Me\file.txt"
 * ('/' also accepted, case-insensitive, "." and ".." resolved). The
 * kernel32 layer keeps the current directory and turns relative paths into
 * absolute ones with vfs_full_path() (GetFullPathNameW), and converts
 * UTF-16 <-> UTF-8 at its boundary.
 *
 * Every function returns 0 (VFS_OK) or a Win32 error code, so kernel32
 * can SetLastError() it unchanged.
 *
 * Win32 -> VFS:
 *   CreateFileW            vfs_open(path, access, disposition, attr, &f)
 *   ReadFile / WriteFile   vfs_read / vfs_write (at the handle's position)
 *   SetFilePointerEx       vfs_seek
 *   GetFileSizeEx          vfs_fstat(f, &info) -> info.size
 *   SetEndOfFile           vfs_truncate(f, current position)
 *   FlushFileBuffers       vfs_flush
 *   CloseHandle            vfs_close
 *   GetFileAttributes(Ex)W vfs_stat
 *   SetFileAttributesW     vfs_set_attr;   SetFileTime: vfs_set_times
 *   FindFirstFileW/Next    vfs_opendir(dir) + vfs_readdir + vfs_match(pattern, name)
 *   FindClose              vfs_closedir
 *   CreateDirectoryW       vfs_mkdir;      RemoveDirectoryW: vfs_rmdir
 *   DeleteFileW            vfs_delete
 *   MoveFileW / MoveFileExW vfs_rename (MOVEFILE_REPLACE_EXISTING: replace = 1)
 *   GetFullPathNameW       vfs_full_path
 *   GetLogicalDrives       vfs_drives()
 *   GetVolumeInformationW / GetDiskFreeSpaceExW   vfs_volume_info
 */
#ifndef PORTALS_VFS_H
#define PORTALS_VFS_H
#include "../drivers/storage/blk.h"

/* Win32 error codes */
#define VFS_OK                    0
#define VFS_E_FILE_NOT_FOUND      2      /* ERROR_FILE_NOT_FOUND */
#define VFS_E_PATH_NOT_FOUND      3      /* ERROR_PATH_NOT_FOUND */
#define VFS_E_TOO_MANY_OPEN       4
#define VFS_E_ACCESS_DENIED       5
#define VFS_E_INVALID_HANDLE      6
#define VFS_E_NO_MEMORY           8      /* ERROR_NOT_ENOUGH_MEMORY */
#define VFS_E_INVALID_DRIVE       15
#define VFS_E_NOT_SAME_DEVICE     17
#define VFS_E_NO_MORE_FILES       18
#define VFS_E_WRITE_PROTECT       19
#define VFS_E_IO                  31     /* ERROR_GEN_FAILURE */
#define VFS_E_SHARING_VIOLATION   32     /* deleting or replacing an open file */
#define VFS_E_HANDLE_EOF          38
#define VFS_E_NOT_SUPPORTED       50
#define VFS_E_FILE_EXISTS         80
#define VFS_E_INVALID_PARAMETER   87
#define VFS_E_DISK_FULL           112
#define VFS_E_NEGATIVE_SEEK       131
#define VFS_E_INVALID_NAME        123
#define VFS_E_DIR_NOT_EMPTY       145
#define VFS_E_ALREADY_EXISTS      183
#define VFS_E_FILENAME_TOO_LONG   206
#define VFS_E_DISK_CORRUPT        1392   /* ERROR_FILE_CORRUPT */

/* File attributes: the FILE_ATTRIBUTE_* values */
#define VFS_ATTR_READONLY   0x01
#define VFS_ATTR_HIDDEN     0x02
#define VFS_ATTR_SYSTEM     0x04
#define VFS_ATTR_DIRECTORY  0x10
#define VFS_ATTR_ARCHIVE    0x20
#define VFS_ATTR_NORMAL     0x80

/* vfs_open access (GENERIC_READ / GENERIC_WRITE map to these) */
#define VFS_READ  1
#define VFS_WRITE 2
/* vfs_open disposition: the CreateFileW values */
#define VFS_CREATE_NEW        1
#define VFS_CREATE_ALWAYS     2
#define VFS_OPEN_EXISTING     3
#define VFS_OPEN_ALWAYS       4
#define VFS_TRUNCATE_EXISTING 5
/* vfs_seek whence: FILE_BEGIN / FILE_CURRENT / FILE_END */
#define VFS_SEEK_SET 0
#define VFS_SEEK_CUR 1
#define VFS_SEEK_END 2

#define VFS_NAME_MAX 768                 /* UTF-8 bytes incl. the 0: 255 UTF-16 units, 3 bytes each */
#define VFS_PATH_MAX 1024

typedef struct {                         /* WIN32_FIND_DATAW / FILE_ATTRIBUTE_DATA */
    char name[VFS_NAME_MAX];             /* long name, UTF-8 */
    char short_name[14];                 /* 8.3 name ("" if the FS has none) */
    u32  attr;                           /* VFS_ATTR_* */
    u64  size;
    u64  ctime, atime, mtime;            /* FILETIME: 100 ns since 1601-01-01 UTC */
} vfs_info;

typedef struct {                         /* GetVolumeInformationW / GetDiskFreeSpaceExW */
    char label[34];
    char fs_name[8];                     /* "FAT32", "FAT16", "FAT12", "NTFS" */
    u32  serial;
    u32  read_only;
    u32  cluster_size;
    u64  total_bytes, free_bytes;
} vfs_volinfo;

typedef struct vfs_file vfs_file;
typedef struct vfs_dir  vfs_dir;

/* Volumes. In the kernel, kapi's fs_automount() mounts every FAT/exFAT/NTFS
 * block device and hands out the letters (the VFS registers itself as a
 * kapi file system); vfs_init() just runs it. Without kapi (unit tests),
 * vfs_init() mounts everything itself: C: = the boot partition (or the
 * first volume with a \PORTALS folder, or the first volume), then D:, E:... */
void vfs_init(void);
int  vfs_mount(char letter, blkdev *dev);      /* tests: letter 0 = next free */
u32  vfs_drives(void);                         /* bit 0 = A:, bit 2 = C: ... */
int  vfs_volume_info(char letter, vfs_volinfo *out);
#ifndef KG_HOST
int  vfs_detach(int (*is_it)(blockdev_t *b, void *ctx), void (*take)(void *ctx), void *ctx);   /* setup: with nobody in the file system: if no file is open on those volumes, write them out and take(ctx); else how many are open (-1: Portals runs from one) */
#endif
int  vfs_sync(void);                           /* write back everything (shutdown) */
const char *vfs_volume_note(char letter);      /* NTFS: why it is (not) writable; else NULL */

/* Files. vfs_open with VFS_OPEN_ALWAYS / VFS_CREATE_ALWAYS on a file that
 * already exists returns VFS_E_ALREADY_EXISTS (183) AND a valid handle,
 * exactly like CreateFileW (success, GetLastError() == ERROR_ALREADY_EXISTS).
 * Directories can be opened read-only (FILE_FLAG_BACKUP_SEMANTICS). */
int  vfs_open(const char *path, int access, int disposition, u32 attr, vfs_file **out);
int  vfs_read(vfs_file *f, void *buf, u32 len, u32 *done);      /* *done = 0 at end of file */
int  vfs_write(vfs_file *f, const void *buf, u32 len, u32 *done);
int  vfs_seek(vfs_file *f, long long off, int whence, u64 *newpos);
int  vfs_truncate(vfs_file *f, u64 size);      /* SetEndOfFile: grow or shrink */
int  vfs_flush(vfs_file *f);
int  vfs_fstat(vfs_file *f, vfs_info *out);
int  vfs_close(vfs_file *f);

/* Names */
int  vfs_stat(const char *path, vfs_info *out);
/* The security descriptor stored with the file (NTFS); VFS_E_NOT_SUPPORTED on FAT/exFAT,
 * which have none (the kernel's src/se.c then applies its own policy). */
int  vfs_get_security(const char *path, u8 *buf, u32 max, u32 *len);
int  vfs_set_attr(const char *path, u32 attr);
int  vfs_set_times(const char *path, u64 ctime, u64 atime, u64 mtime);   /* 0 = leave as is */
int  vfs_mkdir(const char *path);
int  vfs_rmdir(const char *path);              /* must be empty */
int  vfs_delete(const char *path);             /* files only */
int  vfs_rename(const char *from, const char *to, int replace);

/* Directories: entries come without "." and ".." (kernel32 adds them for
 * FindFirstFileW("dir\*") like Windows if it wants). */
int  vfs_opendir(const char *path, vfs_dir **out);
int  vfs_readdir(vfs_dir *d, vfs_info *out);   /* VFS_E_NO_MORE_FILES at the end */
void vfs_closedir(vfs_dir *d);

/* Change notices (ReadDirectoryChangesW, FindFirstChangeNotification:
 * fs/win32/files_sys.c). After every change the VFS calls the hook with the
 * folder's full path ("D:\a\b", "D:\" for a root), the name in it, a
 * FILE_ACTION_* value and the FILE_NOTIFY_CHANGE_* bits the change touches.
 * The hook runs with the VFS lock held: it must not call the VFS. */
#define VFS_ACT_ADDED     1
#define VFS_ACT_REMOVED   2
#define VFS_ACT_MODIFIED  3
#define VFS_ACT_OLD_NAME  4
#define VFS_ACT_NEW_NAME  5
#define VFS_CH_FILE_NAME  0x01
#define VFS_CH_DIR_NAME   0x02
#define VFS_CH_ATTRIBUTES 0x04
#define VFS_CH_SIZE       0x08
#define VFS_CH_LAST_WRITE 0x10
#define VFS_CH_LAST_ACCESS 0x20
#define VFS_CH_CREATION   0x40
typedef void (*vfs_notify_fn)(const char *dir, const char *name, int action, u32 what);
void vfs_set_notify(vfs_notify_fn fn);

/* Helpers */
int  vfs_match(const char *pattern, const char *name);   /* Windows wildcards * and ?, case-insensitive */
int  vfs_full_path(const char *cwd, const char *path, char *out, u32 size);
#endif
