/*
 * vfs.c - drive letters, Windows paths and file handles on top of the
 * file system drivers (fat.c, ntfs.c). See vfs.h for the API.
 */
#include "fs.h"
#include "ntfs_journal.h"

typedef struct {
    const fs_type *fs;
    void *vol;
    blkdev *dev;
} mount_t;

struct vfs_file {
    vfs_file *next;
    mount_t *m;
    fs_node node;
    u64 pos;
    int access;
    char *dir;                               /* full path of its folder, for change notices (NULL: none) */
    char name[VFS_NAME_MAX];
};

struct vfs_dir { mount_t *m; fs_node dir; u64 pos; };


/* Every public function takes the VFS lock (recursive, sleeping: file
 * system work may wait for the disk) and calls its _nl ("no lock") body,
 * so several threads and CPUs can use files at once. */
static sg_lock_t vfs_lk;
static u32 vfs_drives_nl(void);
static int vfs_volume_info_nl(char letter, vfs_volinfo *out);
static int vfs_read_nl(vfs_file *f, void *buf, u32 len, u32 *done);
static int vfs_write_nl(vfs_file *f, const void *buf, u32 len, u32 *done);
static int vfs_close_nl(vfs_file *f);
static int vfs_readdir_nl(vfs_dir *d, vfs_info *out);
static void vfs_closedir_nl(vfs_dir *d);
static int vfs_sync_nl(void);
static vfs_file *open_files;
static const fs_type *fs_types[] = { &fat_fs, &exfat_fs, &ntfs_fs };

/* ---- paths ------------------------------------------------------------------ */
/* Parse "C:\a\b" into a drive index and normalised components ("a\0b\0"). */
typedef struct { int drive; mount_t *m; int n; char *comp[64]; char buf[VFS_PATH_MAX]; } path_t;

static mount_t *drive_mount(int drive);

/* Split a path inside a volume ("a\b\..\c") into components. */
static int split(const char *path, path_t *p)
{
    p->n = 0;
    if (strlen(path) >= VFS_PATH_MAX) return VFS_E_FILENAME_TOO_LONG;
    strcpy(p->buf, path);
    char *s = p->buf;
    while (*s) {
        while (*s == '\\' || *s == '/') s++;
        if (!*s) break;
        char *c = s;
        while (*s && *s != '\\' && *s != '/') s++;
        if (*s) *s++ = 0;
        if (!strcmp(c, ".")) continue;
        if (!strcmp(c, "..")) { if (p->n) p->n--; continue; }
        size_t l = strlen(c);                                   /* Windows drops trailing dots and spaces */
        while (l && (c[l - 1] == '.' || c[l - 1] == ' ')) c[--l] = 0;
        if (!l) return VFS_E_INVALID_NAME;
        if (l >= VFS_NAME_MAX) return VFS_E_FILENAME_TOO_LONG;
        if (p->n == 64) return VFS_E_FILENAME_TOO_LONG;
        p->comp[p->n++] = c;
    }
    return 0;
}

static int parse(const char *path, path_t *p)
{
    if (!strncmp(path, "\\\\?\\", 4)) path += 4;               /* \\?\C:\... */
    char d = path[0];
    if (d >= 'a' && d <= 'z') d -= 32;
    if (d < 'A' || d > 'Z' || path[1] != ':') return VFS_E_PATH_NOT_FOUND;
    p->drive = d - 'A';
    p->m = drive_mount(p->drive);
    return split(path + 2, p);
}

static int lookup(mount_t *m, const fs_node *dir, const char *name, fs_node *out, vfs_info *info)
{
    vfs_info tmp;
    if (!info) info = &tmp;
    u64 pos = 0;
    int e;
    while (!(e = m->fs->readdir(m->vol, dir, &pos, info, out)))
        if (fs_name_eq(info->name, name) || (info->short_name[0] && fs_name_eq(info->short_name, name))) return 0;
    return e == VFS_E_NO_MORE_FILES ? VFS_E_FILE_NOT_FOUND : e;
}

/* Walk to the parent of the last component (or the root for "C:\"). */
static int walk(path_t *p, mount_t **mp, fs_node *parent, int depth)
{
    mount_t *m = p->m;
    if (!m) return VFS_E_PATH_NOT_FOUND;
    *mp = m;
    m->fs->root(m->vol, parent);
    for (int i = 0; i < depth; i++) {
        fs_node next;
        int e = lookup(m, parent, p->comp[i], &next, NULL);
        if (e) return e == VFS_E_FILE_NOT_FOUND ? VFS_E_PATH_NOT_FOUND : e;
        if (!(next.attr & VFS_ATTR_DIRECTORY)) return VFS_E_PATH_NOT_FOUND;
        *parent = next;
    }
    return 0;
}

/* Resolve a whole path to its node (the root if there are no components). */
static int resolve(const char *path, path_t *p, mount_t **m, fs_node *parent, fs_node *node, vfs_info *info)
{
    int e = path ? parse(path, p) : 0;                     /* path NULL: p is parsed already */
    if (e) return e;
    if (!p->n) {
        if ((e = walk(p, m, node, 0))) return e;
        *parent = *node;
        if (info) { memset(info, 0, sizeof *info); info->attr = VFS_ATTR_DIRECTORY; }
        return 0;
    }
    if ((e = walk(p, m, parent, p->n - 1))) return e;
    return lookup(*m, parent, p->comp[p->n - 1], node, info);
}

static int same_node(const fs_node *a, const fs_node *b)
{
    return a->id[1] == b->id[1] && a->id[2] == b->id[2] && a->id[3] == b->id[3];
}

