/*
 * ntfile.c - files, second part:
 *
 *   - ntdll: NtCreateFile, NtOpenFile, NtReadFile, NtWriteFile,
 *     NtQuery/SetInformationFile, NtQueryDirectoryFile(Ex),
 *     NtQueryVolumeInformationFile, NtQuery(Full)AttributesFile,
 *     NtCreateNamedPipeFile, NtFsControlFile, NtDeviceIoControlFile,
 *     NtCancelIoFile(Ex), completion ports, sections, NtQueryObject... Rust's
 *     standard library, Go and the C++ runtime call these directly;
 *   - kernel32: Get/SetFileInformationByHandle(Ex), CreateFile2, CopyFileEx,
 *     ReplaceFile, volume and device names, system folders, links (which our
 *     file systems do not have: they fail the way they do on FAT).
 *
 * All of it on the file system calls of files.c and the requests of kio.c.
 */
#include "kio.h"
#include "files.h"
#include "../../fs/win32/files_abi.h"

typedef int BOOL;
typedef u32 DWORD, NTSTATUS;
typedef khandle HANDLE;
#define TRUE 1
#define FALSE 0
#define INVALID ((HANDLE)~0ull)
#define ST_INVALID_HANDLE   0xC0000008u
#define ST_INVALID_PARAM    0xC000000Du
#define ST_NOT_SUPPORTED    0xC00000BBu
#define ST_NOT_IMPLEMENTED  0xC0000002u
#define ST_INVALID_CLASS    0xC0000003u
#define ST_LENGTH_MISMATCH  0xC0000004u
#define ST_BAD_DEVICE_REQ   0xC0000010u
#define ST_NO_MORE_FILES    0x80000006u
#define ST_NO_SUCH_FILE     0xC000000Fu
#define ST_BUFFER_OVERFLOW  0x80000005u
#define ST_BUFFER_TOO_SMALL 0xC0000023u
#define ST_NO_MEMORY        0xC0000017u
#define ST_PENDING          0x103u

USER_SYSCALL(nt_wf_set_attr, 0x1908);
USER_SYSCALL(nt_wf_set_times, 0x1909);
USER_SYSCALL(nt_wf_seek, 0x1903);
USER_SYSCALL(nt_wf_flush, 0x1905);
USER_SYSCALL(nt_wf_kind, 0x1916);
USER_SYSCALL(nt_wf_path, 0x1917);
USER_SYSCALL(nt_wf_volume, 0x1915);
USER_SYSCALL(nt_wf_drives, 0x1914);
USER_SYSCALL(nt_wf_set_delete, 0x191D);
USER_SYSCALL(nt_wf_rename_h, 0x191E);
USER_SYSCALL(nt_wf_mkdir, 0x190C);
USER_SYSCALL(nt_section_create, 0x1920);
USER_SYSCALL(nt_map_view, 0x1922);
USER_SYSCALL(nt_unmap_view, 0x1923);
USER_SYSCALL(nt_cancel, 0x1F01);
USER_SYSCALL(nt_port_create, 0x1F02);
USER_SYSCALL(nt_port_assoc, 0x1F03);
USER_SYSCALL(nt_port_post, 0x1F04);
USER_SYSCALL(nt_port_get, 0x1F05);
USER_SYSCALL(nt_modes, 0x1F06);
USER_SYSCALL(nt_pipe, 0x1F07);
USER_SYSCALL(nt_object, 0x1F12);
USER_SYSCALL(nt_alert, 0x1F13);
_Static_assert(WF_RENAME_H == 0x191E && WF_SECTION_CREATE == 0x1920 && KIO_ALERT == 0x1F13, "system call numbers");

typedef struct { u16 Length, MaximumLength; PAD64(pad) wchar *Buffer; } USTR;
typedef struct { u32 Length; PAD64(pad) uptr RootDirectory; USTR *ObjectName; u32 Attributes; PAD64(pad2) void *sd, *qos; } OBJ_ATTR;
typedef struct { uptr Status, Information; } IOSB;

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static BOOL fail(u32 e) { set_err(e); return FALSE; }
/* Win32 error of a file call -> NTSTATUS (what programs look at) */
static NTSTATUS st_of(u64 e)
{
    static const struct { u16 e; u32 st; } m[] = {
        { 2, 0xC0000034 }, { 3, 0xC000003A }, { 4, 0xC000011F }, { 5, 0xC0000022 }, { 6, ST_INVALID_HANDLE }, { 8, ST_NO_MEMORY }, { 15, 0xC000003A },
        { 18, ST_NO_MORE_FILES }, { 19, 0xC00000A2 }, { 32, 0xC0000043 }, { 33, 0xC0000054 }, { 158, 0xC000007E }, { 38, 0xC0000011 }, { 50, ST_NOT_SUPPORTED }, { 80, 0xC0000035 }, { 87, ST_INVALID_PARAM },
        { 112, 0xC000007F }, { 123, 0xC0000033 }, { 145, 0xC0000101 }, { 183, 0xC0000035 }, { 206, 0xC0000106 }, { 231, 0xC00000AE }, { 267, 0xC0000103 }, { 998, 0xC0000005 },
    };
    if (!e) return 0;
    for (size_t i = 0; i < sizeof m / sizeof m[0]; i++) if (m[i].e == e) return m[i].st;
    return 0xC0070000u | (u32)e;
}
static u32 err_of(NTSTATUS st) { return kio_status_error(st); }
static u32 to8(const wchar *w, size_t n, char *out)
{
    if (utf16_to_utf8(w, n, NULL, 0) >= WF_PATH_MAX) return 206;
    out[utf16_to_utf8(w, n, out, WF_PATH_MAX - 1)] = 0;
    return 0;
}
static int is_con(u64 h) { return h == 0x100 || h == 0x104 || h == 0x108 || h == 0x10C; }

/* ---- directory listings by handle: a FindFirstFile handle next to the folder's ------------- */
typedef struct cursor { struct cursor *next; u64 h; HANDLE find; int first; f_info i; char pattern[256]; } cursor;
static cursor *cursors;
static ulock_t cur_lock;
void ntfile_closed(u64 h)                                       /* CloseHandle */
{
    if (!cursors) return;
    ulock(&cur_lock);
    for (cursor **pp = &cursors; *pp; pp = &(*pp)->next) if ((*pp)->h == h) { cursor *c = *pp; *pp = c->next; if (c->find) sys_close(U(c->find)); proc_free(c); break; }
    uunlock(&cur_lock);
}
/* The next entry (kept: it is given again if it did not fit): 0 or a Win32 error. */
static u32 dir_next(u64 h, int restart, const char *pattern, cursor **out)
{
    if (restart) ntfile_closed(h);
    cursor *c = cursors;
    while (c && c->h != h) c = c->next;
    if (!c) {
        char p[WF_PATH_MAX + 260];
        if (KCALL(nt_wf_kind, h) != 2) return KCALL(nt_wf_kind, h) ? 87 : 6;
        u32 e = (u32)KCALL(nt_wf_path, h, U(p));
        if (e) return e;
        c = proc_alloc(sizeof *c);
        if (!c) return 8;
        memset(c, 0, sizeof *c);
        strncpy(c->pattern, pattern && *pattern ? pattern : "*", sizeof c->pattern - 1);
        size_t n = strlen(p);
        if (n && p[n - 1] != '\\') strcat(p, "\\");
        strcat(p, c->pattern);
        e = f_find_first(p, &c->i, &c->find);
        if (e) { proc_free(c); return e; }
        c->h = h; c->first = 1;
        ulock(&cur_lock);
        c->next = cursors; cursors = c;
        uunlock(&cur_lock);
    }
    *out = c;
    if (c->first == 1) return 0;                                /* an entry waits */
    if (c->first == 2) return 18;
    u32 e = f_find_next(c->find, &c->i);
    if (e) { c->first = 2; return e; }
    c->first = 1;
    return 0;
}
static int is_dots(const char *n) { return n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2])); }

