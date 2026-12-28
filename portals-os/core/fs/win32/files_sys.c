/*
 * files_sys.c - the kernel half of the Win32 file API: system calls
 * 0x1900..0x19FF (files_abi.h) over the VFS, open files as kernel objects
 * in the process handle tables, current directories, programs from the
 * disks, and the shell's file commands (dir, cd, type, copy, del, mkdir,
 * rmdir, drives).
 *
 * An open file is a kobj_ext (core.h): its handle can be closed,
 * duplicated (both handles then share one file position, as on Windows)
 * and waited on (always signalled); when the last handle goes, destroy()
 * closes the VFS file (and deletes it for FILE_FLAG_DELETE_ON_CLOSE).
 * Share modes are checked here against the other open files of the same
 * path. Every user pointer is copied with copy_from_user/copy_to_user
 * (data through a 64 KB kernel buffer); the VFS has its own lock, and each
 * open file a lock of its own so that one handle's position stays right
 * when several threads use it.
 *
 * The current directory lives in process_t.cwd ("C:\Users\Me", no final
 * '\' except for a root); process_create copies the parent's (the shell
 * has one too). Relative paths in every call are resolved against it.
 *
 * Folder change notices: the VFS reports every change (vfs_set_notify); a
 * directory handle that ReadDirectoryChangesW used gets a watch that keeps
 * FILE_NOTIFY_INFORMATION records until they are read (synchronously, or
 * into the buffer of a pending OVERLAPPED read: the kernel writes the
 * records and the OVERLAPPED, then sets its event). FindFirstChange-
 * Notification handles are waitable objects that become signalled.
 * ReadFile/WriteFile tell section.c, so mapped views of a file stay coherent.
 */
#include "kio.h"
#include "../fs.h"
#include "files_abi.h"

#define ERROR_INVALID_FUNCTION   1
#define ERROR_NOACCESS           998
#define ERROR_INVALID_HANDLE     6
#define ERROR_NOT_ENOUGH_MEMORY  8
#define ERROR_ACCESS_DENIED      5
#define ERROR_SHARING_VIOLATION  32
#define ERROR_INVALID_PARAMETER  87
#define ERROR_FILENAME_EXCED_RANGE 206
#define ERROR_DIRECTORY          267

#define FILE_SHARE_READ   1
#define FILE_SHARE_WRITE  2
#define FILE_SHARE_DELETE 4
#define MOVEFILE_REPLACE_EXISTING 1
#define MOVEFILE_COPY_ALLOWED     2

#define K_FILE 1
#define K_DIR  2
#define K_FIND 3
#define K_CHANGE 4                       /* FindFirstChangeNotification */
#define STATUS_PENDING   0x103
#define STATUS_CANCELLED 0xC0000120u
#define ERROR_IO_PENDING 997
#define ERROR_OPERATION_ABORTED 995

int  uvm_write(process_t *p, u64 va, const void *src, u64 n);              /* src/mm.c */
void mmsec_before_read(const char *path);                                  /* section.c */
void mmsec_after_write(const char *path, u64 off, const void *buf, u32 len);
int  image_file_busy(const char *path);                                    /* src/image.c: a program or DLL runs from this file */
void image_file_renamed(const char *from, const char *to);
struct watch;

typedef struct wf_obj {
    kobj_ext x;
    int kind;
    vfs_file *f;                         /* K_FILE, K_DIR */
    vfs_dir *d;                          /* K_FIND */
    u32 access, share, flags;
    sg_lock_t lk;                        /* one operation at a time on this file object */
    char *path;                          /* full path (K_FIND: the directory) */
    char pattern[VFS_NAME_MAX];          /* K_FIND */
    int dots;                            /* K_FIND: "." and ".." still to come (2, 1, 0) */
    struct watch *w;                     /* K_DIR (ReadDirectoryChangesW), K_CHANGE */
    struct wf_obj *next;                 /* list of open files (share modes) */
} wf_obj;

static void watch_drop(wf_obj *o);
static const io_ops wf_ops;
/* src/se.c: may the calling program do this? (0 or ERROR_ACCESS_DENIED; kernel callers always may) */
u32 se_file_access(const char *full, u32 wf_access, u32 disp, u32 flags) __attribute__((weak));
u32 se_file_op(const char *full, int op) __attribute__((weak));
u32 se_file_list(const char *dir) __attribute__((weak));                    /* FILE_LIST_DIRECTORY (FindFirstFile) */
u32 se_file_stat(const char *full) __attribute__((weak));                   /* FILE_READ_ATTRIBUTES, or list on the folder */
u32 se_file_execute(const char *full) __attribute__((weak));                /* FILE_EXECUTE (programs and DLLs) */
u32 se_file_rename(const char *from, const char *to) __attribute__((weak));
void se_file_created(const char *full, int is_dir) __attribute__((weak));   /* lpSecurityAttributes of the new file */
void se_file_deleted(const char *full) __attribute__((weak));
void se_file_renamed(const char *from, const char *to) __attribute__((weak));

static wf_obj *open_list;
static sg_lock_t list_lk;

/* ---- byte range locks (LockFileEx). The owner is the open file; closing it lets go of them. Under list_lk. ---- */
#define ERROR_LOCK_VIOLATION 33
#define ERROR_NOT_LOCKED 158
typedef struct flock { struct flock *next; wf_obj *o; u64 a, z; int excl; } flock;    /* the bytes a..z, z included */
static flock *volatile flocks;
static char shell_cwd[260] = "C:\\";

const char *winfile_shell_cwd(void) { return shell_cwd; }

/* ---- helpers ------------------------------------------------------------------ */
static const char *cwd_of(void)
{
    process_t *p = current_process();
    return p && p->cwd[0] ? p->cwd : shell_cwd;
}

/* A user string into buf (VFS_PATH_MAX bytes); 0 or an error. */
static u32 user_str(u64 u, char *buf)
{
    if (!u) return ERROR_INVALID_PARAMETER;
    int n = strncpy_from_user(buf, (const char *)u, VFS_PATH_MAX);
    if (n < 0) return ERROR_NOACCESS;
    if (n >= VFS_PATH_MAX - 1) return ERROR_FILENAME_EXCED_RANGE;
    return 0;
}

/* Relative -> absolute ("C:\a\b"), with the current directory. */
static u32 full_path(const char *in, char *out)
{
    if (!in[0]) return VFS_E_PATH_NOT_FOUND;
    return (u32)vfs_full_path(cwd_of(), in, out, VFS_PATH_MAX);
}

void wow_redirect(char *path, size_t max);                /* src/wow.c: C:\PORTALS\SYSTEM for 32-bit programs */
/* User path -> kernel buffer with the absolute path. */
static u32 user_path(u64 u, char *out)
{
    char *tmp = kmalloc(VFS_PATH_MAX);
    if (!tmp) return ERROR_NOT_ENOUGH_MEMORY;
    u32 e = user_str(u, tmp);
    if (!e) e = full_path(tmp, out);
    if (!e) wow_redirect(out, VFS_PATH_MAX);
    kfree(tmp);
    return e;
}

static void info_out(const vfs_info *in, wf_info *o, const char *path)
{
    memset(o, 0, sizeof *o);
    o->attr = in->attr ? in->attr : VFS_ATTR_NORMAL;
    o->size = (o->attr & VFS_ATTR_DIRECTORY) ? 0 : in->size;
    o->ctime = in->ctime; o->atime = in->atime; o->mtime = in->mtime;
    o->nlinks = 1;
    size_t l = strlen(in->name);
    if (l >= sizeof o->name) l = sizeof o->name - 1;
    memcpy(o->name, in->name, l);
    memcpy(o->short_name, in->short_name, sizeof o->short_name - 1);
    if (path) {
        vfs_volinfo vi;
        if (!vfs_volume_info(path[0], &vi)) o->serial = vi.serial;
        u64 h = 14695981039346656037ull;                     /* FNV-1a of the upper-case path */
        for (const char *p = path; *p; p++) { u32 c = (u8)*p; if (c >= 'a' && c <= 'z') c -= 32; h = (h ^ c) * 1099511628211ull; }
        o->index = h;
    }
}

static const char *base_of(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++) if (*p == '\\') b = p + 1;
    return b;
}

static int same_path(const char *a, const char *b) { return fs_name_eq(a, b); }

/* ---- open file objects ------------------------------------------------------------ */
static void wf_destroy(kobj_ext *x)
{
    wf_obj *o = (wf_obj *)x;
    int del = 0;
    sg_lock(&list_lk);
    for (wf_obj **pp = &open_list; *pp; pp = &(*pp)->next) if (*pp == o) { *pp = o->next; break; }
    for (flock **pp = (flock **)&flocks; *pp; ) if ((*pp)->o == o) { flock *l = *pp; *pp = l->next; kfree(l); } else pp = &(*pp)->next;
    if (o->flags & WF_F_DELETE_ON_CLOSE) {
        del = 1;                                            /* the last handle of that file deletes it */
        for (wf_obj *q = open_list; q; q = q->next)
            if (q->kind != K_FIND && same_path(q->path, o->path)) { q->flags |= WF_F_DELETE_ON_CLOSE; del = 0; break; }
    }
    sg_unlock(&list_lk);
    if (o->w) watch_drop(o);
    if (o->f) vfs_close(o->f);
    if (o->d) vfs_closedir(o->d);
    if (del) { if (o->kind == K_DIR) vfs_rmdir(o->path); else vfs_delete(o->path); if (se_file_deleted) se_file_deleted(o->path); }
    kfree(o->path);
    kfree(o);
}