static int is_open(mount_t *m, const fs_node *n)
{
    for (vfs_file *f = open_files; f; f = f->next) if (f->m == m && same_node(&f->node, n)) return 1;
    return 0;
}

/* After a change through one handle, the others see it too. */
static void share_node(vfs_file *src, const fs_node *old)
{
    for (vfs_file *f = open_files; f; f = f->next)
        if (f != src && f->m == src->m && same_node(&f->node, old)) f->node = src->node;
}

static int writable(mount_t *m) { return m->fs->write != NULL && (!m->fs->can_write || m->fs->can_write(m->vol)); }

/* Changes of names, times and attributes are not forced to the disk one by one (Windows does not do that either; programs
 * that unpack thousands of small files would wait for the disk most of the time): the cache keeps the order that makes
 * each state on the disk a sound one, and the flusher writes everything within two seconds. */

/* ---- when folders changed ----------------------------------------------------------------
 * FAT and exFAT do not note a change of a folder's contents in its time (Windows does not either), and FAT's times have two
 * seconds. Programs look at the time to see whether a listing they keep is still good (Python's import system and pip do),
 * so the last changes are remembered here, exact, as long as the machine runs. */
#define DIR_TIMES 512
static struct { mount_t *m; u64 id[3], t; } dir_times[DIR_TIMES];
static u32 dir_times_next;
static void dir_changed(mount_t *m, const fs_node *d)
{
    int at = -1;
    for (int i = 0; i < DIR_TIMES; i++) if (dir_times[i].m == m && dir_times[i].id[0] == d->id[1] && dir_times[i].id[1] == d->id[2] && dir_times[i].id[2] == d->id[3]) { at = i; break; }
    if (at < 0) { at = (int)(dir_times_next++ % DIR_TIMES); dir_times[at].t = 0; }
    dir_times[at].m = m; dir_times[at].id[0] = d->id[1]; dir_times[at].id[1] = d->id[2]; dir_times[at].id[2] = d->id[3];
    u64 now = sg_now_filetime();
    dir_times[at].t = now > dir_times[at].t ? now : dir_times[at].t + 1;
}
static void dir_forget(mount_t *m, const fs_node *d)         /* it is gone: its place on the disk may become something else */
{
    for (int i = 0; i < DIR_TIMES; i++) if (dir_times[i].m == m && dir_times[i].id[0] == d->id[1] && dir_times[i].id[1] == d->id[2] && dir_times[i].id[2] == d->id[3]) dir_times[i].m = NULL;
}
static void dir_time(mount_t *m, const fs_node *d, vfs_info *info)
{
    if (!info || !(info->attr & VFS_ATTR_DIRECTORY)) return;
    for (int i = 0; i < DIR_TIMES; i++)
        if (dir_times[i].m == m && dir_times[i].id[0] == d->id[1] && dir_times[i].id[1] == d->id[2] && dir_times[i].id[2] == d->id[3]) { if (dir_times[i].t > info->mtime) info->mtime = dir_times[i].t; return; }
}

/* ---- change notices ------------------------------------------------------------- */
static vfs_notify_fn notify_fn;
void vfs_set_notify(vfs_notify_fn fn) { notify_fn = fn; }

static int drive_of_mount(mount_t *m)
{
    for (int l = 0; l < 26; l++) if (drive_mount(l) == m) return l;
    return -1;
}

/* "X:\c0\c1" for the first n components of a path (malloc'd; NULL if unknown). */
static char *dir_path(const path_t *p, mount_t *m, int n)
{
    int d = p->drive >= 0 ? p->drive : drive_of_mount(m);
    if (d < 0) return NULL;
    size_t len = 4;
    for (int i = 0; i < n; i++) len += strlen(p->comp[i]) + 1;
    char *s = sg_malloc(len);
    if (!s) return NULL;
    s[0] = (char)('A' + d); s[1] = ':'; s[2] = '\\'; s[3] = 0;
    size_t o = 3;
    for (int i = 0; i < n; i++) {
        if (i) s[o++] = '\\';
        size_t l = strlen(p->comp[i]);
        memcpy(s + o, p->comp[i], l); o += l;
    }
    s[o] = 0;
    return s;
}

/* Report a change to the last component of a path. */
static void notify_path(const path_t *p, mount_t *m, int action, u32 what)
{
    if (!notify_fn || !p->n) return;
    char *d = dir_path(p, m, p->n - 1);
    if (d) { notify_fn(d, p->comp[p->n - 1], action, what); sg_free(d); }
}
static void notify_file(vfs_file *f, int action, u32 what)
{
    if (notify_fn && f->dir && f->name[0]) notify_fn(f->dir, f->name, action, what);
}