/* Entries of FILE_INFORMATION_CLASS cls into buf: 0, 18 (no more), 122/234 too small. ALWAYS from kernel layouts. */
static u32 list_dir(u64 h, u32 cls, void *buf, u32 len, int restart, int single, const char *pattern, u32 *used)
{
    /* offset of the name for: 1 Directory, 2 FullDirectory, 3 BothDirectory, 12 Names, 37 IdBothDirectory, 38 IdFullDirectory, 60 IdExtdDirectory, 63 IdExtdBoth */
    u32 base = cls == 1 ? 64 : cls == 2 ? 68 : cls == 3 ? 94 : cls == 12 ? 12 : cls == 37 ? 104 : cls == 38 ? 80 : cls == 60 ? 88 : cls == 63 ? 114 : 0;
    u32 at = 0, last = ~0u, e;
    cursor *c;
    if (!base) return 87;
    while (!(e = dir_next(h, restart, pattern, &c))) {
        restart = 0;
        size_t nl = utf8_to_utf16(c->i.name, strlen(c->i.name), NULL, 0) * 2;
        if (at + base + nl > len) return last == ~0u ? 122 : (*used = last == ~0u ? 0 : at, 0);
        u8 *o = (u8 *)buf + at;
        memset(o, 0, base);
        if (last != ~0u) *(u32 *)((u8 *)buf + last) = at - last;
        const f_info *i = &c->i;
        u64 id = is_dots(i->name) ? 0 : i->index;
        if (cls == 12) *(u32 *)(o + 8) = (u32)nl;
        else {
            u64 v[6] = { i->ctime, i->atime ? i->atime : i->mtime, i->mtime, i->mtime, i->size, (i->size + 4095) & ~4095ull };
            memcpy(o + 8, v, 48);
            *(u32 *)(o + 56) = i->attr;
            *(u32 *)(o + 60) = (u32)nl;
            wchar sn[14];
            size_t sl = strcmp(i->name, i->short_name) ? utf8_to_utf16(i->short_name, strlen(i->short_name), sn, 12) : 0;
            if (cls == 3 || cls == 37) { o[68] = (u8)(sl * 2); memcpy(o + 70, sn, sl * 2); }
            if (cls == 37) *(u64 *)(o + 96) = id;
            if (cls == 38) *(u64 *)(o + 72) = id;
            if (cls == 60 || cls == 63) memcpy(o + 72, &id, 8);     /* EaSize, ReparseTag, FileId (16 bytes) */
        }
        utf8_to_utf16(i->name, strlen(i->name), (wchar *)(o + base), nl / 2);
        last = at;
        *used = at + base + (u32)nl;
        at = (at + base + (u32)nl + 7) & ~7u;
        c->first = 0;                                            /* taken */
        if (single) break;
    }
    if (e && last == ~0u) return e;
    return 0;
}

/* ---- information about an open file (shared by NtQueryInformationFile and GetFileInformationByHandleEx) ---- */
static u32 to_nt_name(u64 h, wchar *out, u32 max, u32 *bytes)   /* the path without its drive: "\\dir\\file" */
{
    char p[WF_PATH_MAX];
    u32 e = (u32)KCALL(nt_wf_path, h, U(p));
    if (e) return e;
    const char *q = p[1] == ':' ? p + 2 : p;
    size_t n = utf8_to_utf16(q, strlen(q), NULL, 0);
    *bytes = (u32)n * 2;
    if (n * 2 > max) { utf8_to_utf16(q, strlen(q), out, max / 2); return 234; }
    utf8_to_utf16(q, strlen(q), out, n);
    return 0;
}

NTSTATUS WINAPI NtQueryInformationFile(uptr h, IOSB *io, void *buf, u32 len, u32 cls)
{
    f_info i;
    u8 *o = buf;
    u32 need = 0, e;
    int pipe = 0;
    static const struct { u8 cls, size; } sizes[] = { { 4, 40 }, { 5, 24 }, { 6, 8 }, { 7, 4 }, { 8, 4 }, { 14, 8 }, { 16, 4 }, { 17, 4 }, { 34, 56 }, { 35, 8 }, { 24, 40 }, { 59, 24 }, { 54, 4 } };
    if (cls != 9 && cls != 18 && cls != 47 && cls != 48 && cls != 58 && cls != 21) {
        for (size_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++) if (sizes[k].cls == cls) need = sizes[k].size;
        if (!need) return ST_INVALID_CLASS;
        if (len < need) return ST_LENGTH_MISMATCH;
    }
    if ((e = f_fstat((HANDLE)h, &i))) {
        u32 pi[8];
        pipe = KCALL(nt_pipe, U(KP_INFO), h, U(pi)) == 0;
        if (!pipe && !(KCALL(nt_object, h) & 2)) return is_con(h) ? ST_BAD_DEVICE_REQ : ST_INVALID_HANDLE;
        memset(&i, 0, sizeof i);
        i.attr = 0x80; i.nlinks = 1;
        if (cls == 24) {                                         /* FilePipeLocalInformation */
            u32 out[3] = { 0, 0, 0 };
            memset(o, 0, 40);
            u32 *w = (u32 *)o;
            KCALL(nt_pipe, U(KP_PEEK), h, U(0), U(0), U(out));
            w[0] = pi[0] >> 2 & 1; w[1] = 2; w[2] = pi[4]; w[3] = pi[5]; w[4] = pi[3]; w[5] = out[1]; w[6] = pi[2]; w[7] = pi[2]; w[8] = pi[6] == 0 ? 2 : pi[6] == 1 ? 3 : 4; w[9] = pi[0] & 1;
            io->Status = 0; io->Information = 40;
            return 0;
        }
    } else if (cls == 24) return ST_INVALID_PARAM;
    int dir = (i.attr & 0x10) != 0;
    memset(o, 0, need);
    switch (cls) {
    case 4: { u64 v[4] = { i.ctime, i.atime ? i.atime : i.mtime, i.mtime, i.mtime }; memcpy(o, v, 32); *(u32 *)(o + 32) = i.attr; break; }     /* Basic */
    case 5: *(u64 *)o = (i.size + 4095) & ~4095ull; *(u64 *)(o + 8) = i.size; *(u32 *)(o + 16) = 1; o[21] = (u8)dir; break;                   /* Standard */
    case 6: *(u64 *)o = i.index; break;                                                                                                      /* Internal */
    case 7: case 17: break;                                                                                                                 /* Ea, Alignment */
    case 8: *(u32 *)o = 0x1F01FF; break;                                                                                                    /* Access */
    case 14: { u64 pos = 0; KCALL(nt_wf_seek, h, U(0), U(1), U(&pos)); *(u64 *)o = pos; break; }                                                   /* Position */
    case 16: *(u32 *)o = 0x20; break;                                                                                                       /* Mode: synchronous */
    case 34: { u64 v[6] = { i.ctime, i.atime ? i.atime : i.mtime, i.mtime, i.mtime, (i.size + 4095) & ~4095ull, i.size }; memcpy(o, v, 48); *(u32 *)(o + 48) = i.attr; break; }   /* NetworkOpen */
    case 35: *(u32 *)o = i.attr; break;                                                                                                     /* AttributeTag */
    case 59: *(u64 *)o = i.serial; memcpy(o + 8, &i.index, 8); break;                                                                       /* Id */
    case 54: break;
    case 9: case 48: case 58: {                                                                                                             /* Name, NormalizedName */
        u32 n = 0;
        if (len < 8) return ST_LENGTH_MISMATCH;
        if (pipe) {
            char nm[256], full[300];
            KCALL(nt_pipe, U(KP_NAME), h, U(nm), U(sizeof nm));
            fmt_snprintf(full, sizeof full, "\\%s", nm);
            n = (u32)utf8_to_utf16(full, strlen(full), NULL, 0) * 2;
            if (n + 4 > len) return ST_BUFFER_OVERFLOW;
            utf8_to_utf16(full, strlen(full), (wchar *)(o + 4), n / 2);
        } else if ((e = to_nt_name(h, (wchar *)(o + 4), len - 4, &n)) && e != 234) return st_of(e);
        *(u32 *)o = n;
        need = 4 + n;
        if (e == 234) { io->Status = ST_BUFFER_OVERFLOW; io->Information = len; return ST_BUFFER_OVERFLOW; }
        break;
    }
    case 18: {                                                                                                                              /* All: the ones above, one after the other */
        if (len < 104) return ST_LENGTH_MISMATCH;
        memset(o, 0, 104);
        u64 v[4] = { i.ctime, i.atime ? i.atime : i.mtime, i.mtime, i.mtime }, pos = 0;
        memcpy(o, v, 32); *(u32 *)(o + 32) = i.attr;
        *(u64 *)(o + 40) = (i.size + 4095) & ~4095ull; *(u64 *)(o + 48) = i.size; *(u32 *)(o + 56) = i.nlinks ? i.nlinks : 1; o[61] = (u8)dir;
        *(u64 *)(o + 64) = i.index; *(u32 *)(o + 76) = 0x1F01FF;
        KCALL(nt_wf_seek, h, U(0), U(1), U(&pos)); *(u64 *)(o + 80) = pos;
        *(u32 *)(o + 88) = 0x20;
        u8 nm[1030];
        IOSB io2;
        u32 n = NtQueryInformationFile(h, &io2, nm, sizeof nm, 9) ? 0 : *(u32 *)nm;
        *(u32 *)(o + 96) = n;
        u32 room = len - 100;
        memcpy(o + 100, nm + 4, n < room ? n : room);
        io->Status = n > room ? ST_BUFFER_OVERFLOW : 0; io->Information = n > room ? len : 100 + n;
        return (NTSTATUS)io->Status;
    }
    case 21: return 0xC0000034u;                                                                                                            /* AlternateName: none */
    default: return ST_INVALID_CLASS;
    }
    io->Status = 0; io->Information = need;
    return 0;
}