static wf_obj *wf_new(int kind, const char *path)
{
    wf_obj *o = kzalloc(sizeof *o);
    if (!o) return NULL;
    o->path = kmalloc(strlen(path) + 1);
    if (!o->path) { kfree(o); return NULL; }
    strcpy(o->path, path);
    obj_init(&o->x.h, OBJ_EXT);
    o->x.h.signaled = 1;                                    /* waiting on a file returns at once */
    o->x.destroy = wf_destroy;
    o->kind = kind;
    return o;
}

/* The handle's object (a reference held: wf_put), or NULL if it is not ours. */
static wf_obj *wf_get(u64 h, int kind)
{
    kobj *k = handle_get(current_process(), h, OBJ_EXT);
    if (!k) return NULL;
    wf_obj *o = (wf_obj *)k;
    if (o->x.destroy != wf_destroy || (kind && o->kind != kind && !(kind == K_FILE && o->kind == K_DIR))) { kobj_unref(k); return NULL; }
    return o;
}
static void wf_put(wf_obj *o) { kobj_unref(&o->x.h); }

static u64 new_handle(wf_obj *o)
{
    u64 h = handle_add(current_process(), &o->x.h);
    kobj_unref(&o->x.h);                                    /* the handle holds it now */
    return h;
}

/* Would opening path with this access/share conflict with an open file? (list_lk held) */
static int share_conflict(const char *path, u32 access, u32 share)
{
    for (wf_obj *q = open_list; q; q = q->next) {
        if (q->kind == K_FIND || q->kind == K_CHANGE || !same_path(q->path, path)) continue;
        if (((access & WF_A_READ) && !(q->share & FILE_SHARE_READ)) ||
            ((access & (WF_A_WRITE | WF_A_APPEND)) && !(q->share & FILE_SHARE_WRITE)) ||
            ((access & WF_A_DELETE) && !(q->share & FILE_SHARE_DELETE)) ||
            ((q->access & WF_A_READ) && !(share & FILE_SHARE_READ)) ||
            ((q->access & (WF_A_WRITE | WF_A_APPEND)) && !(share & FILE_SHARE_WRITE)) ||
            ((q->access & WF_A_DELETE) && !(share & FILE_SHARE_DELETE))) return 1;
    }
    return 0;
}
static int is_open_path(const char *path)
{
    sg_lock(&list_lk);
    int r = 0;
    for (wf_obj *q = open_list; q && !r; q = q->next) if (q->kind != K_FIND && q->kind != K_CHANGE && same_path(q->path, path)) r = 1;
    sg_unlock(&list_lk);
    return r;
}

/* Some open handle of path does not share deleting (and renaming) it. */
static int delete_blocked(const char *path)
{
    sg_lock(&list_lk);
    int r = 0;
    for (wf_obj *q = open_list; q && !r; q = q->next)
        if (q->kind != K_FIND && q->kind != K_CHANGE && !(q->share & FILE_SHARE_DELETE) && same_path(q->path, path)) r = 1;
    sg_unlock(&list_lk);
    return r;
}
/* The file (or folder with everything open in it) has a new name. */
static void open_renamed(const char *from, const char *to)
{
    size_t fl = strlen(from);
    sg_lock(&list_lk);
    for (wf_obj *q = open_list; q; q = q->next) {
        size_t ql = strlen(q->path);
        if (ql < fl) continue;
        char c = q->path[fl];
        q->path[fl] = 0;
        int same = (!c || c == '\\') && same_path(q->path, from);
        q->path[fl] = c;
        if (!same) continue;
        char *n = kmalloc(strlen(to) + ql - fl + 1);
        if (n) { strcpy(n, to); strcat(n, q->path + fl); kfree(q->path); q->path = n; }
    }
    sg_unlock(&list_lk);
}

/* Open (kernel side, also for the shell): returns 0 / 183 and the object. */
static u32 open_obj(const char *full, u32 access, u32 share, u32 disp, u32 fa, wf_obj **out)
{
    *out = NULL;
    vfs_info info;
    int exists = vfs_stat(full, &info) == 0;
    int isdir = exists && (info.attr & VFS_ATTR_DIRECTORY);
    if (isdir && !(fa & WF_F_BACKUP)) return ERROR_ACCESS_DENIED;          /* like Windows without BACKUP_SEMANTICS */
    if (isdir && (access & (WF_A_WRITE | WF_A_APPEND)) && disp != VFS_OPEN_EXISTING && disp != VFS_OPEN_ALWAYS) return ERROR_ACCESS_DENIED;
    if (fa & WF_F_DELETE_ON_CLOSE) access |= WF_A_DELETE;
    if (exists && !isdir && ((access & (WF_A_WRITE | WF_A_APPEND)) || disp == VFS_CREATE_ALWAYS || disp == VFS_TRUNCATE_EXISTING) &&
        image_file_busy(full)) return ERROR_SHARING_VIOLATION;              /* a running program: its pages come from the file */
    sg_lock(&list_lk);
    if (share_conflict(full, access, share)) { sg_unlock(&list_lk); return ERROR_SHARING_VIOLATION; }
    int vacc = isdir ? VFS_READ : ((access & WF_A_READ) || !(access & (WF_A_WRITE | WF_A_APPEND)) ? VFS_READ : 0) |
                                  (access & (WF_A_WRITE | WF_A_APPEND) ? VFS_WRITE : 0);
    if ((disp == VFS_CREATE_ALWAYS || disp == VFS_TRUNCATE_EXISTING) && !(vacc & VFS_WRITE)) {
        if (disp == VFS_TRUNCATE_EXISTING) { sg_unlock(&list_lk); return ERROR_INVALID_PARAMETER; }
        vacc |= VFS_WRITE;
    }
    vfs_file *f;
    int e = vfs_open(full, vacc, (int)disp, fa & 0xFFFF, &f);
    if (e && e != VFS_E_ALREADY_EXISTS) { sg_unlock(&list_lk); return (u32)e; }
    wf_obj *o = wf_new(isdir ? K_DIR : K_FILE, full);
    if (!o) { vfs_close(f); sg_unlock(&list_lk); return ERROR_NOT_ENOUGH_MEMORY; }
    o->x.io = &wf_ops; o->x.async = (fa & 0x40000000u) != 0;       /* FILE_FLAG_OVERLAPPED */
    o->f = f; o->access = access; o->share = share; o->flags = fa & (WF_F_DELETE_ON_CLOSE | WF_F_BACKUP);
    o->next = open_list; open_list = o;
    sg_unlock(&list_lk);
    *out = o;
    return (u32)e;
}

/* Copy a file (CopyFile, the shell's copy). */
static u32 copy_file(const char *from, const char *to, int fail_if_exists)
{
    if (same_path(from, to)) return ERROR_SHARING_VIOLATION;
    vfs_info si;
    int e = vfs_stat(from, &si);
    if (e) return (u32)e;
    if (si.attr & VFS_ATTR_DIRECTORY) return ERROR_ACCESS_DENIED;
    /* opened like programs open them, so that share modes count: the target may be open elsewhere if that open
     * shares writing (uv copies into temporary files it holds open) */
    wf_obj *so, *to_;
    if ((e = (int)open_obj(from, WF_A_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, VFS_OPEN_EXISTING, 0, &so))) return (u32)e;
    e = (int)open_obj(to, WF_A_READ | WF_A_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, fail_if_exists ? VFS_CREATE_NEW : VFS_CREATE_ALWAYS, si.attr & 0x27, &to_);
    if (!to_) { kobj_unref(&so->x.h); return (u32)e; }
    vfs_file *src = so->f, *dst = to_->f;
    e = 0;
    u64 dst_off = 0;
    u8 *buf = kmalloc(65536);
    if (!buf) e = ERROR_NOT_ENOUGH_MEMORY;
    while (!e) {
        u32 got, put;
        if ((e = vfs_read(src, buf, 65536, &got)) || !got) break;
        u64 at = dst_off;
        if ((e = vfs_write(dst, buf, got, &put)) == 0 && put != got) e = VFS_E_DISK_FULL;
        if (!e) mmsec_after_write(to, at, buf, got);
        dst_off += got;
    }
    kfree(buf);
    kobj_unref(&so->x.h);
    kobj_unref(&to_->x.h);
    if (e) { vfs_delete(to); return (u32)e; }
    vfs_set_times(to, 0, 0, si.mtime);                        /* CopyFile keeps the write time and attributes */
    vfs_set_attr(to, si.attr & 0x27);
    return 0;
}

/* ---- system calls ------------------------------------------------------------------- */
#define ARGS u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6
#define UNUSED6 (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6