/* ---- files -------------------------------------------------------------------- */
static int open_path(const char *path, path_t *pp, int access, int disp, u32 attr, vfs_file **out)
{
    mount_t *m; fs_node parent, node;
    *out = NULL;
    if (disp < VFS_CREATE_NEW || disp > VFS_TRUNCATE_EXISTING) return VFS_E_INVALID_PARAMETER;
    int e = resolve(path, pp, &m, &parent, &node, NULL), existed = !e;
    if (e && e != VFS_E_FILE_NOT_FOUND) return e;
    if ((access & VFS_WRITE) && !writable(m)) return VFS_E_WRITE_PROTECT;
    if (existed) {
        if (disp == VFS_CREATE_NEW) return VFS_E_FILE_EXISTS;
        if ((node.attr & VFS_ATTR_DIRECTORY) && (access & VFS_WRITE)) return VFS_E_ACCESS_DENIED;
        if ((node.attr & VFS_ATTR_READONLY) && (access & VFS_WRITE)) return VFS_E_ACCESS_DENIED;
        if (disp == VFS_CREATE_ALWAYS || disp == VFS_TRUNCATE_EXISTING) {
            if (!(access & VFS_WRITE) || !writable(m)) return VFS_E_ACCESS_DENIED;
            if ((e = m->fs->truncate(m->vol, &node, 0))) return e;
            notify_path(pp, m, VFS_ACT_MODIFIED, VFS_CH_SIZE | VFS_CH_LAST_WRITE);
        }
    } else {
        if (!pp->n) return VFS_E_ACCESS_DENIED;
        if (disp == VFS_OPEN_EXISTING || disp == VFS_TRUNCATE_EXISTING) return VFS_E_FILE_NOT_FOUND;
        if (!writable(m)) return VFS_E_WRITE_PROTECT;
        if ((e = m->fs->create(m->vol, &parent, pp->comp[pp->n - 1], (attr & 0x27) | VFS_ATTR_ARCHIVE, &node))) return e;
        dir_changed(m, &parent);
        notify_path(pp, m, VFS_ACT_ADDED, VFS_CH_FILE_NAME);
    }
    vfs_file *f = sg_malloc(sizeof *f);
    if (!f) return VFS_E_NO_MEMORY;
    f->m = m; f->node = node; f->access = access;
    f->dir = notify_fn && pp->n ? dir_path(pp, m, pp->n - 1) : NULL;
    strcpy(f->name, pp->n ? pp->comp[pp->n - 1] : "");
    f->next = open_files; open_files = f;
    for (vfs_file *g = f->next; g; g = g->next)                  /* truncation: tell the other handles */
        if (g->m == m && same_node(&g->node, &node)) g->node = node;
    *out = f;
    return existed && (disp == VFS_OPEN_ALWAYS || disp == VFS_CREATE_ALWAYS) ? VFS_E_ALREADY_EXISTS : 0;
}

static int vfs_open_nl(const char *path, int access, int disp, u32 attr, vfs_file **out)
{
    path_t p;
    return open_path(path, &p, access, disp, attr, out);
}

static int vfs_read_nl(vfs_file *f, void *buf, u32 len, u32 *done)
{
    *done = 0;
    if (!f) return VFS_E_INVALID_HANDLE;
    if (!(f->access & VFS_READ) || (f->node.attr & VFS_ATTR_DIRECTORY)) return VFS_E_ACCESS_DENIED;
    int e = f->m->fs->read(f->m->vol, &f->node, f->pos, buf, len, done);
    f->pos += *done;
    return e;
}

static int vfs_write_nl(vfs_file *f, const void *buf, u32 len, u32 *done)
{
    *done = 0;
    if (!f) return VFS_E_INVALID_HANDLE;
    if (!(f->access & VFS_WRITE)) return VFS_E_ACCESS_DENIED;
    if (!len) return 0;
    fs_node old = f->node;
    int e = f->m->fs->write(f->m->vol, &f->node, f->pos, buf, len, done);
    f->pos += *done;
    share_node(f, &old);
    if (*done) notify_file(f, VFS_ACT_MODIFIED, VFS_CH_LAST_WRITE | (f->node.size != old.size ? VFS_CH_SIZE : 0));
    return e;
}

static int vfs_seek_nl(vfs_file *f, long long off, int whence, u64 *newpos)
{
    if (!f) return VFS_E_INVALID_HANDLE;
    long long base = whence == VFS_SEEK_SET ? 0 : whence == VFS_SEEK_CUR ? (long long)f->pos :
                     whence == VFS_SEEK_END ? (long long)f->node.size : -1;
    if (base < 0) return VFS_E_INVALID_PARAMETER;
    if (base + off < 0) return VFS_E_NEGATIVE_SEEK;
    f->pos = (u64)(base + off);
    if (newpos) *newpos = f->pos;
    return 0;
}

static int vfs_truncate_nl(vfs_file *f, u64 size)
{
    if (!f) return VFS_E_INVALID_HANDLE;
    if (!(f->access & VFS_WRITE)) return VFS_E_ACCESS_DENIED;
    fs_node old = f->node;
    int e = f->m->fs->truncate(f->m->vol, &f->node, size);
    share_node(f, &old);
    if (!e) notify_file(f, VFS_ACT_MODIFIED, VFS_CH_SIZE | VFS_CH_LAST_WRITE);
    return e;
}

static int vfs_flush_nl(vfs_file *f) { return f ? f->m->fs->sync(f->m->vol) : VFS_E_INVALID_HANDLE; }

static void node_info(const fs_node *n, const char *name, vfs_info *o)
{
    memset(o, 0, sizeof *o);
    strcpy(o->name, name);
    o->attr = n->attr; o->size = n->size;
    o->ctime = n->ctime; o->atime = n->atime; o->mtime = n->mtime;
}

static int vfs_fstat_nl(vfs_file *f, vfs_info *out)
{
    if (!f) return VFS_E_INVALID_HANDLE;
    node_info(&f->node, f->name, out);
    dir_time(f->m, &f->node, out);
    return 0;
}

static int vfs_close_nl(vfs_file *f)
{
    if (!f) return VFS_E_INVALID_HANDLE;
    for (vfs_file **pp = &open_files; *pp; pp = &(*pp)->next)
        if (*pp == f) { *pp = f->next; break; }
    sg_free(f->dir);
    sg_free(f);                     /* written back by the cache (flusher thread, FlushFileBuffers, shutdown) */
    return 0;
}