/* "\\??\\C:\\x", "\\\\?\\C:\\x", "C:\\x" or a name relative to a folder handle -> a path for the file calls */
#include "../../net/sockobj.h"
USER_SYSCALL(nt_sockobj, 0x1840);
static NTSTATUS nt_path(const OBJ_ATTR *a, char *out, int *kind)      /* kind: 0 file, 1 pipe (out = its name), 2 the pipe file system, 3 AFD, 4 NUL, 5 console in, 6 console out */
{
    char n[WF_PATH_MAX];
    *kind = 0;
    if (!a || !a->ObjectName) return ST_INVALID_PARAM;
    u32 e = to8(a->ObjectName->Buffer, a->ObjectName->Length / 2, n);
    if (e) return st_of(e);
    if (a->RootDirectory) {
        u32 pi[8];
        if (KCALL(nt_pipe, U(KP_INFO), a->RootDirectory, U(pi)) == 0) {        /* relative to a pipe: its other end */
            *kind = 1;
            return n[0] ? 0xC0000034u : (NTSTATUS)KCALL(nt_pipe, U(KP_NAME), a->RootDirectory, U(out), U(256));
        }
        if (KCALL(nt_object, a->RootDirectory) & 2) { *kind = 1; strcpy(out, n); return 0; }     /* \Device\NamedPipe\ (opened as such: below) */
        e = (u32)KCALL(nt_wf_path, a->RootDirectory, U(out));
        if (e) return st_of(e);
        size_t l = strlen(out);
        if (l + strlen(n) + 2 > WF_PATH_MAX) return 0xC0000106u;
        if (n[0]) { if (l && out[l - 1] != '\\') strcat(out, "\\"); strcat(out, n); }
        return 0;
    }
    const char *p = n;
    if (!strncmp(p, "\\??\\", 4) || !strncmp(p, "\\\\?\\", 4) || !strncmp(p, "\\\\.\\", 4)) p += 4;
    else if (!stricmp_(p, "\\Device\\NamedPipe\\") || !stricmp_(p, "\\Device\\NamedPipe")) { *kind = 2; return 0; }
    else if (tolower_((u8)p[1]) == 'd' && !strncmp(p, "\\Device\\", 8)) {
        if (!stricmp_(p, "\\Device\\Null")) { *kind = 4; return 0; }
        char low[24];
        strncpy(low, p, 23); low[23] = 0;
        if (!strncmp(low, "\\Device\\NamedPipe\\", 18)) { *kind = 1; strcpy(out, p + 18); return 0; }
        if (!strncmp(low, "\\Device\\Afd", 11)) { *kind = 3; return 0; }
        if (!strncmp(low, "\\Device\\HarddiskVolume", 22)) {            /* \Device\HarddiskVolume3\x: the drive (QueryDosDevice) */
            int v = (int)strtol(p + 22, NULL, 10);
            const char *r = strchr(p + 22, '\\');
            fmt_snprintf(out, WF_PATH_MAX, "%c:%s", 'C' + v - 1, r ? r : "\\");
            return 0;
        }
        return 0xC000003Au;
    }
    if (!stricmp_(p, "NUL")) { *kind = 4; return 0; }
    if (!stricmp_(p, "CONIN$")) { *kind = 5; return 0; }
    if (!stricmp_(p, "CONOUT$")) { *kind = 6; return 0; }
    if (tolower_((u8)p[0]) == 'p' && (!strncmp(p, "pipe\\", 5) || !strncmp(p, "PIPE\\", 5))) { *kind = 1; strcpy(out, p + 5); return 0; }
    strcpy(out, p);
    return 0;
}

USER_SYSCALL(nt_null, 0x1F15);
#define OPT_DIRECTORY  0x00000001
#define OPT_SYNC_ALERT 0x00000010
#define OPT_SYNC       0x00000020
#define OPT_NONDIR     0x00000040
#define OPT_DELETE     0x00001000
NTSTATUS WINAPI NtCreateFile(uptr *h, u32 access, OBJ_ATTR *a, IOSB *io, s64 *alloc, u32 attr, u32 share, u32 disp, u32 opt, void *ea, u32 ealen)
{
    (void)alloc; (void)ea; (void)ealen;
    char p[WF_PATH_MAX];
    int kind;
    NTSTATUS st = nt_path(a, p, &kind);
    if (st) return st;
    int async = !(opt & (OPT_SYNC | OPT_SYNC_ALERT));
    if (kind == 1) {
        u64 got = 0;
        st = (NTSTATUS)KCALL(nt_pipe, U(KP_OPEN), U(p), U((access & 0x80000001 ? 1 : 0) | (access & 0x40000002 ? 2 : 0)), U(async ? 0x40000000u : 0), U(&got));
        *h = (uptr)got;
        if (!st && (a->Attributes & 2)) kio_inherit(*h);
        io->Status = st; io->Information = 1;
        return st;
    }
    if (kind == 2 || kind == 4) {                               /* the pipe file system's root is only used to name pipes */
        *h = KCALL(nt_null);
        io->Status = 0; io->Information = 1;
        return *h ? 0 : ST_NO_MEMORY;
    }
    if (kind == 3) {                                            /* the socket driver: only for IOCTL_AFD_POLL */
        *h = KCALL(nt_sockobj, KA(SO_AFD));
        io->Status = 0; io->Information = 1;
        return *h && (sptr)*h > 0 ? 0 : 0xC0000034u;
    }
    if (kind >= 5) { *h = kind == 5 ? 0x100 : 0x104; io->Status = 0; io->Information = 1; return 0; }
    static const u8 disps[6] = { 2, 3, 1, 4, 5, 2 };             /* SUPERSEDE, OPEN, CREATE, OPEN_IF, OVERWRITE, OVERWRITE_IF -> CreateFile's */
    if (disp > 5) return ST_INVALID_PARAM;
    f_info i;
    u32 have = f_stat(p, &i);
    if (opt & OPT_DIRECTORY) {
        if (!have && !(i.attr & 0x10)) return 0xC0000103u;       /* STATUS_NOT_A_DIRECTORY */
        if (!have && disp == 2) return 0xC0000035u;
        if (have && disp != 1) { u32 e = (u32)KCALL(nt_wf_mkdir, U(p)); if (e) return st_of(e); }
    } else if (!have && (i.attr & 0x10) && (opt & OPT_NONDIR)) return 0xC00000BAu;     /* STATUS_FILE_IS_A_DIRECTORY */
    int is_dir = (opt & OPT_DIRECTORY) || (!have && (i.attr & 0x10));
    u32 e0 = TEB_LAST_ERROR(teb());
    HANDLE f = k32f_CreateFileA(p, access, share, NULL, is_dir ? 3 : disps[disp], (attr & 0xFFFF) | 0x02000000u | (opt & OPT_DELETE ? 0x04000000u : 0) | (async ? 0x40000000u : 0), NULL);
    u32 e = TEB_LAST_ERROR(teb());
    TEB_LAST_ERROR(teb()) = e0;
    if (f == INVALID) return st_of(e);
    *h = (uptr)f;
    if (a->Attributes & 2) kio_inherit(*h);                     /* OBJ_INHERIT */
    io->Status = 0; io->Information = have ? 2 : disp == 1 || disp == 3 ? 1 : 3;   /* FILE_CREATED, OPENED, OVERWRITTEN */
    return 0;
}
NTSTATUS WINAPI NtOpenFile(uptr *h, u32 access, OBJ_ATTR *a, IOSB *io, u32 share, u32 opt) { return NtCreateFile(h, access, a, io, NULL, 0, share, 1, opt, NULL, 0); }

static NTSTATUS rw(u64 h, u64 ev, void *apc, void *ctx, IOSB *io, void *buf, u32 len, s64 *off, int write)
{
    if (is_con(h)) {
        u32 n = 0;
        if (!(write ? k32f_WriteFile((HANDLE)h, buf, len, &n, NULL) : k32f_ReadFile((HANDLE)h, buf, len, &n, NULL))) return 0xC0000022u;
        io->Status = 0; io->Information = n;
        if (ev) sys_event_op(ev, 0);
        return 0;
    }
    u64 at = off && *off >= 0 ? (u64)*off : ~0ull;               /* NULL, or -2 FILE_USE_FILE_POINTER_POSITION; -1 = the end: for appending */
    if (off && *off == -1 && write) KCALL(nt_wf_seek, h, U(0), U(2), U(0));
    kio_req r = { .h = h, .event = ev, .apc = U(apc), .ctx = U(ctx), .iosb = U(io), .buf = U(buf), .off = at, .len = len, .op = write ? KIO_WRITE : KIO_READ };
    return (NTSTATUS)sys_io(&r);
}
NTSTATUS WINAPI NtReadFile(uptr h, uptr ev, void *apc, void *ctx, IOSB *io, void *buf, u32 len, s64 *off, u32 *key) { (void)key; return rw(h, ev, apc, ctx, io, buf, len, off, 0); }
NTSTATUS WINAPI NtWriteFile(uptr h, uptr ev, void *apc, void *ctx, IOSB *io, void *buf, u32 len, s64 *off, u32 *key) { (void)key; return rw(h, ev, apc, ctx, io, buf, len, off, 1); }
static NTSTATUS WINAPI NtLockFile(uptr h, uptr ev, uptr apc, uptr ctx, IOSB *io, const s64 *at, const s64 *len, u32 key, u8 now, u8 excl)
{
    (void)apc; (void)ctx; (void)key;
    struct { uptr st, info; u64 at; HANDLE ev; } ov = { 0, 0, (u64)*at, (HANDLE)ev };           /* OVERLAPPED */
    u32 e = k32f_LockFileEx((HANDLE)h, (now ? 1 : 0) | (excl ? 2 : 0), 0, (u32)*len, (u32)((u64)*len >> 32), &ov) ? 0 : TEB_LAST_ERROR(teb());
    io->Information = 0;
    return io->Status = e == 33 ? 0xC0000055 : st_of(e);           /* STATUS_LOCK_NOT_GRANTED */
}
static NTSTATUS WINAPI NtUnlockFile(uptr h, IOSB *io, const s64 *at, const s64 *len, u32 key)
{
    (void)key;
    io->Information = 0;
    return io->Status = k32f_UnlockFile((HANDLE)h, (u32)*at, (u32)((u64)*at >> 32), (u32)*len, (u32)((u64)*len >> 32)) ? 0 : st_of(TEB_LAST_ERROR(teb()));
}
static NTSTATUS WINAPI NtFlushBuffersFile(uptr h, IOSB *io) { io->Status = 0; io->Information = 0; return k32f_FlushFileBuffers((HANDLE)h) ? 0 : st_of(TEB_LAST_ERROR(teb())); }
static NTSTATUS WINAPI NtCancelIoFileEx(uptr h, IOSB *which, IOSB *io) { NTSTATUS st = (NTSTATUS)KCALL(nt_cancel, h, U(which), U(0)); io->Status = st; io->Information = 0; return st; }
static NTSTATUS WINAPI NtCancelIoFile(uptr h, IOSB *io) { NTSTATUS st = (NTSTATUS)KCALL(nt_cancel, h, U(0), U(1)); if (st == 0xC0000225u) st = 0; io->Status = st; io->Information = 0; return st; }