/* CreateFile: (path, access, share, disposition, flags|attributes, u64 *handle) */
static u64 sys_open(ARGS)
{
    char *full = kmalloc(VFS_PATH_MAX);
    if (!full) return ERROR_NOT_ENOUGH_MEMORY;
    u32 e = user_path(a1, full);
    wf_obj *o = NULL;
    vfs_info *vi = e ? NULL : kmalloc(sizeof *vi);
    int existed = vi && vfs_stat(full, vi) == 0;
    kfree(vi);
    if (!e && se_file_access) e = se_file_access(full, (u32)a2 | ((u32)a5 & WF_F_DELETE_ON_CLOSE ? WF_A_DELETE : 0), (u32)a4, (u32)a5);
    if (!e) e = open_obj(full, (u32)a2, (u32)a3, (u32)a4, (u32)a5, &o);
    if (o && !existed && se_file_created) se_file_created(full, 0);         /* a new file: its descriptor (lpSecurityAttributes) */
    kfree(full);
    if (o) {
        u64 h = new_handle(o);
        if (!h) return 4;                                    /* ERROR_TOO_MANY_OPEN_FILES (the handle closed the file) */
        if (copy_to_user((void *)a6, &h, 8)) { handle_close(current_process(), h); return ERROR_NOACCESS; }
    }
    return e;
}

/* Read or write at `at` (~0: the file position) between the file and the calling program's memory. */
static u32 lock_op(wf_obj *o, u32 op, u64 a, u64 len)
{
    if (len && a + len - 1 < a) return ERROR_INVALID_PARAMETER;
    u64 z = a + len - 1;
    u32 e = 0;
    flock *n = NULL;
    if (op != WF_LK_UNLOCK && !(n = kmalloc(sizeof *n))) return ERROR_NOT_ENOUGH_MEMORY;
    sg_lock(&list_lk);
    if (op == WF_LK_UNLOCK) {
        /* the exact range; if it is locked both ways, the exclusive lock goes first */
        flock **hit = NULL;
        for (flock **pp = (flock **)&flocks; *pp; pp = &(*pp)->next)
            if ((*pp)->o == o && (*pp)->a == a && (*pp)->z == z && (!hit || ((*pp)->excl && !(*hit)->excl))) hit = pp;
        if (hit) { n = *hit; *hit = n->next; } else e = ERROR_NOT_LOCKED;
        sg_unlock(&list_lk);
        kfree(n);
        return e;
    }
    int excl = op == WF_LK_LOCK_EXCLUSIVE;
    if (len) for (flock *l = flocks; l && !e; l = l->next)
        if (l->z + 1 != l->a && l->a <= z && l->z >= a && (excl || (l->excl && l->o != o)) && same_path(l->o->path, o->path)) e = ERROR_LOCK_VIOLATION;
    if (!e) { *n = (flock){ flocks, o, a, z, excl }; flocks = n; n = NULL; }
    sg_unlock(&list_lk);
    kfree(n);
    return e;
}
static u64 sys_lock(ARGS)
{
    (void)a5; (void)a6;
    wf_obj *o = wf_get(a1, K_FILE);
    if (!o) return ERROR_INVALID_HANDLE;
    u32 e = a2 > WF_LK_UNLOCK ? ERROR_INVALID_PARAMETER : lock_op(o, (u32)a2, a3, a4);
    wf_put(o);
    return e;
}
/* Reading: another's exclusive lock is in the way; writing: any lock of another, a shared one of our own. */
static u32 lock_check(wf_obj *o, u64 a, u32 len, int write)
{
    if (!flocks || !len) return 0;
    u32 e = 0;
    sg_lock(&list_lk);
    for (flock *l = flocks; l && !e; l = l->next)
        if (l->z + 1 != l->a && l->a <= a + len - 1 && l->z >= a && (l->o == o ? write && !l->excl : write || l->excl) && same_path(l->o->path, o->path)) e = ERROR_LOCK_VIOLATION;
    if (e && write) for (flock *l = flocks; l; l = l->next) if (l->o == o && l->excl && l->a <= a && l->z >= a + len - 1) e = 0;   /* its own exclusive lock covers it */
    sg_unlock(&list_lk);
    return e;
}

static u32 file_rw(wf_obj *o, u64 ubuf, u32 len, u64 at_, int write, u32 *done)
{
    u32 e = 0, total = 0;
    if (o->kind == K_DIR) e = ERROR_ACCESS_DENIED;
    else if (write ? !(o->access & (WF_A_WRITE | WF_A_APPEND)) : !(o->access & WF_A_READ)) e = ERROR_ACCESS_DENIED;
    u8 *buf = e || !len ? NULL : kmalloc(len < 65536 ? len : 65536);
    if (!e && len && !buf) e = ERROR_NOT_ENOUGH_MEMORY;
    if (!e) {
        sg_lock(&o->lk);
        if (at_ != ~0ull) e = (u32)vfs_seek(o->f, (long long)at_, VFS_SEEK_SET, NULL);     /* OVERLAPPED offset */
        if (write && (o->access & WF_A_APPEND) && !(o->access & WF_A_WRITE)) e = (u32)vfs_seek(o->f, 0, VFS_SEEK_END, NULL);
        if (!e && flocks) {
            u64 at = 0;
            vfs_seek(o->f, 0, VFS_SEEK_CUR, &at);
            e = lock_check(o, at, len, write);
        }
        if (!e && !write) mmsec_before_read(o->path);              /* mapped views' changes first */
        while (!e && total < len) {
            u32 n = len - total < 65536 ? len - total : 65536, got = 0;
            if (write) {
                u64 at = 0;
                if (copy_from_user(buf, (const u8 *)ubuf + total, n)) { e = ERROR_NOACCESS; break; }
                vfs_seek(o->f, 0, VFS_SEEK_CUR, &at);
                e = (u32)vfs_write(o->f, buf, n, &got);
                if (got) mmsec_after_write(o->path, at, buf, got);      /* pages of mapped views see it */
            } else {
                e = (u32)vfs_read(o->f, buf, n, &got);
                if (!e && got && copy_to_user((u8 *)ubuf + total, buf, got)) { e = ERROR_NOACCESS; break; }
            }
            total += got;
            if (got < n) break;                                  /* end of file (or disk full: e set) */
        }
        sg_unlock(&o->lk);
    }
    kfree(buf);
    *done = total;
    return e;
}

/* ReadFile / WriteFile through src/kio.c: always finished at once. */
static u32 wf_io(kobj_ext *x, kirp *q)
{
    wf_obj *o = (wf_obj *)x;
    u32 done = 0;
    if (q->op > KIO_WRITE) return ST_ILLEGAL_FUNCTION;
    u32 e = file_rw(o, q->buf, q->len, q->off, q->op == KIO_WRITE, &done);
    q->info = done;
    if (e) return kio_from_win32(e);
    return q->op == KIO_READ && !done && q->len ? ST_END_OF_FILE : 0;
}
static u32 wf_cancel(kobj_ext *x, process_t *p, u64 iosb, u32 tid);
static const io_ops wf_ops = { wf_io, wf_cancel, 0 };

/* the older calls: (h, buf, len, u32 *done, offset or ~0) */
static u64 rw(ARGS, int write)
{
    (void)a6;
    wf_obj *o = wf_get(a1, K_FILE);
    if (!o) return ERROR_INVALID_HANDLE;
    u32 total = 0, e = file_rw(o, a2, (u32)a3, a5, write, &total);
    wf_put(o);
    if (a4 && copy_to_user((void *)a4, &total, 4)) return ERROR_NOACCESS;
    return e;
}
static u64 sys_read(ARGS) { return rw(a1, a2, a3, a4, a5, a6, 0); }
static u64 sys_write(ARGS) { return rw(a1, a2, a3, a4, a5, a6, 1); }

static u64 sys_seek(ARGS)
{
    (void)a5; (void)a6;
    wf_obj *o = wf_get(a1, K_FILE);
    if (!o) return ERROR_INVALID_HANDLE;
    u64 pos = 0;
    sg_lock(&o->lk);
    u32 e = a3 > 2 ? ERROR_INVALID_PARAMETER : (u32)vfs_seek(o->f, (long long)a2, (int)a3, &pos);
    sg_unlock(&o->lk);
    wf_put(o);
    if (!e && a4 && copy_to_user((void *)a4, &pos, 8)) return ERROR_NOACCESS;
    return e;
}

static u64 sys_set_eof(ARGS)
{
    UNUSED6;
    wf_obj *o = wf_get(a1, K_FILE);
    if (!o) return ERROR_INVALID_HANDLE;
    u64 pos = 0;
    sg_lock(&o->lk);
    u32 e = o->kind == K_DIR || !(o->access & (WF_A_WRITE | WF_A_APPEND)) ? ERROR_ACCESS_DENIED : (u32)vfs_seek(o->f, 0, VFS_SEEK_CUR, &pos);
    if (!e) e = (u32)vfs_truncate(o->f, pos);
    sg_unlock(&o->lk);
    wf_put(o);
    return e;
}

static u64 sys_flush(ARGS)
{
    UNUSED6;
    wf_obj *o = wf_get(a1, K_FILE);
    if (!o) return ERROR_INVALID_HANDLE;
    u32 e = (o->access & (WF_A_WRITE | WF_A_APPEND)) ? (u32)vfs_flush(o->f) : 0;
    wf_put(o);
    return e;
}

static u64 info_to_user(u64 u, const vfs_info *vi, const char *path)
{
    wf_info *w = kmalloc(sizeof *w);
    if (!w) return ERROR_NOT_ENOUGH_MEMORY;
    info_out(vi, w, path);
    u64 r = copy_to_user((void *)u, w, sizeof *w) ? ERROR_NOACCESS : 0;
    kfree(w);
    return r;
}