/* ---- names --------------------------------------------------------------------- */
static int vfs_stat_nl(const char *path, vfs_info *out)
{
    path_t p; mount_t *m; fs_node parent, node;
    int e = resolve(path, &p, &m, &parent, &node, out);
    if (!e) dir_time(m, &node, out);
    return e;
}

static int change(const char *path, u32 attr, int set_attr, u64 c, u64 a, u64 mt)
{
    path_t p; mount_t *m; fs_node parent, node;
    int e = resolve(path, &p, &m, &parent, &node, NULL);
    if (e) return e;
    if (!writable(m)) return VFS_E_WRITE_PROTECT;
    if (!p.n) return VFS_E_ACCESS_DENIED;
    if (set_attr) node.attr = (node.attr & VFS_ATTR_DIRECTORY) | (attr & 0x27);
    if (c) node.ctime = c;
    if (a) node.atime = a;
    if (mt) node.mtime = mt;
    if ((e = m->fs->update(m->vol, &node))) return e;
    for (vfs_file *f = open_files; f; f = f->next)
        if (f->m == m && same_node(&f->node, &node)) { f->node.attr = node.attr; f->node.ctime = node.ctime; f->node.atime = node.atime; f->node.mtime = node.mtime; }
    notify_path(&p, m, VFS_ACT_MODIFIED, set_attr ? VFS_CH_ATTRIBUTES : (c ? VFS_CH_CREATION : 0) | (a ? VFS_CH_LAST_ACCESS : 0) | (mt ? VFS_CH_LAST_WRITE : 0));
    return 0;
}

static int vfs_set_attr_nl(const char *path, u32 attr) { return change(path, attr, 1, 0, 0, 0); }
static int vfs_set_times_nl(const char *path, u64 c, u64 a, u64 m) { return change(path, 0, 0, c, a, m); }

static int vfs_mkdir_nl(const char *path)
{
    path_t p; mount_t *m; fs_node parent, node;
    int e = resolve(path, &p, &m, &parent, &node, NULL);
    if (!e) return VFS_E_ALREADY_EXISTS;
    if (e != VFS_E_FILE_NOT_FOUND) return e;
    if (!writable(m)) return VFS_E_WRITE_PROTECT;
    if ((e = m->fs->create(m->vol, &parent, p.comp[p.n - 1], VFS_ATTR_DIRECTORY, &node))) return e;
    dir_changed(m, &parent);
    notify_path(&p, m, VFS_ACT_ADDED, VFS_CH_DIR_NAME);
    return 0;
}

static int remove_node(const char *path, int dir)
{
    path_t p; mount_t *m; fs_node parent, node;
    int e = resolve(path, &p, &m, &parent, &node, NULL);
    if (e) return e;
    if (!writable(m)) return VFS_E_WRITE_PROTECT;
    if (!p.n) return VFS_E_ACCESS_DENIED;
    if (!!(node.attr & VFS_ATTR_DIRECTORY) != dir) return dir ? VFS_E_INVALID_NAME : VFS_E_ACCESS_DENIED;
    if (node.attr & VFS_ATTR_READONLY) return VFS_E_ACCESS_DENIED;
    if (is_open(m, &node)) return VFS_E_SHARING_VIOLATION;
    if (dir) {
        u64 pos = 0; vfs_info info; fs_node child;
        if ((e = m->fs->readdir(m->vol, &node, &pos, &info, &child)) != VFS_E_NO_MORE_FILES)
            return e ? e : VFS_E_DIR_NOT_EMPTY;
    }
    if ((e = m->fs->remove(m->vol, &node))) return e;
    if (dir) dir_forget(m, &node);
    dir_changed(m, &parent);
    notify_path(&p, m, VFS_ACT_REMOVED, dir ? VFS_CH_DIR_NAME : VFS_CH_FILE_NAME);
    return 0;
}

static int vfs_delete_nl(const char *path) { return remove_node(path, 0); }
static int vfs_rmdir_nl(const char *path) { return remove_node(path, 1); }