static u32 set_info(u64 h, u32 cls, const void *buf, u32 len)     /* FILE_INFORMATION_CLASS; a Win32 error */
{
    char p[WF_PATH_MAX];
    u32 e;
    switch (cls) {
    case 4: {                                                   /* Basic: 0 = leave, -1 = do not update */
        const u64 *t = buf;
        if (len < 36) return 24;
        u64 v[3] = { t[0], t[1], t[2] };
        for (int k = 0; k < 3; k++) if (v[k] == ~0ull || v[k] == ~1ull) v[k] = 0;
        if ((v[0] || v[1] || v[2]) && (e = (u32)KCALL(nt_wf_set_times, h, U(v)))) return e;
        u32 attr = *(const u32 *)((const u8 *)buf + 32);
        if (attr) { if ((e = (u32)KCALL(nt_wf_path, h, U(p)))) return e; return (u32)KCALL(nt_wf_set_attr, U(p), U(attr & 0x27 ? attr & 0x27 : 0x80)); }
        return 0;
    }
    case 13: return len < 1 ? 24 : (u32)KCALL(nt_wf_set_delete, h, U(*(const u8 *)buf != 0));     /* Disposition */
    case 64: return len < 4 ? 24 : (u32)KCALL(nt_wf_set_delete, h, U(*(const u32 *)buf & 1));     /* DispositionEx */
    case 14: return len < 8 ? 24 : (u32)KCALL(nt_wf_seek, h, *(const u64 *)buf, U(0), U(0));      /* Position */
    case 20: case 19: {                                          /* EndOfFile, Allocation */
        u64 pos = 0;
        if (len < 8) return 24;
        if (cls == 19) { f_info i; if ((e = f_fstat((HANDLE)h, &i))) return e; if (*(const u64 *)buf >= i.size) return 0; }    /* (more room than the file has is no change we can keep) */
        if ((e = (u32)KCALL(nt_wf_seek, h, U(0), U(1), U(&pos))) || (e = (u32)KCALL(nt_wf_seek, h, *(const u64 *)buf, U(0), U(0)))) return e;
        e = k32f_SetEndOfFile((HANDLE)h) ? 0 : TEB_LAST_ERROR(teb());
        KCALL(nt_wf_seek, h, pos, U(0), U(0));
        return e;
    }
    case 10: case 65: {                                          /* Rename, RenameEx: flags or ReplaceIfExists, RootDirectory, FileNameLength, FileName */
        const u8 *b = buf;
        enum { HEAD = ON64(20, 12) };
        if (len < HEAD) return 24;
        u32 nl = *(const u32 *)(b + HEAD - 4), n = nl / 2;
        const wchar *w = (const wchar *)(b + HEAD);
        u64 root = *(const uptr *)(b + sizeof(uptr));
        if (HEAD + (u64)nl > len + 2) return 24;
        char name[WF_PATH_MAX];
        if ((e = to8(w, n, name))) return e;
        if (root || (!strchr(name, '\\') && !strchr(name, ':'))) {   /* a bare name: in the same folder */
            if ((e = (u32)KCALL(nt_wf_path, root ? root : h, U(p)))) return e;
            char *sl = strrchr(p, '\\');
            if (root) { size_t l = strlen(p); if (l && p[l - 1] != '\\') strcat(p, "\\"); } else if (sl) sl[1] = 0;
            if (strlen(p) + strlen(name) >= sizeof p) return 206;
            strcat(p, name);
        } else strcpy(p, name);
        return (u32)KCALL(nt_wf_rename_h, h, U(p), U(cls == 65 ? *(const u32 *)b & 1 : b[0] != 0));
    }
    case 23: { u32 mode = ((const u32 *)buf)[0] ? 2 : 0; if (((const u32 *)buf)[1]) mode |= 1; return kio_status_error((u32)KCALL(nt_pipe, U(KP_SET_STATE), h, U(mode))); }   /* Pipe */
    case 30: return kio_status_error((u32)KCALL(nt_port_assoc, h, ((const uptr *)buf)[0], ((const uptr *)buf)[1]));    /* Completion: port, key */
    case 41: return kio_status_error((u32)KCALL(nt_modes, h, U(*(const u32 *)buf)));                                 /* IoCompletionNotification */
    case 43: case 16: return 0;                                  /* IoPriorityHint, Mode */
    case 11: case 72: return 1;                                  /* Link: FAT has none (ERROR_INVALID_FUNCTION) */
    }
    return 87;
}
NTSTATUS WINAPI NtSetInformationFile(uptr h, IOSB *io, const void *buf, u32 len, u32 cls)
{
    u32 e = set_info(h, cls, buf, len);
    io->Information = 0;
    io->Status = e == 1 ? ST_BAD_DEVICE_REQ : e == 87 ? ST_INVALID_CLASS : e == 24 ? ST_LENGTH_MISMATCH : st_of(e);
    return (NTSTATUS)io->Status;
}
static NTSTATUS WINAPI NtQueryDirectoryFileEx(uptr h, uptr ev, void *apc, void *ctx, IOSB *io, void *buf, u32 len, u32 cls, u32 flags, USTR *mask)
{
    (void)apc; (void)ctx;
    char pat[260] = "";
    u32 used = 0;
    if (mask && mask->Length) { size_t n = utf16_to_utf8(mask->Buffer, mask->Length / 2, pat, sizeof pat - 1); pat[n < sizeof pat ? n : 0] = 0; }
    u32 e = list_dir(h, cls, buf, len, flags & 1, flags & 2, pat, &used);       /* SL_RESTART_SCAN, SL_RETURN_SINGLE_ENTRY */
    NTSTATUS st = e == 122 ? ST_BUFFER_OVERFLOW : e == 2 ? ST_NO_SUCH_FILE : e == 87 ? ST_INVALID_CLASS : st_of(e);
    io->Status = st; io->Information = used;
    if (ev) sys_event_op(ev, 0);
    return st;
}
static NTSTATUS WINAPI NtQueryDirectoryFile(uptr h, uptr ev, void *apc, void *ctx, IOSB *io, void *buf, u32 len, u32 cls, u8 single, USTR *mask, u8 restart)
{
    return NtQueryDirectoryFileEx(h, ev, apc, ctx, io, buf, len, cls, (restart ? 1 : 0) | (single ? 2 : 0), mask);
}
static NTSTATUS WINAPI NtQueryFullAttributesFile(OBJ_ATTR *a, void *out)
{
    char p[WF_PATH_MAX];
    int kind;
    f_info i;
    NTSTATUS st = nt_path(a, p, &kind);
    if (!st) st = kind ? 0xC0000034u : st_of(f_stat(p, &i));
    if (st) return st;
    u64 v[6] = { i.ctime, i.atime ? i.atime : i.mtime, i.mtime, i.mtime, (i.size + 4095) & ~4095ull, i.size };
    memcpy(out, v, 48);
    ((u64 *)out)[6] = i.attr;
    return 0;
}
static NTSTATUS WINAPI NtQueryAttributesFile(OBJ_ATTR *a, void *out)
{
    u64 v[7];
    NTSTATUS st = NtQueryFullAttributesFile(a, v);
    if (!st) { memcpy(out, v, 32); ((u64 *)out)[4] = (u32)v[6]; }
    return st;
}
static NTSTATUS WINAPI NtDeleteFile(OBJ_ATTR *a)
{
    char p[WF_PATH_MAX];
    int kind;
    NTSTATUS st = nt_path(a, p, &kind);
    return st ? st : k32f_DeleteFileA(p) ? 0 : st_of(TEB_LAST_ERROR(teb()));
}
static NTSTATUS WINAPI NtQueryVolumeInformationFile(uptr h, IOSB *io, void *buf, u32 len, u32 cls)
{
    u8 *o = buf;
    u32 need = 0;
    char p[WF_PATH_MAX];
    if (cls == 4) {                                              /* FileFsDeviceInformation: DeviceType, Characteristics */
        if (len < 8) return ST_LENGTH_MISMATCH;
        u32 pi[8];
        u32 type = is_con(h) ? 0x50 : KCALL(nt_wf_kind, h) ? 7 : KCALL(nt_pipe, U(KP_INFO), h, U(pi)) == 0 ? 0x11 : KCALL(nt_object, h) & 2 ? 0x15 : 0;
        if (!type) return ST_INVALID_HANDLE;
        ((u32 *)o)[0] = type; ((u32 *)o)[1] = type == 7 ? 0x20 : 0;
        io->Status = 0; io->Information = 8;
        return 0;
    }
    if (KCALL(nt_wf_path, h, U(p))) return ST_INVALID_HANDLE;
    wf_volinfo v;
    u32 e = (u32)KCALL(nt_wf_volume, U(p[0]), U(&v));
    if (e) return st_of(e);
    u32 cs = v.cluster_size ? v.cluster_size : 4096;
    switch (cls) {
    case 1: {                                                    /* Volume: creation time, serial, label */
        u32 n = (u32)utf8_to_utf16(v.label, strlen(v.label), NULL, 0) * 2;
        if (len < 18 + n) return ST_BUFFER_OVERFLOW;
        memset(o, 0, 18);
        *(u32 *)(o + 8) = v.serial; *(u32 *)(o + 12) = n;
        utf8_to_utf16(v.label, strlen(v.label), (wchar *)(o + 18), n / 2);
        need = 18 + n;
        break;
    }
    case 3: case 7: {                                            /* Size, FullSize */
        need = cls == 3 ? 24 : 32;
        if (len < need) return ST_LENGTH_MISMATCH;
        u64 t = v.total_bytes / cs, f = v.free_bytes / cs;
        ((u64 *)o)[0] = t; ((u64 *)o)[1] = f;
        if (cls == 7) ((u64 *)o)[2] = f;
        *(u32 *)(o + need - 8) = cs / 512; *(u32 *)(o + need - 4) = 512;
        break;
    }
    case 5: {                                                    /* Attribute: flags, longest name, file system */
        u32 n = (u32)strlen(v.fs_name) * 2;
        if (len < 12 + n) return ST_BUFFER_OVERFLOW;
        ((u32 *)o)[0] = 0x6 | (v.read_only ? 0x80000 : 0); ((u32 *)o)[1] = 255; ((u32 *)o)[2] = n;
        for (u32 k = 0; k < n / 2; k++) ((wchar *)(o + 12))[k] = (u8)v.fs_name[k];
        need = 12 + n;
        break;
    }
    case 11:                                                     /* SectorSize */
        if (len < 28) return ST_LENGTH_MISMATCH;
        memset(o, 0, 28);
        for (int k = 0; k < 4; k++) ((u32 *)o)[k] = 512;
        need = 28;
        break;
    default: return ST_INVALID_CLASS;
    }
    io->Status = 0; io->Information = need;
    return 0;
}