static u64 sys_fstat(ARGS)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    wf_obj *o = wf_get(a1, K_FILE);
    if (!o) return ERROR_INVALID_HANDLE;
    vfs_info *vi = kmalloc(sizeof *vi);
    u64 e = vi ? (u64)vfs_fstat(o->f, vi) : ERROR_NOT_ENOUGH_MEMORY;
    if (!e && o->kind == K_DIR) vi->attr |= VFS_ATTR_DIRECTORY;
    if (!e) e = info_to_user(a2, vi, o->path);
    kfree(vi);
    wf_put(o);
    return e;
}

static u64 sys_stat(ARGS)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    char *full = kmalloc(VFS_PATH_MAX);
    vfs_info *vi = kmalloc(sizeof *vi);
    u64 e = full && vi ? user_path(a1, full) : ERROR_NOT_ENOUGH_MEMORY;
    if (!e) e = (u64)vfs_stat(full, vi);
    if (!e && se_file_stat) e = se_file_stat(full);
    if (!e) { if (!vi->name[0]) strcpy(vi->name, full); e = info_to_user(a2, vi, full); }
    kfree(full); kfree(vi);
    return e;
}

static u64 sys_set_attr(ARGS)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    char *full = kmalloc(VFS_PATH_MAX);
    u64 e = full ? user_path(a1, full) : ERROR_NOT_ENOUGH_MEMORY;
    if (!e && se_file_op) e = se_file_op(full, 4);            /* FILE_WRITE_ATTRIBUTES */
    if (!e) e = (u64)vfs_set_attr(full, (u32)a2);
    kfree(full);
    return e;
}

static u64 sys_set_times(ARGS)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    u64 t[3];
    if (copy_from_user(t, (void *)a2, sizeof t)) return ERROR_NOACCESS;
    wf_obj *o = wf_get(a1, K_FILE);
    if (!o) return ERROR_INVALID_HANDLE;
    u64 e = (u64)vfs_set_times(o->path, t[0] == ~0ull ? 0 : t[0], t[1] == ~0ull ? 0 : t[1], t[2] == ~0ull ? 0 : t[2]);
    wf_put(o);
    return e;
}

/* ---- directories: FindFirstFile / FindNextFile ------------------------------------- */
/* Next entry of a find object that matches its pattern (o->lk held). */
static u32 find_next(wf_obj *o, vfs_info *vi)
{
    while (o->dots) {                                         /* "." and ".." first, outside a root */
        const char *nm = o->dots == 2 ? "." : "..";
        o->dots--;
        if (vfs_match(o->pattern, nm)) {
            memset(vi, 0, sizeof *vi);
            strcpy(vi->name, nm);
            vi->attr = VFS_ATTR_DIRECTORY;
            vfs_info di;
            if (!vfs_stat(o->path, &di)) { vi->ctime = di.ctime; vi->mtime = di.mtime; vi->atime = di.atime; }
            return 0;
        }
    }
    for (;;) {
        int e = vfs_readdir(o->d, vi);
        if (e) return (u32)e;
        if (vfs_match(o->pattern, vi->name) || (vi->short_name[0] && vfs_match(o->pattern, vi->short_name))) return 0;
    }
}

static u64 sys_find_first(ARGS)
{
    (void)a4; (void)a5; (void)a6;
    char *full = kmalloc(VFS_PATH_MAX);
    vfs_info *vi = kmalloc(sizeof *vi);
    u64 e = full && vi ? user_path(a1, full) : ERROR_NOT_ENOUGH_MEMORY;
    wf_obj *o = NULL;
    if (!e) {
        /* "C:\dir\*.txt" -> directory "C:\dir", pattern "*.txt" */
        char *slash = strrchr(full, '\\');
        if (!slash || slash < full + 2) e = VFS_E_FILE_NOT_FOUND;
        else if (!slash[1]) e = VFS_E_FILE_NOT_FOUND;              /* "C:\" alone names no file */
        else {
            o = wf_new(K_FIND, full);
            if (!o) e = ERROR_NOT_ENOUGH_MEMORY;
            else {
                strncpy(o->pattern, slash + 1, sizeof o->pattern - 1);
                size_t dl = (size_t)(slash - full);
                if (dl == 2) dl = 3;                              /* keep the root's '\' */
                o->path[dl] = 0;
                o->dots = dl > 3 ? 2 : 0;
                int ve = se_file_list ? (int)se_file_list(o->path) : 0;   /* may the caller list this folder? */
                if (!ve) ve = vfs_opendir(o->path, &o->d);
                if (ve) e = ve == VFS_E_FILE_NOT_FOUND ? VFS_E_PATH_NOT_FOUND : (u64)ve;
                else {
                    e = find_next(o, vi);
                    if (e == VFS_E_NO_MORE_FILES) e = VFS_E_FILE_NOT_FOUND;
                }
            }
        }
    }
    if (!e) e = info_to_user(a2, vi, NULL);
    if (!e) {
        u64 h = new_handle(o);
        o = NULL;
        if (!h) e = 4;
        else if (copy_to_user((void *)a3, &h, 8)) { handle_close(current_process(), h); e = ERROR_NOACCESS; }
    }
    if (o) wf_put(o);
    kfree(full); kfree(vi);
    return e;
}

static u64 sys_find_next(ARGS)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    wf_obj *o = wf_get(a1, K_FIND);
    if (!o) return ERROR_INVALID_HANDLE;
    vfs_info *vi = kmalloc(sizeof *vi);
    u64 e = ERROR_NOT_ENOUGH_MEMORY;
    if (vi) {
        sg_lock(&o->lk);
        e = find_next(o, vi);
        sg_unlock(&o->lk);
        if (!e) e = info_to_user(a2, vi, NULL);
    }
    kfree(vi);
    wf_put(o);
    return e;
}

/* ---- names ---------------------------------------------------------------------------- */
static u64 path_op(u64 upath, int op)
{
    char *full = kmalloc(VFS_PATH_MAX);
    u64 e = full ? user_path(upath, full) : ERROR_NOT_ENOUGH_MEMORY;
    if (!e && se_file_op) e = se_file_op(full, op);
    if (!e) {
        if (op == 2 && image_file_busy(full)) e = ERROR_ACCESS_DENIED;      /* like Windows for a running program */
        else if (op == 2 && is_open_path(full) && !delete_blocked(full)) {       /* opened with FILE_SHARE_DELETE: it goes with the last handle */
            vfs_info vi;
            if ((e = (u64)vfs_stat(full, &vi)) == 0 && (vi.attr & (VFS_ATTR_READONLY | VFS_ATTR_DIRECTORY))) e = ERROR_ACCESS_DENIED;
            if (!e) {
                sg_lock(&list_lk);
                for (wf_obj *q = open_list; q; q = q->next) if (q->kind == K_FILE && same_path(q->path, full)) q->flags |= WF_F_DELETE_ON_CLOSE;
                sg_unlock(&list_lk);
            }
            kfree(full);
            return e;
        } else if (op != 0 && is_open_path(full)) e = ERROR_SHARING_VIOLATION;
        else if (op == 0) e = (u64)vfs_mkdir(full);
        else if (op == 1) {
            e = (u64)vfs_rmdir(full);
            if (e == VFS_E_INVALID_NAME) e = ERROR_DIRECTORY;    /* not a directory */
        } else e = (u64)vfs_delete(full);
        if (!e && op == 0 && se_file_created) se_file_created(full, 1);
        if (!e && op != 0 && se_file_deleted) se_file_deleted(full);
    }
    kfree(full);
    return e;
}
static u64 sys_mkdir(ARGS) { UNUSED6; return path_op(a1, 0); }
static u64 sys_rmdir(ARGS) { UNUSED6; return path_op(a1, 1); }
static u64 sys_delete(ARGS) { UNUSED6; return path_op(a1, 2); }

static u64 sys_rename(ARGS)
{
    (void)a4; (void)a5; (void)a6;
    char *from = kmalloc(VFS_PATH_MAX), *to = kmalloc(VFS_PATH_MAX);
    u64 e = from && to ? user_path(a1, from) : ERROR_NOT_ENOUGH_MEMORY;
    if (!e) e = user_path(a2, to);
    if (!e && se_file_rename) e = se_file_rename(from, to);
    else {
        if (!e && se_file_op) e = se_file_op(from, 3);
        if (!e && se_file_access) e = se_file_access(to, WF_A_WRITE, VFS_OPEN_ALWAYS, 0);
    }
    if (!e && (delete_blocked(from) || (!same_path(from, to) && is_open_path(to)))) e = ERROR_SHARING_VIOLATION;
    if (!e) {
        e = (u64)vfs_rename(from, to, (a3 & MOVEFILE_REPLACE_EXISTING) != 0);
        if (e == VFS_E_NOT_SAME_DEVICE && (a3 & MOVEFILE_COPY_ALLOWED)) {      /* another drive: copy + delete */
            vfs_info vi;
            if (!vfs_stat(from, &vi) && (vi.attr & VFS_ATTR_DIRECTORY)) e = VFS_E_NOT_SAME_DEVICE;
            else if (!(e = copy_file(from, to, !(a3 & MOVEFILE_REPLACE_EXISTING)))) e = (u64)vfs_delete(from);
        }
        if (e == VFS_E_FILE_EXISTS) e = VFS_E_ALREADY_EXISTS;
        if (!e) { open_renamed(from, to); image_file_renamed(from, to); }
        if (!e && se_file_renamed) se_file_renamed(from, to);
    }
    kfree(from); kfree(to);
    return e;
}