static int vfs_rename_nl(const char *from, const char *to, int replace)
{
    path_t ps, pd; mount_t *m, *md; fs_node sparent, snode, dparent, dnode;
    int e = resolve(from, &ps, &m, &sparent, &snode, NULL);
    if (e) return e;
    if ((e = parse(to, &pd))) return e;
    if (pd.drive != ps.drive) return VFS_E_NOT_SAME_DEVICE;
    if (!writable(m)) return VFS_E_WRITE_PROTECT;
    if (!ps.n || !pd.n) return VFS_E_ACCESS_DENIED;
    /* A directory cannot move into itself. */
    if (pd.n > ps.n) {
        int inside = 1;
        for (int i = 0; i < ps.n; i++) if (!fs_name_eq(ps.comp[i], pd.comp[i])) inside = 0;
        if (inside) return VFS_E_INVALID_PARAMETER;
    }
    if ((e = walk(&pd, &md, &dparent, pd.n - 1))) return e;
    e = lookup(m, &dparent, pd.comp[pd.n - 1], &dnode, NULL);
    if (!e && !same_node(&dnode, &snode)) {                     /* the target exists */
        if (!replace || (dnode.attr & VFS_ATTR_DIRECTORY)) return replace ? VFS_E_ACCESS_DENIED : VFS_E_ALREADY_EXISTS;
        if (dnode.attr & VFS_ATTR_READONLY) return VFS_E_ACCESS_DENIED;
        if (is_open(m, &dnode)) return VFS_E_SHARING_VIOLATION;
        if ((e = m->fs->remove(m->vol, &dnode))) return e;
        notify_path(&pd, m, VFS_ACT_REMOVED, VFS_CH_FILE_NAME);
        /* removing may have changed where the parent's entries are: look again */
        if ((e = walk(&pd, &md, &dparent, pd.n - 1))) return e;
    } else if (e && e != VFS_E_FILE_NOT_FOUND) return e;
    fs_node old = snode;
    if ((e = m->fs->rename(m->vol, &snode, &dparent, pd.comp[pd.n - 1]))) return e;
    if (snode.attr & VFS_ATTR_DIRECTORY) dir_forget(m, &old);
    dir_changed(m, &sparent);
    if (!same_node(&sparent, &dparent)) dir_changed(m, &dparent);
    for (vfs_file *f = open_files; f; f = f->next)
        if (f->m == m && same_node(&f->node, &old)) {
            f->node = snode; strcpy(f->name, pd.comp[pd.n - 1]);
            if (f->dir) { sg_free(f->dir); f->dir = dir_path(&pd, m, pd.n - 1); }
        }
    if (notify_fn) {
        u32 what = (snode.attr & VFS_ATTR_DIRECTORY) ? VFS_CH_DIR_NAME : VFS_CH_FILE_NAME;
        char *sd = dir_path(&ps, m, ps.n - 1), *dd = dir_path(&pd, m, pd.n - 1);
        int same = sd && dd && fs_name_eq(sd, dd);
        if (sd) notify_fn(sd, ps.comp[ps.n - 1], same ? VFS_ACT_OLD_NAME : VFS_ACT_REMOVED, what);
        if (dd) notify_fn(dd, pd.comp[pd.n - 1], same ? VFS_ACT_NEW_NAME : VFS_ACT_ADDED, what);
        sg_free(sd); sg_free(dd);
    }
    /* FAT and exFAT: the old name is gone from the disk already, so the new one goes there now. NTFS does both at once. */
    return m->fs == &ntfs_fs ? 0 : m->fs->sync(m->vol);
}

/* ---- directories ---------------------------------------------------------------- */
static int opendir_path(const char *path, path_t *p, vfs_dir **out)
{
    mount_t *m; fs_node parent, node;
    int e = resolve(path, p, &m, &parent, &node, NULL);
    if (e) return e == VFS_E_FILE_NOT_FOUND ? VFS_E_PATH_NOT_FOUND : e;
    if (!(node.attr & VFS_ATTR_DIRECTORY)) return VFS_E_PATH_NOT_FOUND;
    vfs_dir *d = sg_malloc(sizeof *d);
    if (!d) return VFS_E_NO_MEMORY;
    d->m = m; d->dir = node; d->pos = 0;
    *out = d;
    return 0;
}

static int vfs_opendir_nl(const char *path, vfs_dir **out)
{
    path_t p;
    return opendir_path(path, &p, out);
}

static int vfs_readdir_nl(vfs_dir *d, vfs_info *out)
{
    fs_node n;
    int e = d->m->fs->readdir(d->m->vol, &d->dir, &d->pos, out, &n);
    if (!e) dir_time(d->m, &n, out);
    return e;
}

static void vfs_closedir_nl(vfs_dir *d) { sg_free(d); }

/* ---- helpers ------------------------------------------------------------------- */
int vfs_match(const char *pat, const char *name)
{
    if (!strcmp(pat, "*") || !strcmp(pat, "*.*")) return 1;
    const char *star = NULL, *resume = NULL;
    while (*name) {
        const char *pn = pat, *nn = name;
        u32 pc = utf8_next(&pn), nc = utf8_next(&nn);
        if (pc == '*') { star = pat = pn; resume = name; continue; }
        if (pc && (pc == '?' || fs_upcase(pc) == fs_upcase(nc))) { pat = pn; name = nn; continue; }
        if (!star) return 0;
        pat = star;                                   /* let the last '*' eat one more character */
        utf8_next(&resume);
        name = resume;
    }
    while (*pat == '*') pat++;
    if (pat[0] == '.' && pat[1] == '*' && !pat[2]) return 1;   /* "name.*" matches "name" too */
    return !*pat;
}