/* ---- pipes and devices --------------------------------------------------------------------- */
static NTSTATUS WINAPI NtCreateNamedPipeFile(uptr *h, u32 access, OBJ_ATTR *a, IOSB *io, u32 share, u32 disp, u32 opt, u32 type, u32 readmode, u32 nowait,
                                             u32 max, u32 in, u32 out, s64 *timeout)
{
    (void)access; (void)disp;
    char n[WF_PATH_MAX] = "";
    int kind = 1;
    NTSTATUS st = a && a->ObjectName && a->ObjectName->Length ? nt_path(a, n, &kind) : 0;
    if (st) return st;
    if (kind != 1) return 0xC0000033u;
    kio_pipe p = { .name = n[0] ? U(n) : 0, .open_mode = (share & 3) | (opt & (OPT_SYNC | OPT_SYNC_ALERT) ? 0 : 0x40000000u), .pipe_mode = (type & 1 ? 4 : 0) | (readmode & 1 ? 2 : 0) | (nowait & 1),
                   .max_instances = max, .out_size = out, .in_size = in, .timeout = timeout && *timeout < 0 ? (u32)(-*timeout / 10000) : 50 };
    /* share access is from the client's side: FILE_SHARE_READ = the client may read (outbound), WRITE = inbound */
    p.open_mode = (p.open_mode & ~3u) | (share & 2 ? 1 : 0) | (share & 1 ? 2 : 0);
    st = (NTSTATUS)KCALL(nt_pipe, U(KP_CREATE), U(&p));
    if (!st) { *h = (uptr)p.handle; if (a && (a->Attributes & 2)) kio_inherit(*h); }
    io->Status = st; io->Information = 2;
    return st;
}
static NTSTATUS WINAPI NtFsControlFile(uptr h, uptr ev, void *apc, void *ctx, IOSB *io, u32 code, void *in, u32 inlen, void *out, u32 outlen)
{
    (void)in; (void)inlen; (void)out; (void)outlen;
    if (code == 0x110008) {                                      /* FSCTL_PIPE_LISTEN */
        kio_req r = { .h = h, .event = ev, .apc = U(apc), .ctx = U(ctx), .iosb = U(io), .off = ~0ull, .op = KIO_LISTEN };
        return (NTSTATUS)sys_io(&r);
    }
    if (code == 0x110004) return (NTSTATUS)KCALL(nt_pipe, U(KP_DISCONNECT), h);
    return ST_BAD_DEVICE_REQ;
}
static NTSTATUS WINAPI NtDeviceIoControlFile(uptr h, uptr ev, void *apc, void *ctx, IOSB *io, u32 code, void *in, u32 inlen, void *out, u32 outlen)
{
    if (sizeof(uptr) == 8 && code == 0x12024 && in && out && inlen >= 32) {           /* IOCTL_AFD_POLL: on \\Device\\Afd, or on a socket */
        static u64 afd;
        if (KCALL(nt_sockobj, KA(SO_IS), h) == 1) {
            if (!afd) { u64 n = KCALL(nt_sockobj, KA(SO_AFD)), z = 0; if ((s64)n > 0 && !__atomic_compare_exchange_n(&afd, &z, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) sys_close(n); }
            if (ctx && !ev && !apc) return ST_BAD_DEVICE_REQ;     /* the answer would have to go to the socket's port */
            h = afd;
        }
        sock_req q = { .op = SQ_POLL, .name = U(in), .namelen = inlen, .bufs = U(out), .outlen = outlen };
        kio_req r = { .h = h, .event = ev, .apc = U(apc), .ctx = U(ctx), .iosb = U(io), .off = ~0ull, .buf = U(&q), .len = sizeof q, .op = KIO_SOCK };
        io->Status = 0x103;
        return (NTSTATUS)sys_io(&r);
    }
    return ST_BAD_DEVICE_REQ;
}

/* ---- completion ports ------------------------------------------------------------------------- */
static NTSTATUS WINAPI NtCreateIoCompletion(uptr *h, u32 access, OBJ_ATTR *a, u32 threads) { (void)access; (void)a; (void)threads; *h = KCALL(nt_port_create); return *h ? 0 : ST_NO_MEMORY; }
static NTSTATUS WINAPI NtSetIoCompletion(uptr h, uptr key, uptr ctx, u32 st, uptr info) { return (NTSTATUS)KCALL(nt_port_post, h, key, ctx, U(st), info); }
static u64 ms_of(const s64 *t) { return !t ? ~0ull : *t < 0 ? (u64)((-*t + 9999) / 10000) : *t > (s64)filetime_now() ? (u64)(*t - (s64)filetime_now()) / 10000 : 0; }
static NTSTATUS port_get(uptr h, kio_packet *out, u32 max, u32 *n, s64 *timeout, u8 alertable)
{
    *n = 0;
    NTSTATUS st = (NTSTATUS)KCALL(nt_port_get, h, U(out), U(max), ms_of(timeout), U(alertable), U(n));
    if (st == 0xC0) kio_run_apcs();
    return st;
}
typedef struct { uptr key, ctx, status, info; } IO_COMPLETION_INFO;                      /* (kio_packet in a 64-bit program) */
static NTSTATUS WINAPI NtRemoveIoCompletionEx(uptr h, IO_COMPLETION_INFO *out, u32 max, u32 *n, s64 *timeout, u8 alertable)
{
#ifdef __i386__
    kio_packet k[64];
    NTSTATUS st = port_get(h, k, max < 64 ? max : 64, n, timeout, alertable);
    for (u32 i = 0; i < *n; i++) out[i] = (IO_COMPLETION_INFO){ (uptr)k[i].key, (uptr)k[i].ctx, (uptr)k[i].status, (uptr)k[i].info };
    return st;
#else
    return port_get(h, (kio_packet *)out, max, n, timeout, alertable);
#endif
}
static NTSTATUS WINAPI NtRemoveIoCompletion(uptr h, uptr *key, uptr *ctx, IOSB *io, s64 *timeout)
{
    kio_packet k;
    u32 n;
    NTSTATUS st = port_get(h, &k, 1, &n, timeout, 0);
    if (!st) { *key = k.key; *ctx = k.ctx; io->Status = k.status; io->Information = k.info; }
    return st;
}

/* ---- sections ------------------------------------------------------------------------------------ */
static NTSTATUS WINAPI NtCreateSection(uptr *h, u32 access, OBJ_ATTR *a, s64 *size, u32 prot, u32 attr, uptr file)
{
    (void)access;
    char n[256] = "";
    if (a && a->ObjectName && a->ObjectName->Length) {
        char f[WF_PATH_MAX];
        if (to8(a->ObjectName->Buffer, a->ObjectName->Length / 2, f)) return ST_INVALID_PARAM;
        const char *b = strrchr(f, '\\');
        strncpy(n, b ? b + 1 : f, sizeof n - 1);
    }
    u64 got = 0;
    u32 e = (u32)KCALL(nt_section_create, file, U(prot | (attr & 0x01000000)), U(size ? *size : 0), U(n[0] ? n : NULL), U(&got));
    *h = (uptr)got;
    return e == 183 ? 0x40000000u : st_of(e);                   /* STATUS_OBJECT_NAME_EXISTS */
}
static NTSTATUS WINAPI NtMapViewOfSection(uptr sec, uptr p, uptr *base, uptr zero, uptr commit, s64 *off, uptr *size, u32 inherit, u32 type, u32 prot)
{
    (void)zero; (void)commit; (void)inherit; (void)type;
    if (p != ~(uptr)0) return ST_NOT_SUPPORTED;
    u32 x = prot & 0xF0, acc = (x ? 0x20 : 0) | ((prot & 0x44) ? 2 : (prot & 0x88) ? 1 : 4);
    u64 o = off ? (u64)*off & ~0xFFFFull : 0, n = size ? *size + (off ? (u64)*off - o : 0) : 0;
    u64 got = *base;
    u32 e = (u32)KCALL(nt_map_view, sec, U(acc), o, size && *size ? n : 0, U(&got));
    if (e) return st_of(e);
    *base = (uptr)got;
    u8 m[48];
    if (size && sys_vm_query(*base, m) != ~0ull) *size = (uptr)*(u64 *)(m + 24);
    if (off) *off = (s64)o;
    return 0;
}
static NTSTATUS WINAPI NtUnmapViewOfSection(uptr p, uptr at)
{
    if (p != ~(uptr)0) return ST_NOT_SUPPORTED;
    return KCALL(nt_unmap_view, at) ? 0xC0000019u : 0;                 /* STATUS_NOT_MAPPED_VIEW */
}

/* ---- objects, threads ------------------------------------------------------------------------------ */
static NTSTATUS WINAPI NtQueryObject(uptr h, u32 cls, void *buf, u32 len, u32 *ret)
{
    u64 k = is_con(h) ? 1ull | 6ull << 32 : KCALL(nt_object, h);
    if (!k) return ST_INVALID_HANDLE;
    static const wchar *const types[] = { L"", L"Event", L"Mutant", L"Semaphore", L"Process", L"Thread", L"File", L"Timer", L"IoCompletion" };
    if (cls == 0) {                                              /* ObjectBasicInformation */
        if (ret) *ret = 56;
        if (len < 56) return ST_LENGTH_MISMATCH;
        memset(buf, 0, 56);
        ((u32 *)buf)[1] = 0x1F01FF; ((u32 *)buf)[2] = 1; ((u32 *)buf)[3] = 1;
        return 0;
    }
    if (cls != 1 && cls != 2) return ST_INVALID_CLASS;
    wchar name[WF_PATH_MAX + 40];
    size_t n = 0;
    u32 t = (u32)(k >> 32);
    if (cls == 2) { const wchar *w = types[t < 9 ? t : 0]; while (w[n]) { name[n] = w[n]; n++; } }
    else {                                                        /* ObjectNameInformation: \Device\HarddiskVolume1\x */
        char p[WF_PATH_MAX], f[WF_PATH_MAX + 40];
        if (KCALL(nt_wf_path, h, U(p)) == 0) { fmt_snprintf(f, sizeof f, "\\Device\\HarddiskVolume%d%s", p[0] - 'C' + 1, p + 2); n = utf8_to_utf16(f, strlen(f), name, WF_PATH_MAX); }
    }
    u32 head = cls == 2 ? 104 : 16, need = head + (u32)(n ? n * 2 + 2 : 0);
    if (ret) *ret = need;
    if (len < need) return ST_LENGTH_MISMATCH;
    memset(buf, 0, need);
    USTR *u = buf;
    if (n) { u->Length = (u16)(n * 2); u->MaximumLength = (u16)(n * 2 + 2); u->Buffer = (wchar *)((u8 *)buf + head); memcpy(u->Buffer, name, n * 2); }
    return 0;
}
static NTSTATUS WINAPI NtAlertThreadByThreadId(uptr tid) { return (NTSTATUS)KCALL(nt_alert, U(0), tid); }
static NTSTATUS WINAPI NtWaitForAlertByThreadId(void *addr, s64 *timeout) { (void)addr; return (NTSTATUS)KCALL(nt_alert, U(1), U(0), ms_of(timeout)); }

/* Keyed events (old lock implementations): one rendezvous per key, on the futex. */
static struct { ulock_t l; u64 key; volatile u32 waiting, given; } keyed[64];
static u32 keyed_slot(u64 key) { return (u32)((key >> 2) * 0x9E3779B1u) >> 26; }
static NTSTATUS WINAPI NtCreateKeyedEvent(uptr *h, u32 access, OBJ_ATTR *a, u32 flags) { (void)access; (void)a; (void)flags; *h = sys_create_event(0, 0); return *h ? 0 : ST_NO_MEMORY; }
static NTSTATUS WINAPI NtWaitForKeyedEvent(uptr h, uptr key, u8 alertable, s64 *timeout)
{
    (void)h; (void)alertable;
    u32 s = keyed_slot(key);
    u64 ms = ms_of(timeout), end = ms == ~0ull ? 0 : tick_ms() + ms;
    __atomic_add_fetch(&keyed[s].waiting, 1, __ATOMIC_SEQ_CST);
    for (;;) {
        u32 g = keyed[s].given;
        while (g) if (__atomic_compare_exchange_n(&keyed[s].given, &g, g - 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { __atomic_sub_fetch(&keyed[s].waiting, 1, __ATOMIC_SEQ_CST); return 0; }
        u64 left = !end ? 0xFFFFFFFFu : end > tick_ms() ? end - tick_ms() : 0;
        if (!left) { __atomic_sub_fetch(&keyed[s].waiting, 1, __ATOMIC_SEQ_CST); return 0x102; }
        sys_futex_wait(&keyed[s].given, 0, 4, left);
    }
}
static NTSTATUS WINAPI NtReleaseKeyedEvent(uptr h, uptr key, u8 alertable, s64 *timeout)
{
    (void)h; (void)alertable; (void)timeout;
    u32 s = keyed_slot(key);
    __atomic_add_fetch(&keyed[s].given, 1, __ATOMIC_SEQ_CST);
    sys_futex_wake(&keyed[s].given, 1);
    return 0;
}
/* DOS path -> \??\C:\x (RtlFreeUnicodeString frees it) */
static u8 WINAPI RtlDosPathNameToNtPathName_U(const wchar *dos, USTR *nt, wchar **part, void *rel)
{
    char p[WF_PATH_MAX], f[WF_PATH_MAX + 8] = "\\??\\";
    if (!dos || to8(dos, wcslen(dos), p)) return 0;
    if (!strncmp(p, "\\\\?\\", 4) || !strncmp(p, "\\\\.\\", 4)) strcpy(f + 4, p + 4);
    else if (!k32f_GetFullPathNameA(p, WF_PATH_MAX, f + 4, NULL)) return 0;
    size_t n = utf8_to_utf16(f, strlen(f), NULL, 0);
    nt->Buffer = proc_alloc((n + 1) * 2);
    if (!nt->Buffer) return 0;
    utf8_to_utf16(f, strlen(f), nt->Buffer, n);
    nt->Buffer[n] = 0;
    nt->Length = (u16)(n * 2); nt->MaximumLength = (u16)(n * 2 + 2);
    if (part) { *part = NULL; for (size_t i = 0; i < n; i++) if (nt->Buffer[i] == '\\' && nt->Buffer[i + 1]) *part = nt->Buffer + i + 1; }
    if (rel) memset(rel, 0, 32);
    return 1;
}
static NTSTATUS WINAPI RtlDosPathNameToNtPathName_U_WithStatus(const wchar *d, USTR *n, wchar **p, void *r) { return RtlDosPathNameToNtPathName_U(d, n, p, r) ? 0 : 0xC0000033u; }
static NTSTATUS WINAPI RtlGetFullPathName_UEx(const wchar *name, u32 size, wchar *buf, wchar **part, u32 *need)
{
    u32 n = k32f_GetFullPathNameW(name, size / 2, buf, part);
    if (need) *need = n * 2;
    return n ? 0 : 0xC0000033u;
}

/* ==== kernel32 =========================================================================================== */
/* FILE_INFO_BY_HANDLE_CLASS -> FILE_INFORMATION_CLASS; most structures are the same */
static BOOL WINAPI GetFileInformationByHandleEx(HANDLE h, u32 cls, void *buf, DWORD len)
{
    static const u8 nt[] = { 4, 5, 9, 0, 0, 0, 0, 54, 0, 35, 37, 37, 0, 0, 2, 2, 0, 0, 59, 60, 60 };     /* 7 stream, 8 compression ... */
    u32 used, e;
    if (is_con(U(h))) return fail(1);
    switch (cls) {
    case 10: case 11: case 14: case 15: case 19: case 20:        /* a folder's entries (11, 15, 20: from the start) */
        e = list_dir(U(h), nt[cls], buf, len, cls == 11 || cls == 15 || cls == 20, 0, NULL, &used);
        return e ? fail(e == 2 ? 18 : e) : TRUE;
    case 7: {                                                    /* FileStreamInfo: the one unnamed stream */
        f_info i;
        if ((e = f_fstat(h, &i))) return fail(e);
        if (i.attr & 0x10) return fail(38);
        if (len < 24 + 14) return fail(234);
        memset(buf, 0, 24);
        ((u32 *)buf)[1] = 14; ((u64 *)buf)[1] = i.size; ((u64 *)buf)[2] = (i.size + 4095) & ~4095ull;
        memcpy((u8 *)buf + 24, L"::$DATA", 14);
        return TRUE;
    }
    case 8: {                                                    /* FileCompressionInfo */
        f_info i;
        if ((e = f_fstat(h, &i))) return fail(e);
        if (len < 16) return fail(24);
        memset(buf, 0, 16);
        *(u64 *)buf = i.size;
        return TRUE;
    }
    case 13: return fail(87);                                    /* FileRemoteProtocolInfo: a local file */
    case 16: {                                                   /* FileStorageInfo */
        if (len < 28) return fail(24);
        memset(buf, 0, 28);
        for (int k = 0; k < 4; k++) ((u32 *)buf)[k] = 512;
        return TRUE;
    }
    case 17: { u32 z = 0; if (len < 4) return fail(24); memcpy(buf, &z, 4); return TRUE; }      /* FileAlignmentInfo */
    case 21: return fail(50);                                    /* FileCaseSensitiveInfo */
    }
    if (cls >= sizeof nt || !nt[cls]) return fail(87);
    IOSB io;
    NTSTATUS st = NtQueryInformationFile(U(h), &io, buf, len, nt[cls]);
    return st ? fail(st == ST_BAD_DEVICE_REQ ? 1 : err_of(st)) : TRUE;
}
static BOOL WINAPI SetFileInformationByHandle(HANDLE h, u32 cls, const void *buf, DWORD len)
{
    static const u8 nt[] = { 4, 0, 0, 10, 13, 19, 20, 0, 0, 0, 0, 0, 43, 0, 0, 0, 0, 0, 0, 0, 0, 64, 65 };
    u32 k = cls == 21 ? 64 : cls == 22 ? 65 : cls < sizeof nt ? nt[cls] : 0;       /* FileDispositionInfoEx, FileRenameInfoEx */
    if (!k) return fail(87);
    u32 e = set_info(U(h), k, buf, len);
    return e ? fail(e) : TRUE;
}
static HANDLE WINAPI CreateFile2(const wchar *name, u32 access, u32 share, u32 disp, const void *ext)
{
    const u32 *x = ext;                                          /* CREATEFILE2_EXTENDED_PARAMETERS: size, attributes, flags, qos, sa, template */
    return k32f_CreateFileW(name, access, share, x ? *(void **)(x + 4) : NULL, disp, x ? x[1] | x[2] : 0x80, NULL);
}
static BOOL WINAPI CopyFileExW(const wchar *from, const wchar *to, void *progress, void *data, BOOL *cancel, DWORD flags)
{
    (void)progress; (void)data;
    if (cancel && *cancel) return fail(1235);
    return k32f_CopyFileW(from, to, flags & 1);                  /* COPY_FILE_FAIL_IF_EXISTS */
}
static long WINAPI CopyFile2(const wchar *from, const wchar *to, const u32 *ext)
{
    if (k32f_CopyFileW(from, to, ext ? ext[1] & 1 : 0)) return 0;
    return (long)(0x80070000u | TEB_LAST_ERROR(teb()));
}
static BOOL WINAPI MoveFileWithProgressW(const wchar *a, const wchar *b, void *p, void *d, DWORD flags) { (void)p; (void)d; return k32f_MoveFileExW(a, b, flags); }
static BOOL WINAPI ReplaceFileW(const wchar *old, const wchar *new_, const wchar *backup, DWORD flags, void *a, void *b)
{
    (void)flags; (void)a; (void)b;
    if (k32f_GetFileAttributesW(old) == 0xFFFFFFFFu) return fail(2);
    if (backup && !k32f_MoveFileExW(old, backup, 1)) return fail(1175);          /* ERROR_UNABLE_TO_REMOVE_REPLACED */
    if (!k32f_MoveFileExW(new_, old, 1)) { if (backup) k32f_MoveFileExW(backup, old, 1); return fail(1176); }
    return TRUE;
}
static BOOL WINAPI CreateHardLinkW(const wchar *n, const wchar *e, void *sa) { (void)n; (void)e; (void)sa; return fail(1); }      /* as on FAT and exFAT */
static BOOL WINAPI CreateHardLinkA(const char *n, const char *e, void *sa) { (void)n; (void)e; (void)sa; return fail(1); }
static u8 WINAPI CreateSymbolicLinkW(const wchar *n, const wchar *t, DWORD f) { (void)n; (void)t; (void)f; set_err(1); return 0; }
static BOOL WINAPI DeviceIoControl(HANDLE h, DWORD code, void *in, DWORD nin, void *out, DWORD nout, DWORD *got, void *ovl)
{
    (void)in; (void)nin; (void)out; (void)nout; (void)ovl;
    if (got) *got = 0;
    if (!is_con(U(h)) && !KCALL(nt_object, U(h))) return fail(6);
    if (code == 0x900A8) return fail(4390);                      /* FSCTL_GET_REPARSE_POINT: ERROR_NOT_A_REPARSE_POINT */
    return fail(1);                                              /* ERROR_INVALID_FUNCTION */
}
static u32 put_w(const char *s, wchar *out, u32 size)            /* length, or the size needed */
{
    u32 n = (u32)utf8_to_utf16(s, strlen(s), NULL, 0);
    if (!out || n + 1 > size) return n + 1;
    utf8_to_utf16(s, strlen(s), out, n);
    out[n] = 0;
    return n;
}
static u32 put_a(const char *s, char *out, u32 size)
{
    u32 n = (u32)strlen(s);
    if (!out || n + 1 > size) return n + 1;
    memcpy(out, s, n + 1);
    return n;
}
#define SYS_DIR "C:\\PORTALS\\SYSTEM"
#define WIN_DIR "C:\\PORTALS"
static u32 WINAPI GetSystemDirectoryW(wchar *b, u32 n) { return put_w(SYS_DIR, b, n); }
static u32 WINAPI GetSystemDirectoryA(char *b, u32 n) { return put_a(SYS_DIR, b, n); }
static u32 WINAPI GetWindowsDirectoryW(wchar *b, u32 n) { return put_w(WIN_DIR, b, n); }
static u32 WINAPI GetWindowsDirectoryA(char *b, u32 n) { return put_a(WIN_DIR, b, n); }
#define WOW_DIR "C:\\PORTALS\\SYSWOW64"
static u32 WINAPI GetSystemWow64DirectoryW(wchar *b, u32 n) { return put_w(WOW_DIR, b, n); }
static u32 WINAPI GetSystemWow64DirectoryA(char *b, u32 n) { return put_a(WOW_DIR, b, n); }
static u32 WINAPI GetSystemWow64Directory2W(wchar *b, u32 n, u16 machine) { if (machine != 0 && machine != 0x14C) { set_err(87); return 0; } return put_w(WOW_DIR, b, n); }
static u32 WINAPI GetSystemWow64Directory2A(char *b, u32 n, u16 machine) { if (machine != 0 && machine != 0x14C) { set_err(87); return 0; } return put_a(WOW_DIR, b, n); }
/* 32-bit programs: C:\PORTALS\SYSTEM as it is, for this thread (src/wow.c) */
USER_SYSCALL(nt_wow_raw, 0x1F16);
static int WINAPI Wow64DisableWow64FsRedirection(void **old)
{
    if (sizeof(void *) == 8) { set_err(1); return 0; }        /* ERROR_INVALID_FUNCTION */
    if (!old) { set_err(87); return 0; }
    *old = (void *)(uptr)KCALL(nt_wow_raw, U(1));
    return 1;
}
static int WINAPI Wow64RevertWow64FsRedirection(void *old) { if (sizeof(void *) == 8) { set_err(1); return 0; } KCALL(nt_wow_raw, U((uptr)old != 0)); return 1; }
static u8 WINAPI Wow64EnableWow64FsRedirection(u8 on) { if (sizeof(void *) == 8) { set_err(1); return 0; } KCALL(nt_wow_raw, U(on == 0)); return 1; }
static u16 WINAPI Wow64SetThreadDefaultGuestMachine(u16 m) { (void)m; return 0x14C; }
static s32 WINAPI IsWow64GuestMachineSupported(u16 m, int *yes) { if (!yes) return (s32)0x80070057; *yes = m == 0x14C; return 0; }
static BOOL WINAPI NeedCurrentDirectoryForExePathW(const wchar *e) { (void)e; return TRUE; }
static BOOL WINAPI NeedCurrentDirectoryForExePathA(const char *e) { (void)e; return TRUE; }
static BOOL WINAPI GetBinaryTypeW(const wchar *name, DWORD *type)
{
    HANDLE h = k32f_CreateFileW(name, 0x80000000u, 7, NULL, 3, 0, NULL);
    u8 b[0x400];
    u32 got = 0;
    if (h == INVALID) return FALSE;
    k32f_ReadFile(h, b, sizeof b, &got, NULL);
    sys_close(U(h));
    u32 pe = got >= 0x40 && b[0] == 'M' && b[1] == 'Z' ? *(u32 *)(b + 0x3C) : ~0u;
    if (pe > got - 8 || got < 8 || memcmp(b + pe, "PE\0\0", 4)) return fail(193);
    u16 m = *(u16 *)(b + pe + 4);
    if (m != 0x8664 && m != 0x14C) return fail(193);
    *type = m == 0x8664 ? 6 : 0;                                 /* SCS_64BIT_BINARY, SCS_32BIT_BINARY */
    return TRUE;
}
static DWORD WINAPI QueryDosDeviceW(const wchar *dev, wchar *out, DWORD n)
{
    char d[64], r[64];
    u32 m = (u32)KCALL(nt_wf_drives);
    if (!dev) {                                                  /* all names */
        u32 o = 0;
        for (int i = 0; i < 26; i++) if (m & (1u << i)) { if (o + 4 > n) { set_err(122); return 0; } out[o++] = (wchar)('A' + i); out[o++] = ':'; out[o++] = 0; }
        if (o < n) out[o++] = 0;
        return o;
    }
    size_t k = utf16_to_utf8(dev, wcslen(dev), d, 63);
    d[k < 64 ? k : 63] = 0;
    int l = (d[0] | 32) - 'a';
    if (l < 0 || l > 25 || d[1] != ':' || d[2] || !(m & (1u << l))) { set_err(2); return 0; }
    fmt_snprintf(r, sizeof r, "\\Device\\HarddiskVolume%d", l - 1);
    u32 w = put_w(r, out, n);
    if (w >= n) { set_err(122); return 0; }
    if (w + 2 <= n) out[w + 1] = 0;
    return w + 2;
}
static BOOL WINAPI GetVolumePathNameW(const wchar *name, wchar *out, DWORD n)
{
    wchar f[WF_PATH_MAX];
    if (!k32f_GetFullPathNameW(name, WF_PATH_MAX, f, NULL)) return FALSE;
    u32 p = f[0] == '\\' && f[1] == '\\' && f[2] == '?' ? 4 : 0;
    if (n < 4) return fail(206);
    out[0] = f[p]; out[1] = ':'; out[2] = '\\'; out[3] = 0;
    return TRUE;
}
static BOOL WINAPI GetVolumePathNamesForVolumeNameW(const wchar *vol, wchar *out, DWORD n, DWORD *need)
{
    if (need) *need = 5;
    if (n < 5) return fail(234);
    u32 l = 2;
    if (vol && wcslen(vol) > 19) l = (u32)(vol[18] >= 'a' ? vol[18] - 'a' + 10 : vol[18] - '0');     /* the last digit of the first group: see below */
    out[0] = (wchar)('A' + l); out[1] = ':'; out[2] = '\\'; out[3] = 0; out[4] = 0;
    return TRUE;
}
static BOOL WINAPI GetVolumeNameForVolumeMountPointW(const wchar *mp, wchar *out, DWORD n)
{
    char r[64];
    int l = mp ? (mp[0] | 32) - 'a' : -1;
    wf_volinfo v;
    if (l < 0 || l > 25 || KCALL(nt_wf_volume, U('A' + l), U(&v))) return fail(2);
    fmt_snprintf(r, sizeof r, "\\\\?\\Volume{%07x%x-0000-0000-0000-0000%08x}\\", 0x506F727, l & 15, v.serial);
    return put_w(r, out, n) >= n ? fail(206) : TRUE;
}
static DWORD WINAPI GetFinalPathNameByHandleA(HANDLE h, char *buf, DWORD n, DWORD flags)
{
    wchar w[WF_PATH_MAX];
    char a[WF_PATH_MAX + 8];
    DWORD k = k32f_GetFinalPathNameByHandleW(h, w, WF_PATH_MAX, flags);
    if (!k) return 0;
    a[utf16_to_utf8(w, k, a, sizeof a - 1)] = 0;
    return put_a(a, buf, n);
}
static DWORD WINAPI GetCompressedFileSizeW(const wchar *name, DWORD *hi)
{
    char p[WF_PATH_MAX];
    f_info i;
    u32 e = to8(name, wcslen(name), p);
    if (!e) e = f_stat(p, &i);
    if (e) { set_err(e); return 0xFFFFFFFFu; }
    if (hi) *hi = (u32)(i.size >> 32);
    set_err(0);
    return (u32)i.size;
}
static DWORD WINAPI GetLongPathNameA(const char *s, char *out, DWORD n)
{
    f_info i;
    u32 e = s ? f_stat(s, &i) : 87;
    if (e) { set_err(e); return 0; }
    return put_a(s, out, n);
}
/* The one stream of a file */
typedef struct { s64 size; wchar name[296]; } STREAM_DATA;
static HANDLE WINAPI FindFirstStreamW(const wchar *name, u32 level, void *data, DWORD flags)
{
    (void)level; (void)flags;
    char p[WF_PATH_MAX];
    f_info i;
    u32 e = to8(name, wcslen(name), p);
    if (!e) e = f_stat(p, &i);
    if (!e && (i.attr & 0x10)) e = 38;                           /* ERROR_HANDLE_EOF: a folder has none */
    if (e) { set_err(e); return INVALID; }
    STREAM_DATA *d = data;
    d->size = (s64)i.size;
    memcpy(d->name, L"::$DATA", 16);
    return (HANDLE)sys_create_event(1, 0);                       /* something for FindClose */
}
static BOOL WINAPI FindNextStreamW(HANDLE h, void *data) { (void)h; (void)data; return fail(38); }

#define E(f) { #f, (void *)f }
#define Z(f) { "Nt" #f, (void *)Nt##f }, { "Zw" #f, (void *)Nt##f }
static const export_t ntfile_nt[] = {
    Z(CreateFile), Z(OpenFile), Z(ReadFile), Z(WriteFile), Z(QueryInformationFile), Z(SetInformationFile), Z(QueryDirectoryFile),
    Z(QueryDirectoryFileEx), Z(QueryVolumeInformationFile), Z(QueryAttributesFile), Z(QueryFullAttributesFile), Z(DeleteFile),
    Z(FlushBuffersFile), Z(LockFile), Z(UnlockFile), Z(CancelIoFile), Z(CancelIoFileEx), Z(CreateNamedPipeFile), Z(FsControlFile), Z(DeviceIoControlFile),
    Z(CreateIoCompletion), Z(SetIoCompletion), Z(RemoveIoCompletion), Z(RemoveIoCompletionEx), Z(CreateSection), Z(MapViewOfSection),
    Z(UnmapViewOfSection), Z(QueryObject), Z(AlertThreadByThreadId), Z(WaitForAlertByThreadId), Z(CreateKeyedEvent), Z(WaitForKeyedEvent),
    Z(ReleaseKeyedEvent), E(RtlDosPathNameToNtPathName_U), E(RtlDosPathNameToNtPathName_U_WithStatus), E(RtlGetFullPathName_UEx),
    { NULL, NULL }
};
USER_DLL(ntfile_ntdll, "ntdll.dll", ntfile_nt);
static const export_t ntfile_k32[] = {
    E(GetFileInformationByHandleEx), E(SetFileInformationByHandle), E(CreateFile2), E(CopyFileExW), E(CopyFile2), E(MoveFileWithProgressW),
    E(ReplaceFileW), E(CreateHardLinkA), E(CreateHardLinkW), E(CreateSymbolicLinkW), E(DeviceIoControl), E(GetSystemDirectoryA),
    E(GetSystemDirectoryW), E(GetWindowsDirectoryA), E(GetWindowsDirectoryW), { "GetSystemWindowsDirectoryW", (void *)GetWindowsDirectoryW },
    { "GetSystemWindowsDirectoryA", (void *)GetWindowsDirectoryA }, E(GetSystemWow64DirectoryW), E(GetSystemWow64DirectoryA), E(GetSystemWow64Directory2W), E(GetSystemWow64Directory2A), E(Wow64DisableWow64FsRedirection),
    E(Wow64RevertWow64FsRedirection), E(Wow64EnableWow64FsRedirection), E(Wow64SetThreadDefaultGuestMachine), E(IsWow64GuestMachineSupported), E(NeedCurrentDirectoryForExePathA),
    E(NeedCurrentDirectoryForExePathW), E(GetBinaryTypeW), E(QueryDosDeviceW), E(GetVolumePathNameW), E(GetVolumePathNamesForVolumeNameW),
    E(GetVolumeNameForVolumeMountPointW), E(GetFinalPathNameByHandleA), E(GetCompressedFileSizeW), E(GetLongPathNameA),
    { "GetShortPathNameA", (void *)GetLongPathNameA }, E(FindFirstStreamW), E(FindNextStreamW),
    { NULL, NULL }
};
USER_DLL(ntfile_kernel32, "kernel32.dll", ntfile_k32);