/* SetFileInformationByHandle: (h, on) */
static u64 sys_set_delete(ARGS)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    wf_obj *o = wf_get(a1, K_FILE);
    if (!o) return ERROR_INVALID_HANDLE;
    vfs_info vi;
    u32 e = 0;
    if (!(o->access & WF_A_DELETE)) e = ERROR_ACCESS_DENIED;
    else if (a2 && !vfs_fstat(o->f, &vi) && (vi.attr & VFS_ATTR_READONLY)) e = ERROR_ACCESS_DENIED;
    else if (a2 && image_file_busy(o->path)) e = ERROR_ACCESS_DENIED;
    else if (a2 && o->kind == K_DIR) {                            /* only an empty folder */
        vfs_dir *d;
        if (!vfs_opendir(o->path, &d)) { if (!vfs_readdir(d, &vi)) e = VFS_E_DIR_NOT_EMPTY; vfs_closedir(d); }
    }
    if (!e && se_file_op) e = se_file_op(o->path, o->kind == K_DIR ? 1 : 2);
    if (!e) { if (a2) o->flags |= WF_F_DELETE_ON_CLOSE; else o->flags &= ~WF_F_DELETE_ON_CLOSE; }
    wf_put(o);
    return e;
}
/* (h, new path, replace) */
static u64 sys_rename_h(ARGS)
{
    (void)a4; (void)a5; (void)a6;
    wf_obj *o = wf_get(a1, K_FILE);
    if (!o) return ERROR_INVALID_HANDLE;
    char *to = kmalloc(VFS_PATH_MAX), *from = kmalloc(VFS_PATH_MAX);
    u64 e = to && from ? user_path(a2, to) : ERROR_NOT_ENOUGH_MEMORY;
    if (!e) strcpy(from, o->path);
    if (!e && !(o->access & WF_A_DELETE)) e = ERROR_ACCESS_DENIED;
    if (!e && se_file_rename) e = se_file_rename(from, to);
    if (!e && !same_path(from, to) && is_open_path(to)) e = ERROR_ACCESS_DENIED;
    if (!e) e = (u64)vfs_rename(from, to, a3 != 0);
    if (e == VFS_E_FILE_EXISTS) e = VFS_E_ALREADY_EXISTS;
    if (!e) { open_renamed(from, to); image_file_renamed(from, to); if (se_file_renamed) se_file_renamed(from, to); }
    kfree(to); kfree(from);
    wf_put(o);
    return e;
}

static u64 sys_copy(ARGS)
{
    (void)a4; (void)a5; (void)a6;
    char *from = kmalloc(VFS_PATH_MAX), *to = kmalloc(VFS_PATH_MAX);
    u64 e = from && to ? user_path(a1, from) : ERROR_NOT_ENOUGH_MEMORY;
    if (!e) e = user_path(a2, to);
    if (!e && se_file_access) e = se_file_access(from, WF_A_READ, VFS_OPEN_EXISTING, 0);
    if (!e && se_file_access) e = se_file_access(to, WF_A_WRITE, a3 ? VFS_CREATE_NEW : VFS_CREATE_ALWAYS, 0);
    vfs_info *cvi = e ? NULL : kmalloc(sizeof *cvi);
    int existed = cvi && vfs_stat(to, cvi) == 0;
    kfree(cvi);
    if (!e) e = copy_file(from, to, a3 != 0);
    if (!e && !existed && se_file_created) se_file_created(to, 0);
    kfree(from); kfree(to);
    return e;
}

static u64 sys_full_path(ARGS)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    char *full = kmalloc(VFS_PATH_MAX);
    u64 e = full ? user_path(a1, full) : ERROR_NOT_ENOUGH_MEMORY;
    if (!e && copy_to_user((void *)a2, full, strlen(full) + 1)) e = ERROR_NOACCESS;
    kfree(full);
    return e;
}

static u64 sys_get_cwd(ARGS)
{
    UNUSED6;
    const char *c = cwd_of();
    return copy_to_user((void *)a1, c, strlen(c) + 1) ? ERROR_NOACCESS : 0;
}

/* Change the current directory (the calling process's, or the shell's). */
static u32 set_cwd(const char *in)
{
    char *full = kmalloc(VFS_PATH_MAX);
    if (!full) return ERROR_NOT_ENOUGH_MEMORY;
    u32 e = full_path(in, full);
    vfs_info vi;
    if (!e) e = (u32)vfs_stat(full, &vi);
    if (!e && !(vi.attr & VFS_ATTR_DIRECTORY)) e = ERROR_DIRECTORY;
    if (!e && strlen(full) >= 260) e = ERROR_FILENAME_EXCED_RANGE;
    if (!e) {
        process_t *p = current_process();
        char *dst = p ? p->cwd : shell_cwd;
        u64 f = p ? spin_lock_irqsave(&p->lock) : 0;
        strcpy(dst, full);
        if (p) spin_unlock_irqrestore(&p->lock, f);
    }
    kfree(full);
    return e;
}

static u64 sys_set_cwd(ARGS)
{
    UNUSED6;
    char *tmp = kmalloc(VFS_PATH_MAX);
    u64 e = tmp ? user_str(a1, tmp) : ERROR_NOT_ENOUGH_MEMORY;
    if (!e) e = set_cwd(tmp);
    kfree(tmp);
    return e;
}

static u64 sys_drives(ARGS) { UNUSED6; return vfs_drives(); }

static u64 sys_volume(ARGS)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    vfs_volinfo vi;
    int e = vfs_volume_info((char)a1, &vi);
    if (e) return (u64)e;
    wf_volinfo w;
    memset(&w, 0, sizeof w);
    memcpy(w.label, vi.label, sizeof w.label);
    memcpy(w.fs_name, vi.fs_name, sizeof w.fs_name);
    w.serial = vi.serial; w.read_only = vi.read_only; w.cluster_size = vi.cluster_size;
    w.total_bytes = vi.total_bytes; w.free_bytes = vi.free_bytes;
    return copy_to_user((void *)a2, &w, sizeof w) ? ERROR_NOACCESS : 0;
}

static u64 sys_handle_kind(ARGS)
{
    UNUSED6;
    wf_obj *o = wf_get(a1, 0);
    if (!o) return 0;
    u64 k = (u64)o->kind;
    wf_put(o);
    return k;
}

static u64 sys_get_path(ARGS)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    wf_obj *o = wf_get(a1, 0);
    if (!o) return ERROR_INVALID_HANDLE;
    u64 e = copy_to_user((void *)a2, o->path, strlen(o->path) + 1) ? ERROR_NOACCESS : 0;
    wf_put(o);
    return e;
}

/* ---- folder change notices ------------------------------------------------------------- */
typedef struct watch {
    struct watch *next;
    wf_obj *o;                           /* the directory handle (or change handle) */
    char *dir;                           /* its full path */
    u32 filter; int subtree;
    int more;                            /* change handle: changes after it was signalled */
    u8 *buf; u32 len, cap, last;         /* FILE_NOTIFY_INFORMATION records (each NextEntryOffset = its size) */
    int overflow;
    kevent_t ev;                         /* auto-reset: records came */
    process_t *ap; u64 abuf, aovl; u32 alen; kevent_t *aev; int apending;   /* a pending OVERLAPPED read */
} watch_t;
static watch_t *watches;
static spinlock_t watch_lk = SPINLOCK_INIT;

/* Is folder `dir` the watched folder (-> "") or inside it with subtree (-> the rest)? */
static const char *watch_rel(const watch_t *w, const char *dir)
{
    const char *a = w->dir, *b = dir;
    for (;;) {
        const char *pa = a, *pb = b;
        u32 x = utf8_next(&pa), y = utf8_next(&pb);
        if (!x) break;
        if (fs_upcase(x) != fs_upcase(y)) return NULL;
        a = pa; b = pb;
    }
    if (!*b) return "";
    if (!w->subtree) return NULL;
    if (a > w->dir && a[-1] == '\\') return b;                /* the watched folder is a root: "D:\" */
    return *b == '\\' ? b + 1 : NULL;
}

/* Records [0, k) that fit in len bytes; their total size. */
static u32 records_fit(watch_t *w, u32 len, u32 *lastoff)
{
    u32 k = 0;
    *lastoff = 0;
    while (k < w->len) {
        u32 sz = *(u32 *)(w->buf + k);
        if (k + sz > len) break;
        *lastoff = k;
        k += sz;
    }
    return k;
}
static void records_drop(watch_t *w, u32 k)
{
    memmove(w->buf, w->buf + k, w->len - k);
    w->len -= k;
    w->last = 0;
}

/* Finish a pending OVERLAPPED read (watch_lk held): records (or a status) into the caller's memory. */
static void watch_complete(watch_t *w, u32 status)
{
    u32 n = 0, lastoff;
    if (!status && !w->overflow) {
        n = records_fit(w, w->alen, &lastoff);
        if (n) {
            uvm_write(w->ap, w->abuf, w->buf, n);
            u32 zero = 0;
            uvm_write(w->ap, w->abuf + lastoff, &zero, 4);    /* the last one ends the list */
            records_drop(w, n);
        }
    }
    if (!status) w->overflow = 0;
    u64 io[2] = { status, n };                                 /* OVERLAPPED.Internal, InternalHigh */
    uvm_write(w->ap, w->aovl, &io[0], iosb_word(w->ap));
    uvm_write(w->ap, w->aovl + iosb_word(w->ap), &io[1], iosb_word(w->ap));
    if (w->aev) { kevent_set(w->aev); kobj_unref((kobj *)w->aev); }
    if (w->o->x.port) kport_post(w->o->x.port, w->o->x.port_key, w->aovl, status, n);
    kobj_unref(&w->ap->h);
    w->ap = NULL; w->aev = NULL; w->apending = 0;
}