static int vfs_full_path_nl(const char *cwd, const char *path, char *out, u32 size)
{
    char tmp[VFS_PATH_MAX * 2];
    if ((path[0] == '\\' || path[0] == '/') && (!strncmp(path + 1, "\\?\\", 3) || !strncmp(path + 1, "??\\", 3) || !strncmp(path + 1, "\\.\\", 3))) {
        path += 4;                                                                    /* \\?\C:\x, \??\C:\x (NT), \\.\C:\x */
        if (!((path[0] | 32) >= 'a' && (path[0] | 32) <= 'z' && path[1] == ':')) return VFS_E_PATH_NOT_FOUND;
    } else if ((path[0] == '\\' || path[0] == '/') && path[1] == path[0]) return VFS_E_PATH_NOT_FOUND;    /* \\server\share: no network drives */
    int drive = ((path[0] | 32) >= 'a' && (path[0] | 32) <= 'z' && path[1] == ':');
    const char *rest = drive ? path + 2 : path;
    if (strlen(cwd) + strlen(path) + 4 >= sizeof tmp) return VFS_E_FILENAME_TOO_LONG;
    if (drive && (rest[0] == '\\' || rest[0] == '/')) strcpy(tmp, path);               /* C:\x */
    else if (drive && (cwd[0] | 32) != (path[0] | 32)) {                              /* D:x, other drive: its root */
        tmp[0] = path[0]; tmp[1] = ':'; tmp[2] = '\\'; strcpy(tmp + 3, rest);
    } else if (rest[0] == '\\' || rest[0] == '/') {                                   /* \x: root of the current drive */
        tmp[0] = cwd[0]; tmp[1] = ':'; strcpy(tmp + 2, rest);
    } else {                                                                          /* relative */
        size_t l = strlen(cwd);
        strcpy(tmp, cwd); tmp[l] = '\\'; strcpy(tmp + l + 1, rest);
    }
    path_t p;
    int e = parse(tmp, &p);
    if (e) return e;
    u32 o = 0;
    out[o++] = (char)('A' + p.drive); out[o++] = ':';
    if (!p.n) out[o++] = '\\';
    for (int i = 0; i < p.n; i++) {
        u32 l = (u32)strlen(p.comp[i]);
        if (o + l + 2 > size) return VFS_E_FILENAME_TOO_LONG;
        out[o++] = '\\';
        memcpy(out + o, p.comp[i], l); o += l;
    }
    out[o] = 0;
    return 0;
}

/* ---- volumes ----------------------------------------------------------------- */
static int try_mount(blkdev *dev, mount_t *m)
{
    for (unsigned i = 0; i < sizeof fs_types / sizeof *fs_types; i++)
        if (fs_types[i]->mount(dev, &m->vol) == 0) { m->fs = fs_types[i]; m->dev = dev; return 0; }
    return VFS_E_NOT_SUPPORTED;
}

static int has_children(blkdev *d)
{
    for (int i = 0; i < blk_count(); i++) if (blk_get(i)->parent == d) return 1;
    return 0;
}

static void log_mount(int l)
{
    vfs_volinfo vi;
    vfs_volume_info_nl((char)('A' + l), &vi);
    sg_log("[vfs] %c: = %s (%s, \"%s\", %llu MB, %llu MB free%s)\n", 'A' + l, drive_mount(l)->dev->name, vi.fs_name,
           vi.label, (unsigned long long)(vi.total_bytes >> 20), (unsigned long long)(vi.free_bytes >> 20),
           vi.read_only ? ", read-only" : "");
}

static u32 vfs_drives_nl(void)
{
    u32 bits = 0;
    for (int i = 0; i < 26; i++) if (drive_mount(i)) bits |= 1u << i;
    return bits;
}

static int vfs_volume_info_nl(char letter, vfs_volinfo *out)
{
    mount_t *m = drive_mount((letter | 32) - 'a');
    if (!m) return VFS_E_INVALID_DRIVE;
    memset(out, 0, sizeof *out);
    m->fs->volinfo(m->vol, out);
    out->read_only = !writable(m);
    return 0;
}

static const char *vfs_volume_note_nl(char letter)
{
    mount_t *m = drive_mount((letter | 32) - 'a');
    return m && m->fs == &ntfs_fs ? ntfs_write_status(m->vol) : NULL;
}

static int vfs_sync_nl(void)
{
    int err = 0;
    for (int i = 0; i < 26; i++) { mount_t *m = drive_mount(i); if (m && m->fs->sync(m->vol)) err = VFS_E_IO; }
    return err;
}


/* ---- the locked public functions ------------------------------------------------ */
#define LOCKED(call) do { sg_lock(&vfs_lk); __typeof__(call) r_ = call; sg_unlock(&vfs_lk); return r_; } while (0)
int vfs_open(const char *path, int access, int disp, u32 attr, vfs_file **out) { LOCKED(vfs_open_nl(path, access, disp, attr, out)); }
int vfs_read(vfs_file *f, void *buf, u32 len, u32 *done) { LOCKED(vfs_read_nl(f, buf, len, done)); }
int vfs_write(vfs_file *f, const void *buf, u32 len, u32 *done) { LOCKED(vfs_write_nl(f, buf, len, done)); }
int vfs_seek(vfs_file *f, long long off, int whence, u64 *newpos) { LOCKED(vfs_seek_nl(f, off, whence, newpos)); }
int vfs_truncate(vfs_file *f, u64 size) { LOCKED(vfs_truncate_nl(f, size)); }
int vfs_flush(vfs_file *f) { LOCKED(vfs_flush_nl(f)); }
int vfs_fstat(vfs_file *f, vfs_info *out) { LOCKED(vfs_fstat_nl(f, out)); }
int vfs_close(vfs_file *f) { LOCKED(vfs_close_nl(f)); }
int vfs_stat(const char *path, vfs_info *out) { LOCKED(vfs_stat_nl(path, out)); }
static int vfs_get_security_nl(const char *path, u8 *buf, u32 max, u32 *len)
{
    path_t p; mount_t *m; fs_node parent, node;
    int e = resolve(path, &p, &m, &parent, &node, NULL);
    if (e) return e;
    if (!m->fs->get_security) return VFS_E_NOT_SUPPORTED;
    return m->fs->get_security(m->vol, &node, buf, max, len);
}
int vfs_get_security(const char *path, u8 *buf, u32 max, u32 *len) { LOCKED(vfs_get_security_nl(path, buf, max, len)); }
int vfs_set_attr(const char *path, u32 attr) { LOCKED(vfs_set_attr_nl(path, attr)); }
int vfs_set_times(const char *path, u64 c, u64 a, u64 m) { LOCKED(vfs_set_times_nl(path, c, a, m)); }
int vfs_mkdir(const char *path) { LOCKED(vfs_mkdir_nl(path)); }
int vfs_rmdir(const char *path) { LOCKED(vfs_rmdir_nl(path)); }
int vfs_delete(const char *path) { LOCKED(vfs_delete_nl(path)); }
int vfs_rename(const char *from, const char *to, int replace) { LOCKED(vfs_rename_nl(from, to, replace)); }
int vfs_opendir(const char *path, vfs_dir **out) { LOCKED(vfs_opendir_nl(path, out)); }
int vfs_readdir(vfs_dir *d, vfs_info *out) { LOCKED(vfs_readdir_nl(d, out)); }
void vfs_closedir(vfs_dir *d) { sg_lock(&vfs_lk); vfs_closedir_nl(d); sg_unlock(&vfs_lk); }
int vfs_full_path(const char *cwd, const char *path, char *out, u32 size) { LOCKED(vfs_full_path_nl(cwd, path, out, size)); }
u32 vfs_drives(void) { LOCKED(vfs_drives_nl()); }
int vfs_volume_info(char letter, vfs_volinfo *out) { LOCKED(vfs_volume_info_nl(letter, out)); }
int vfs_sync(void) { LOCKED(vfs_sync_nl()); }
const char *vfs_volume_note(char letter) { LOCKED(vfs_volume_note_nl(letter)); }

