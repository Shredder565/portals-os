/*
 * files_abi.h - the system calls behind the Win32 file API, shared by the
 * kernel half (fs/win32/files_sys.c) and portals.dll (src/user/files.c).
 *
 * Numbers WF_SYS_BASE + WF_*: 0x1900..0x19FF (see kapi.h). Arguments in
 * the Windows syscall convention (r10, rdx, r8, r9, then the stack). Paths
 * are UTF-8, absolute or relative to the process's current directory (the
 * kernel keeps it, per process, inherited by child processes). Unless noted
 * a call returns 0 or a Win32 error code; WF_OPEN may return 183
 * (ERROR_ALREADY_EXISTS) together with a valid handle, like CreateFileW.
 *
 * File handles are ordinary kernel handles in the process's handle table:
 * CloseHandle, DuplicateHandle, WaitForSingleObject (always signalled) work
 * on them, and they are closed when the process ends.
 */
#ifndef PORTALS_FILES_ABI_H
#define PORTALS_FILES_ABI_H

#define WF_SYS_BASE 0x1900
#define WF_OPEN        0x1900   /* (path, access WF_A_*, share, disposition, flags|attributes, u64 *handle) */
#define WF_READ        0x1901   /* (h, buf, len, u32 *done, u64 offset or ~0 = current position) */
#define WF_WRITE       0x1902   /* (h, buf, len, u32 *done, u64 offset or ~0) */
#define WF_SEEK        0x1903   /* (h, s64 distance, whence 0/1/2, u64 *newpos) */
#define WF_SET_EOF     0x1904   /* (h): SetEndOfFile at the current position */
#define WF_FLUSH       0x1905   /* (h) */
#define WF_FSTAT       0x1906   /* (h, wf_info *) */
#define WF_STAT        0x1907   /* (path, wf_info *) */
#define WF_SET_ATTR    0x1908   /* (path, attributes) */
#define WF_SET_TIMES   0x1909   /* (h, u64 times[3]: creation, access, write; 0 = keep) */
#define WF_FIND_FIRST  0x190A   /* (pattern path, wf_info *, u64 *handle) */
#define WF_FIND_NEXT   0x190B   /* (h, wf_info *) -> 18 (ERROR_NO_MORE_FILES) at the end */
#define WF_MKDIR       0x190C   /* (path) */
#define WF_RMDIR       0x190D   /* (path) */
#define WF_DELETE      0x190E   /* (path) */
#define WF_RENAME      0x190F   /* (from, to, MOVEFILE_* flags) */
#define WF_COPY        0x1910   /* (from, to, fail_if_exists) */
#define WF_FULL_PATH   0x1911   /* (path, char out[WF_PATH_MAX]) */
#define WF_GET_CWD     0x1912   /* (char out[WF_PATH_MAX]) */
#define WF_SET_CWD     0x1913   /* (path) */
#define WF_DRIVES      0x1914   /* () -> bit mask, bit 0 = A: */
#define WF_VOLUME      0x1915   /* (drive letter, wf_volinfo *) */
#define WF_HANDLE_KIND 0x1916   /* (h) -> 0 not a file handle, 1 file, 2 directory, 3 find, 4 change notification */
#define WF_GET_PATH    0x1917   /* (h, char out[WF_PATH_MAX]) */
/* folder change notices (ReadDirectoryChangesW, FindFirstChangeNotification) */
#define WF_WATCH_READ  0x1918   /* (dir h, buf, len, u32 *got, filter | subtree << 31, timeout ms / ~0) -> 0, 258 timeout */
#define WF_WATCH_ASYNC 0x1919   /* (dir h, buf, len, OVERLAPPED *, filter | subtree << 31, event h or 0) -> 0 done, 997 pending */
#define WF_WATCH_CANCEL 0x191A  /* (dir h): CancelIo - a pending read ends with STATUS_CANCELLED */
#define WF_CHANGE_FIRST 0x191B  /* (path, subtree, filter, u64 *handle): a waitable change handle */
#define WF_CHANGE_NEXT  0x191C  /* (h): re-arm (stays signalled if more changes came) */
#define WF_SET_DELETE   0x191D  /* (h, on): the file goes when its last handle is closed (FILE_DISPOSITION_INFO) */
#define WF_RENAME_H     0x191E  /* (h, new path, replace): FILE_RENAME_INFO */
#define WF_LOCK         0x191F  /* (h, WF_LK_*, start, length): LockFileEx / UnlockFileEx -> 0, 33 taken, 158 not locked */
#define WF_LK_LOCK 0
#define WF_LK_LOCK_EXCLUSIVE 1
#define WF_LK_UNLOCK 2
/* sections and views (fs/win32/section.c) */
#define WF_SECTION_CREATE 0x1920 /* (file h or 0, PAGE_* | SEC_*, size, name or 0, u64 *h) -> 0 / 183 existed */
#define WF_SECTION_OPEN   0x1921 /* (name, access, u64 *h) */
#define WF_MAP_VIEW       0x1922 /* (section h, FILE_MAP_*, offset, size, u64 *base in/out) */
#define WF_UNMAP_VIEW     0x1923 /* (address in the view) */
#define WF_FLUSH_VIEW     0x1924 /* (address, size) */

#define WF_PATH_MAX 1024        /* UTF-8 bytes, with the 0 */

/* access bits (CreateFileW's GENERIC_* / FILE_* rights are mapped to these) */
#define WF_A_READ    1
#define WF_A_WRITE   2
#define WF_A_APPEND  4          /* FILE_APPEND_DATA without FILE_WRITE_DATA: every write at the end */
#define WF_A_DELETE  8          /* DELETE right (for share-mode checks) */
/* flags (high bits of the flags|attributes argument; the low 16 bits are FILE_ATTRIBUTE_*) */
#define WF_F_DELETE_ON_CLOSE 0x04000000
#define WF_F_BACKUP          0x02000000   /* FILE_FLAG_BACKUP_SEMANTICS: directories may be opened */

typedef struct {
    u32  attr;                  /* FILE_ATTRIBUTE_* */
    u32  nlinks;
    u64  size;
    u64  ctime, atime, mtime;   /* FILETIME */
    u64  index;                 /* a number that identifies the file on its volume */
    u32  serial;                /* volume serial number */
    char short_name[14];
    char name[770];             /* long name, UTF-8 */
} wf_info;

typedef struct {
    char label[34];
    char fs_name[8];
    u32  serial;
    u32  read_only;
    u32  cluster_size;
    u64  total_bytes, free_bytes;
} wf_volinfo;
#endif