static void notify_hook(const char *dir, const char *name, int action, u32 what)
{
    u64 f = spin_lock_irqsave(&watch_lk);
    for (watch_t *w = watches; w; w = w->next) {
        if (!(w->filter & what)) continue;
        const char *rest = watch_rel(w, dir);
        if (!rest) continue;
        if (w->o->kind == K_CHANGE) {
            u64 g = spin_lock_irqsave(&sched_lock);
            if (w->o->x.h.signaled) w->more = 1;
            else { w->o->x.h.signaled = 1; kobj_signal(&w->o->x.h); }
            spin_unlock_irqrestore(&sched_lock, g);
            continue;
        }
        wchar u[VFS_PATH_MAX];
        int n = utf8_to_utf16z(rest, u, VFS_PATH_MAX - 300);
        if (n < 0) continue;
        if (n) u[n++] = '\\';
        int m = utf8_to_utf16z(name, u + n, VFS_PATH_MAX - n);
        if (m < 0) continue;
        n += m;
        u32 sz = (12 + 2 * (u32)n + 3) & ~3u;
        if (w->len && action == VFS_ACT_MODIFIED) {           /* the same change again: once is enough */
            u8 *l = w->buf + w->last;
            if (*(u32 *)(l + 4) == (u32)action && *(u32 *)(l + 8) == 2 * (u32)n && !memcmp(l + 12, u, 2 * (u32)n)) goto done;
        }
        if (w->len + sz > w->cap) { w->overflow = 1; goto done; }
        u8 *r = w->buf + w->len;
        memset(r, 0, sz);
        *(u32 *)r = sz; *(u32 *)(r + 4) = (u32)action; *(u32 *)(r + 8) = 2 * (u32)n;
        memcpy(r + 12, u, 2 * (u32)n);
        w->last = w->len;
        w->len += sz;
    done:
        if (w->apending) watch_complete(w, 0);
        else kevent_set(&w->ev);
    }
    spin_unlock_irqrestore(&watch_lk, f);
}

static void watch_drop(wf_obj *o)
{
    watch_t *w = o->w;
    u64 f = spin_lock_irqsave(&watch_lk);
    for (watch_t **pp = &watches; *pp; pp = &(*pp)->next) if (*pp == w) { *pp = w->next; break; }
    if (w->apending) watch_complete(w, STATUS_CANCELLED);
    spin_unlock_irqrestore(&watch_lk, f);
    o->w = NULL;
    kfree(w->buf); kfree(w->dir); kfree(w);
}

/* The watch of a directory handle (made the first time), with this filter. */
static watch_t *watch_of(wf_obj *o, u32 filter, int subtree, u32 len)
{
    sg_lock(&o->lk);
    watch_t *w = o->w;
    if (!w && (w = kzalloc(sizeof *w))) {
        w->cap = len < 4096 ? 4096 : len > 65536 ? 65536 : len;
        w->buf = kmalloc(w->cap);
        w->dir = kmalloc(strlen(o->path) + 1);
        if (!w->buf || !w->dir) { kfree(w->buf); kfree(w->dir); kfree(w); w = NULL; }
        else {
            strcpy(w->dir, o->path);
            w->o = o;
            kevent_init(&w->ev, 0, 0);
            u64 f = spin_lock_irqsave(&watch_lk);
            w->filter = filter; w->subtree = subtree;
            w->next = watches; watches = w;
            spin_unlock_irqrestore(&watch_lk, f);
            o->w = w;
        }
    }
    if (w) { u64 f = spin_lock_irqsave(&watch_lk); w->filter = filter; w->subtree = subtree; spin_unlock_irqrestore(&watch_lk, f); }
    sg_unlock(&o->lk);
    return w;
}

/* Take what fits in len into kbuf (watch_lk held): bytes, 0 with *had set after an overflow. */
static u32 watch_take(watch_t *w, u8 *kbuf, u32 len, int *had)
{
    u32 lastoff, n;
    *had = w->len || w->overflow;
    if (w->overflow) { w->overflow = 0; w->len = 0; return 0; }
    n = records_fit(w, len, &lastoff);
    if (!n) return 0;
    memcpy(kbuf, w->buf, n);
    *(u32 *)(kbuf + lastoff) = 0;
    records_drop(w, n);
    return n;
}

/* ReadDirectoryChangesW, synchronous: (dir h, buf, len, u32 *got, filter | subtree << 31, timeout) */
static u64 sys_watch_read(ARGS)
{
    wf_obj *o = wf_get(a1, K_DIR);
    if (!o) return ERROR_INVALID_HANDLE;
    u32 len = (u32)a3, filter = (u32)a5 & 0x17F, e = 0, n = 0;
    watch_t *w = o->kind == K_DIR && filter ? watch_of(o, filter, (int)(a5 >> 31) & 1, len) : NULL;
    u8 *kbuf = w ? kmalloc(len ? len : 1) : NULL;
    if (!w) e = o->kind != K_DIR ? ERROR_DIRECTORY : filter ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER;
    else if (!kbuf) e = ERROR_NOT_ENOUGH_MEMORY;
    while (!e) {
        int had;
        u64 f = spin_lock_irqsave(&watch_lk);
        n = watch_take(w, kbuf, len, &had);
        spin_unlock_irqrestore(&watch_lk, f);
        if (n || had) break;
        int r = kevent_wait(&w->ev, a6 == ~0ull ? KWAIT_INFINITE : a6);
        if (r == 1) e = WAIT_TIMEOUT;
        else if (r < 0) e = ERROR_OPERATION_ABORTED;
    }
    if (!e && n && copy_to_user((void *)a2, kbuf, n)) e = ERROR_NOACCESS;
    if (!e && a4 && copy_to_user((void *)a4, &n, 4)) e = ERROR_NOACCESS;
    kfree(kbuf);
    wf_put(o);
    return e;
}

/* ReadDirectoryChangesW with an OVERLAPPED: (dir h, buf, len, OVERLAPPED *, filter | subtree << 31, event h) */
static u64 sys_watch_async(ARGS)
{
    wf_obj *o = wf_get(a1, K_DIR);
    if (!o) return ERROR_INVALID_HANDLE;
    u32 len = (u32)a3, filter = (u32)a5 & 0x17F, e = 0, n = 0;
    watch_t *w = o->kind == K_DIR && filter ? watch_of(o, filter, (int)(a5 >> 31) & 1, len) : NULL;
    kevent_t *ev = a6 ? (kevent_t *)handle_get(current_process(), a6, OBJ_EVENT) : NULL;
    u8 *kbuf = w ? kmalloc(len ? len : 1) : NULL;
    if (!w) e = o->kind != K_DIR ? ERROR_DIRECTORY : filter ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER;
    else if (!kbuf || (a6 && !ev)) e = kbuf ? ERROR_INVALID_HANDLE : ERROR_NOT_ENOUGH_MEMORY;
    int done = 0;
    if (!e) {
        int had;
        u64 f = spin_lock_irqsave(&watch_lk);
        if (w->apending) e = ERROR_INVALID_PARAMETER;              /* one read at a time */
        else {
            n = watch_take(w, kbuf, len, &had);
            if (n || had) done = 1;
            else {                                                  /* wait for the next change */
                w->ap = current_process(); kobj_ref(&w->ap->h);
                w->abuf = a2; w->alen = len; w->aovl = a4; w->aev = ev; ev = NULL;
                w->apending = 1;
                e = ERROR_IO_PENDING;
            }
        }
        spin_unlock_irqrestore(&watch_lk, f);
    }
    if (done) {
        u64 io[2] = { 0, n };
        if ((n && copy_to_user((void *)a2, kbuf, n)) || copy_to_user((void *)a4, io, 16)) e = ERROR_NOACCESS;
        if (ev) kevent_set(ev);
    }
    if (ev) kobj_unref((kobj *)ev);
    kfree(kbuf);
    wf_put(o);
    return e;
}

/* CancelIo on a directory handle */
static u64 sys_watch_cancel(ARGS)
{
    UNUSED6;
    wf_obj *o = wf_get(a1, 0);
    if (!o) return ERROR_INVALID_HANDLE;
    if (o->w) {
        u64 f = spin_lock_irqsave(&watch_lk);
        if (o->w->apending) watch_complete(o->w, STATUS_CANCELLED);
        spin_unlock_irqrestore(&watch_lk, f);
    }
    wf_put(o);
    return 0;
}

/* CancelIo(Ex) through src/kio.c: only a pending ReadDirectoryChangesW can be cancelled, everything else is done at once. */
static u32 wf_cancel(kobj_ext *x, process_t *p, u64 iosb, u32 tid)
{
    wf_obj *o = (wf_obj *)x;
    u32 n = 0;
    (void)tid;
    if (!o->w) return 0;
    u64 f = spin_lock_irqsave(&watch_lk);
    if (o->w->apending && o->w->ap == p && (!iosb || iosb == o->w->aovl)) { watch_complete(o->w, STATUS_CANCELLED); n = 1; }
    spin_unlock_irqrestore(&watch_lk, f);
    return n;
}