#ifdef KG_HOST
/* ---- drive letters without a kernel (unit tests): our own table ---------------- */
static mount_t *drive_tab[26];
static mount_t *drive_mount(int l) { return l >= 0 && l < 26 ? drive_tab[l] : NULL; }

int vfs_mount(char letter, blkdev *dev)
{
    int l = letter ? (letter | 32) - 'a' : -1;
    if (l < 0) for (int i = 2; i < 26 && l < 0; i++) if (!drive_tab[i]) l = i;
    if (l < 0 || l >= 26) return VFS_E_INVALID_DRIVE;
    if (drive_tab[l]) return VFS_E_ALREADY_EXISTS;
    mount_t *m = sg_malloc(sizeof *m);
    if (!m) return VFS_E_NO_MEMORY;
    int e = try_mount(dev, m);
    if (e) { sg_free(m); return e; }
    drive_tab[l] = m;
    log_mount(l);
    return 0;
}

/* Mount every volume. C: is the partition we booted from (if known), else
 * the first volume with a \PORTALS folder, else the first volume; the
 * others get D:, E:, ... in the order the disks were found. */
void vfs_init(void)
{
    mount_t *found[24];
    int n = 0, boot = -1;
    u8 guid[16];
    int have_guid = sg_boot_part_guid(guid);
    for (int i = 0; i < blk_count() && n < 24; i++) {
        blkdev *d = blk_get(i);
        mount_t *m = sg_malloc(sizeof *m);
        if (!m || has_children(d) || try_mount(d, m)) { sg_free(m); continue; }
        if (boot < 0 && have_guid && !memcmp(d->uniq_guid, guid, 16)) boot = n;
        if (boot < 0 && !have_guid) {
            fs_node root, node;
            m->fs->root(m->vol, &root);
            if (!lookup(m, &root, "PORTALS", &node, NULL) && (node.attr & VFS_ATTR_DIRECTORY)) boot = n;
        }
        found[n++] = m;
    }
    if (!n) { sg_log("[vfs] no volumes found\n"); return; }
    if (boot < 0) boot = 0;
    int l = 2;
    drive_tab[l] = found[boot];
    for (int i = 0; i < n; i++) {
        while (l < 26 && drive_tab[l]) l++;
        if (i != boot && l < 26) drive_tab[l] = found[i];
    }
    for (int k = 2; k < 26; k++) if (drive_tab[k]) log_mount(k);
}

#else
/* ---- in the kernel: a kapi file system --------------------------------------------
 * kapi's fs_automount() offers us every block device (our partitions are
 * registered as block devices too) and gives each volume its drive
 * letter; the VFS finds volumes by letter with fs_volume(). The kapi
 * callbacks take paths relative to the volume root ("PORTALS\APPS\x.exe"). */
static int k_mount_nl(blockdev_t *bd, u64 start_lba, void **vol)
{
    blkdev *d = blk_of(bd);
    if (!d || start_lba || has_children(d)) return -1;
    mount_t *m = sg_malloc(sizeof *m);
    if (!m) return -1;
    if (try_mount(d, m)) { sg_free(m); return -1; }
    *vol = m;
    return 0;
}

static int k_open_nl(void *vol, const char *path, int flags, void **file)
{
    path_t p;
    p.m = vol; p.drive = -1;
    int e = split(path, &p);
    if (e) return -e;
    int disp = flags & FS_O_CREATE ? (flags & FS_O_TRUNC ? VFS_CREATE_ALWAYS : VFS_OPEN_ALWAYS)
                                   : (flags & FS_O_TRUNC ? VFS_TRUNCATE_EXISTING : VFS_OPEN_EXISTING);
    e = open_path(NULL, &p, flags & FS_O_WRITE ? VFS_READ | VFS_WRITE : VFS_READ, disp, 0, (vfs_file **)file);
    return e == VFS_E_ALREADY_EXISTS ? 0 : -e;
}