/* FindFirstChangeNotification: (path, subtree, filter, u64 *handle) */
static u64 sys_change_first(ARGS)
{
    (void)a5; (void)a6;
    char *full = kmalloc(VFS_PATH_MAX);
    u64 e = full ? user_path(a1, full) : ERROR_NOT_ENOUGH_MEMORY;
    vfs_info vi;
    u32 filter = (u32)a3 & 0x17F;
    if (!e && !filter) e = ERROR_INVALID_PARAMETER;
    if (!e && (e = (u64)vfs_stat(full, &vi)) == VFS_E_FILE_NOT_FOUND) e = VFS_E_PATH_NOT_FOUND;
    if (!e && !(vi.attr & VFS_ATTR_DIRECTORY)) e = ERROR_DIRECTORY;
    wf_obj *o = e ? NULL : wf_new(K_CHANGE, full);
    if (!e && !o) e = ERROR_NOT_ENOUGH_MEMORY;
    kfree(full);
    if (e) return e;
    o->x.h.signaled = 0;
    if (!watch_of(o, filter, a2 != 0, 0)) { wf_put(o); return ERROR_NOT_ENOUGH_MEMORY; }
    u64 h = new_handle(o);
    if (!h) return 4;
    if (copy_to_user((void *)a4, &h, 8)) { handle_close(current_process(), h); return ERROR_NOACCESS; }
    return 0;
}

/* FindNextChangeNotification: (h) */
static u64 sys_change_next(ARGS)
{
    UNUSED6;
    wf_obj *o = wf_get(a1, K_CHANGE);
    if (!o) return ERROR_INVALID_HANDLE;
    u64 f = spin_lock_irqsave(&watch_lk);
    if (o->w && o->w->more) o->w->more = 0;                       /* changes came meanwhile: stays signalled */
    else o->x.h.signaled = 0;
    spin_unlock_irqrestore(&watch_lk, f);
    wf_put(o);
    return 0;
}

/* For section.c: the full path and WF_A_* access of a file handle. */
u32 winfile_handle_path(u64 h, char *path, u32 size, u32 *access)
{
    wf_obj *o = wf_get(h, K_FILE);
    if (!o) return ERROR_INVALID_HANDLE;
    u32 e = o->kind != K_FILE ? ERROR_ACCESS_DENIED : strlen(o->path) >= size ? ERROR_FILENAME_EXCED_RANGE : 0;
    if (!e) { strcpy(path, o->path); *access = o->access; }
    wf_put(o);
    return e;
}

/* ---- programs from the disks (process.c) ---------------------------------------------- */
/* Find prog (as typed: "hello", "args.exe", "D:\TOOLS\X.EXE", "sub\x"): 0 = found (its full path
 * in full), 2 = not found, 5 = the caller may not execute it. image.c maps it. */
int winfile_find_program(const char *cwd, const char *prog, char *full, u32 fullsize)
{
    if (!vfs_drives()) return 2;                              /* no disks: the RAM disk */
    char name[264], cand[VFS_PATH_MAX];
    size_t n = strlen(prog);
    if (n > 250) return 2;
    strcpy(name, prog);
    const char *last = prog;                                  /* the file's name without its folder */
    for (const char *q = prog; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') last = q + 1;
    const int has_dir = last != prog, exe = n >= 4 && !stricmp_(name + n - 4, ".exe"), dot = strchr(last, '.') != NULL;
    const char *dirs[3] = { cwd, "C:\\PORTALS\\APPS", "C:\\PORTALS\\SYSTEM" };     /* SYSTEM: the shell's own programs (explorer.exe) */
    /* a name with an extension is taken as it is ("setup.tmp"), one without gets ".exe"; what is not found that way is tried the other way */
    for (int k = 0; k < (exe ? 1 : 2); k++) for (int i = 0; i < (has_dir ? 1 : 3); i++) {
        name[n] = 0;
        if (!exe && (k == 0) != dot) strcat(name, ".exe");
        if (vfs_full_path(dirs[i], name, cand, sizeof cand)) continue;
        vfs_info vi;
        if (vfs_stat(cand, &vi) || (vi.attr & VFS_ATTR_DIRECTORY)) continue;
        char *slash = strrchr(cand, '\\');                     /* the name as it is on the disk */
        if (slash && (size_t)(slash + 1 - cand) + strlen(vi.name) < sizeof cand) strcpy(slash + 1, vi.name);
        if (strlen(cand) >= fullsize) continue;
        strcpy(full, cand);
        if (se_file_execute && se_file_execute(cand)) return 5;    /* no FILE_EXECUTE for the caller: access denied */
        return 0;
    }
    return 2;
}

/* CreateProcess's lpCurrentDirectory: it must be a folder. */
u32 winfile_check_dir(const char *in, char *full, u32 size)
{
    vfs_info *vi = kmalloc(sizeof *vi);
    u32 e = vi ? (u32)vfs_full_path(cwd_of(), in, full, size) : ERROR_NOT_ENOUGH_MEMORY;
    if (!e) e = (u32)vfs_stat(full, vi);
    if (!e && !(vi->attr & VFS_ATTR_DIRECTORY)) e = ERROR_DIRECTORY;
    kfree(vi);
    return e;
}

/* The full path of a DLL file to map (process.c): 0, 2 = not found, 3 = no drives, 5 = the caller may not execute it. */
int winfile_image_path(const char *path, char *full, u32 fullsize)
{
    if (!vfs_drives()) return 3;
    vfs_info *vi = kmalloc(sizeof *vi);
    if (!vi) return 8;
    int e = vfs_full_path(cwd_of(), path, full, fullsize);
    if (!e) e = vfs_stat(full, vi);
    if (!e && (vi->attr & VFS_ATTR_DIRECTORY)) e = 2;
    if (!e && se_file_execute && se_file_execute(full)) e = 5;
    kfree(vi);
    return e;
}

/* ---- the shell's commands -------------------------------------------------------------- */
/* Next word of a command line ("quoted words" allowed) into out. */
static const char *word(const char *s, char *out, size_t max)
{
    while (*s == ' ') s++;
    size_t n = 0;
    if (*s == '"') { s++; while (*s && *s != '"') { if (n + 1 < max) out[n++] = *s; s++; } if (*s) s++; }
    else while (*s && *s != ' ') { if (n + 1 < max) out[n++] = *s; s++; }
    out[n] = 0;
    return s;
}

static void say_error(const char *what, u32 e)
{
    const char *m = e == 2 ? "file not found" : e == 3 ? "path not found" : e == 5 ? "access denied" :
                    e == 15 ? "no such drive" : e == 19 ? "the drive is read-only" : e == 32 ? "the file is in use" :
                    e == 80 || e == 183 ? "it already exists" : e == 112 ? "the disk is full" : e == 123 ? "bad name" :
                    e == 145 ? "the folder is not empty" : e == 267 ? "not a folder" : "error";
    kprintf("%s: %s (error %u)\n", what, m, e);
}

static void print_size(u64 b)
{
    if (b >= 10ull << 30) kprintf("%llu GB", b >> 30);
    else if (b >= 10ull << 20) kprintf("%llu MB", b >> 20);
    else kprintf("%llu KB", b >> 10);
}

/* The shell runs on a 16 KB kernel stack: path buffers come from the heap. */
typedef struct { char a[VFS_PATH_MAX], b[VFS_PATH_MAX], c[VFS_PATH_MAX], d[VFS_PATH_MAX]; vfs_info vi; } scratch_t;

static void sh_dir(const char *args)
{
    scratch_t *S = kmalloc(sizeof *S);
    if (!S) return;
    char *arg = S->a, *full = S->b, *pat = S->c, *dir = S->d;
    vfs_info vi;
    word(args, arg, VFS_PATH_MAX);
    u32 e = full_path(arg[0] ? arg : ".", full);
    if (!e && !vfs_stat(full, &vi) && (vi.attr & VFS_ATTR_DIRECTORY))
        fmt_snprintf(pat, VFS_PATH_MAX, "%s%s*", full, full[strlen(full) - 1] == '\\' ? "" : "\\");
    else if (!e) strcpy(pat, full);                             /* a file name or a pattern */
    if (e) { say_error("dir", e); goto out; }
    char *slash = strrchr(pat, '\\');
    size_t dl = (size_t)(slash - pat);
    memcpy(dir, pat, dl); dir[dl] = 0;
    if (dl == 2) strcpy(dir + 2, "\\");
    vfs_dir *d;
    if ((e = vfs_opendir(dir, &d))) { say_error("dir", e == 2 ? 3 : e); goto out; }
    vfs_volinfo vol;
    vfs_volume_info(dir[0], &vol);
    kprintf(" Volume in drive %c is %s (%s)\n Directory of %s\n\n", dir[0], vol.label[0] ? vol.label : "unnamed", vol.fs_name, dir);
    u32 files = 0, dirs = 0;
    u64 bytes = 0;
    while (!vfs_readdir(d, &vi)) {
        if (!vfs_match(slash + 1, vi.name) && !(vi.short_name[0] && vfs_match(slash + 1, vi.short_name))) continue;
        u16 date, time; u8 t;
        filetime_to_dos(vi.mtime, &date, &time, &t);
        kprintf("%04u-%02u-%02u  %02u:%02u  ", 1980 + (date >> 9), (date >> 5) & 15, date & 31, time >> 11, (time >> 5) & 63);
        if (vi.attr & VFS_ATTR_DIRECTORY) { kprintf("<DIR>         %s\n", vi.name); dirs++; }
        else {
            kprintf("%12llu  %s%s\n", vi.size, vi.name, "");
            files++; bytes += vi.size;
        }
    }
    vfs_closedir(d);
    kprintf("%15u file(s) %12llu bytes\n%15u dir(s)  ", files, bytes, dirs);
    print_size(vol.free_bytes);
    kprintf(" free\n");
out:
    kfree(S);
}

static void sh_type(const char *args)
{
    scratch_t *S = kmalloc(sizeof *S);
    if (!S) return;
    char *arg = S->a, *full = S->b;
    word(args, arg, VFS_PATH_MAX);
    u32 e = arg[0] ? full_path(arg, full) : ERROR_INVALID_PARAMETER;
    vfs_file *f;
    if (!e) e = (u32)vfs_open(full, VFS_READ, VFS_OPEN_EXISTING, 0, &f);
    if (e == VFS_E_ACCESS_DENIED && !vfs_stat(full, &S->vi) && (S->vi.attr & VFS_ATTR_DIRECTORY)) e = ERROR_DIRECTORY;
    int usage = !arg[0];
    kfree(S);
    if (usage) { kprintf("usage: type <file>\n"); return; }
    if (e) { say_error("type", e); return; }
    char *buf = kmalloc(4097);
    u32 got;
    int last = '\n';
    while (buf && !vfs_read(f, buf, 4096, &got) && got) {
        for (u32 i = 0; i < got; i++) if (!buf[i]) buf[i] = ' ';
        buf[got] = 0;
        con_puts(buf);
        last = buf[got - 1];
    }
    if (last != '\n') con_puts("\n");
    kfree(buf);
    vfs_close(f);
}

static void sh_copy(const char *args)
{
    scratch_t *S = kmalloc(sizeof *S);
    if (!S) return;
    char *a = S->a, *b = S->b, *from = S->c, *to = S->d;
    word(word(args, a, VFS_PATH_MAX), b, VFS_PATH_MAX);
    if (!a[0] || !b[0]) { kprintf("usage: copy <from> <to>\n"); kfree(S); return; }
    u32 e = full_path(a, from);
    if (!e) e = full_path(b, to);
    if (!e && !vfs_stat(to, &S->vi) && (S->vi.attr & VFS_ATTR_DIRECTORY)) {        /* into a folder */
        size_t l = strlen(to);
        if (l + strlen(base_of(from)) + 2 >= VFS_PATH_MAX) e = ERROR_FILENAME_EXCED_RANGE;
        else fmt_snprintf(to + l, VFS_PATH_MAX - l, "%s%s", to[l - 1] == '\\' ? "" : "\\", base_of(from));
    }
    if (!e) e = copy_file(from, to, 0);
    kfree(S);
    if (e) say_error("copy", e);
    else kprintf("        1 file(s) copied.\n");
}

static void sh_simple(const char *what, const char *args, int op)
{
    scratch_t *S = kmalloc(sizeof *S);
    if (!S) return;
    char *a = S->a, *full = S->b;
    word(args, a, VFS_PATH_MAX);
    if (!a[0]) { kprintf("usage: %s <name>\n", what); kfree(S); return; }
    u32 e = full_path(a, full);
    if (!e && op != 0 && is_open_path(full)) e = ERROR_SHARING_VIOLATION;
    if (!e) e = (u32)(op == 0 ? vfs_mkdir(full) : op == 1 ? vfs_rmdir(full) : vfs_delete(full));
    if (e == VFS_E_INVALID_NAME && op == 1) e = ERROR_DIRECTORY;
    kfree(S);
    if (e) say_error(what, e);
}

static void sh_drives(void)
{
    u32 m = vfs_drives();
    if (!m) { kprintf("No drives (no disk driver found the boot disk; programs come from the RAM disk).\n"); return; }
    for (int i = 0; i < 26; i++) {
        if (!(m & (1u << i))) continue;
        vfs_volinfo vi;
        vfs_volume_info((char)('A' + i), &vi);
        volume_t *v = fs_volume((char)('A' + i));
        kprintf("  %c:  %-6s %-12s ", 'A' + i, vi.fs_name, vi.label[0] ? vi.label : "(no label)");
        print_size(vi.total_bytes); kprintf(", "); print_size(vi.free_bytes);
        kprintf(" free%s  on %s\n", vi.read_only ? ", read-only" : "", v && v->bd ? v->bd->name : "?");
    }
}

/* ntfs_write [off|safe|full]: show or set how much NTFS writing is allowed */
static void sh_ntfs_write(const char *args)
{
    char a[16];
    word(args, a, sizeof a);
    static const char *names[] = { "off", "safe", "full" };
    if (a[0]) {
        int m = -1;
        for (int i = 0; i < 3; i++) if (!strcmp(a, names[i])) m = i;
        if (m < 0) { kprintf("usage: ntfs_write [off|safe|full]\n"); return; }
        ntfs_write_mode = m;
    }
    kprintf("ntfs_write = %s\n", names[ntfs_write_mode]);
    for (int i = 0; i < 26; i++) {
        const char *note = (vfs_drives() >> i & 1) ? vfs_volume_note((char)('A' + i)) : NULL;
        if (note) kprintf("  %c: NTFS, %s\n", 'A' + i, note);
    }
}

static void sh_cd(const char *args)
{
    char *a = kmalloc(VFS_PATH_MAX);
    if (!a) return;
    word(args, a, VFS_PATH_MAX);
    u32 e = a[0] ? set_cwd(a) : 0;
    if (!a[0]) kprintf("%s\n", shell_cwd);
    kfree(a);
    if (e) say_error("cd", e);
}

int winfile_shell(const char *cmd, const char *args)
{
    if (!strcmp(cmd, "drives")) { sh_drives(); return 1; }
    if (!strcmp(cmd, "ntfs_write")) { sh_ntfs_write(args); return 1; }
    if (!vfs_drives()) return 0;                                /* no disks: "dir" lists the RAM disk */
    if (cmd[0] && cmd[1] == ':' && !cmd[2]) {                   /* "D:" */
        char d[4] = { cmd[0], ':', '\\', 0 };
        u32 e = set_cwd(d);
        if (e) say_error(cmd, e);
        return 1;
    }
    if (!strcmp(cmd, "dir") || !strcmp(cmd, "ls")) sh_dir(args);
    else if (!strcmp(cmd, "cd") || !strcmp(cmd, "chdir")) sh_cd(args);
    else if (!strcmp(cmd, "type") || !strcmp(cmd, "cat")) sh_type(args);
    else if (!strcmp(cmd, "copy") || !strcmp(cmd, "cp")) sh_copy(args);
    else if (!strcmp(cmd, "del") || !strcmp(cmd, "erase") || !strcmp(cmd, "rm")) sh_simple("del", args, 2);
    else if (!strcmp(cmd, "mkdir") || !strcmp(cmd, "md")) sh_simple("mkdir", args, 0);
    else if (!strcmp(cmd, "rmdir") || !strcmp(cmd, "rd")) sh_simple("rmdir", args, 1);
    else if (!strcmp(cmd, "sync")) { int e = vfs_sync(); if (e) say_error("sync", (u32)e); }
    else return 0;
    return 1;
}

/* ---- registration -------------------------------------------------------------------------- */
static int files_init(void)
{
    static const struct { u32 nr; ksyscall_fn fn; } tab[] = {
        { WF_OPEN, sys_open }, { WF_READ, sys_read }, { WF_WRITE, sys_write }, { WF_SEEK, sys_seek },
        { WF_SET_EOF, sys_set_eof }, { WF_FLUSH, sys_flush }, { WF_FSTAT, sys_fstat }, { WF_STAT, sys_stat },
        { WF_SET_ATTR, sys_set_attr }, { WF_SET_TIMES, sys_set_times }, { WF_FIND_FIRST, sys_find_first },
        { WF_FIND_NEXT, sys_find_next }, { WF_MKDIR, sys_mkdir }, { WF_RMDIR, sys_rmdir }, { WF_DELETE, sys_delete },
        { WF_RENAME, sys_rename }, { WF_COPY, sys_copy }, { WF_FULL_PATH, sys_full_path }, { WF_GET_CWD, sys_get_cwd },
        { WF_SET_CWD, sys_set_cwd }, { WF_DRIVES, sys_drives }, { WF_VOLUME, sys_volume },
        { WF_HANDLE_KIND, sys_handle_kind }, { WF_GET_PATH, sys_get_path },
        { WF_WATCH_READ, sys_watch_read }, { WF_WATCH_ASYNC, sys_watch_async }, { WF_WATCH_CANCEL, sys_watch_cancel },
        { WF_CHANGE_FIRST, sys_change_first }, { WF_SET_DELETE, sys_set_delete }, { WF_LOCK, sys_lock }, { WF_RENAME_H, sys_rename_h }, { WF_CHANGE_NEXT, sys_change_next },
    };
    int bad = 0;
    for (unsigned i = 0; i < sizeof tab / sizeof tab[0]; i++) if (ksyscall_register(tab[i].nr, tab[i].fn)) bad++;
    if (bad) klog("files", "%d system call numbers were taken\n", bad);
    vfs_set_notify(notify_hook);
    return bad ? -1 : 0;
}
static driver_t files_driver = { "win32-files", files_init, NULL };
KAPI_DRIVER(files_driver);