static s64 k_rw(void *file, u64 off, void *buf, u64 n, int write)
{
    vfs_file *f = file;
    u64 total = 0;
    f->pos = off;
    while (total < n) {
        u32 k = n - total > 0x40000000 ? 0x40000000 : (u32)(n - total), done;
        int e = write ? vfs_write_nl(f, (u8 *)buf + total, k, &done) : vfs_read_nl(f, (u8 *)buf + total, k, &done);
        if (e) return total ? (s64)total : -e;
        if (!done) break;
        total += done;
    }
    return (s64)total;
}
static int k_readdir_nl(void *vol, const char *path, fs_dirent_fn fn, void *ctx)
{
    path_t p;
    p.m = vol; p.drive = -1;
    vfs_dir *d;
    int e = split(path, &p);
    if (e || (e = opendir_path(NULL, &p, &d))) return -e;
    vfs_info info;
    fs_dirent_t de;
    while (!vfs_readdir_nl(d, &info)) {
        size_t l = strlen(info.name);
        if (l >= sizeof de.name) continue;                     /* does not fit kapi's 256 bytes */
        memcpy(de.name, info.name, l + 1);
        de.size = info.size; de.attributes = info.attr; de.mtime = info.mtime;
        if (fn(&de, ctx)) break;
    }
    vfs_closedir_nl(d);
    return 0;
}

static int k_mount(blockdev_t *bd, u64 start_lba, void **vol) { LOCKED(k_mount_nl(bd, start_lba, vol)); }
static int k_open(void *vol, const char *path, int flags, void **file) { LOCKED(k_open_nl(vol, path, flags, file)); }
static s64 k_read(void *file, u64 off, void *buf, u64 n) { LOCKED(k_rw(file, off, buf, n, 0)); }
static s64 k_write(void *file, u64 off, const void *buf, u64 n) { LOCKED(k_rw(file, off, (void *)buf, n, 1)); }
static u64 k_size(void *file) { LOCKED(((vfs_file *)file)->node.size); }
static void k_close(void *file) { vfs_close(file); }
static int k_readdir(void *vol, const char *path, fs_dirent_fn fn, void *ctx) { LOCKED(k_readdir_nl(vol, path, fn, ctx)); }

static const filesystem_t portals_fs = { "fat/exfat/ntfs", k_mount, k_open, k_read, k_write, k_size, k_close, k_readdir };

static mount_t *drive_mount(int l)
{
    volume_t *v = l >= 0 && l < 26 ? fs_volume((char)('A' + l)) : NULL;
    return v && v->fs == &portals_fs ? v->vol : NULL;
}

/* Kernels with fs_automount() mount for us; these are for tests and tools. */
void vfs_init(void) { fs_automount(); for (int k = 2; k < 26; k++) if (drive_mount(k)) log_mount(k); }
int  vfs_mount(char letter, blkdev *dev) { (void)letter; (void)dev; return VFS_E_NOT_SUPPORTED; }

/* Write-back: the block cache's dirty blocks go to the disk every 2 s. */
static void flusher(void *arg)
{
    (void)arg;
    for (;;) {
        sleep_ms(2000);
        if (bc_dirty_count() || nj_pending) vfs_sync();      /* (nj_pending: NTFS metadata, ntfs_journal.c) */
    }
}

/* S3 (kapi.h pm_register): everything is written out (NTFS volumes are marked
 * clean), then the VFS and the cache stay locked until the disks are back. */
static int files_quiesce(void *ctx)
{
    (void)ctx;
    sg_lock(&vfs_lk);
    if (vfs_sync_nl()) sg_log("[vfs] not everything could be written before sleeping\n");
    bc_hold(1);
    return 0;
}
static void files_thaw(void *ctx) { (void)ctx; bc_hold(0); sg_unlock(&vfs_lk); }
static pm_dev_t files_pm = { .name = "the file systems", .order = PM_FILES, .quiesce = files_quiesce, .thaw = files_thaw };

/* Files open on the volumes of a block device (USB sticks cannot keep them through S3); -1: Portals runs from it. */
int vfs_open_on(int (*is_it)(blockdev_t *b, void *ctx), void *ctx)
{
    int n = 0;
    sg_lock(&vfs_lk);
    for (int l = 0; l < 26 && n >= 0; l++) {
        volume_t *v = fs_volume((char)('A' + l));
        if (!v || v->fs != &portals_fs || !is_it(v->bd, ctx)) continue;
        if (l == 2) n = -1;
        else for (vfs_file *f = open_files; f; f = f->next) if (f->m == v->vol) n++;
    }
    sg_unlock(&vfs_lk);
    return n;
}

int vfs_detach(int (*is_it)(blockdev_t *b, void *ctx), void (*take)(void *ctx), void *ctx)
{
    int n = 0;
    sg_lock(&vfs_lk);
    for (int l = 0; l < 26 && n >= 0; l++) {
        volume_t *v = fs_volume((char)('A' + l));
        if (!v || !is_it(v->bd, ctx)) continue;
        if (l == 2) n = -1;
        else if (v->fs != &portals_fs) n++;                   /* another file system driver: we cannot tell */
        else for (vfs_file *f = open_files; f; f = f->next) if (f->m == v->vol) n++;
    }
    if (!n) {
        if (vfs_sync_nl()) n = 1;
        else take(ctx);
    }
    sg_unlock(&vfs_lk);
    return n;
}

static int vfs_driver_init(void)
{
    pm_register(&files_pm);
    kthread_create("vfs-flush", flusher, NULL);
    return fs_register(&portals_fs);
}
static driver_t vfs_driver = { "vfs", vfs_driver_init, NULL };
KAPI_DRIVER(vfs_driver);
#endif
