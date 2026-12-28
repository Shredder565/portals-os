/*
 * files.c - the Win32 file API of portals.dll (kernel32's CreateFileW,
 * ReadFile, FindFirstFileW, GetFullPathNameW, ...), on the kernel's file
 * system calls 0x1900..0x19FF (fs/win32/files_abi.h; kernel half in
 * fs/win32/files_sys.c).
 *
 * Strings: W functions convert UTF-16 <-> UTF-8 here; A functions pass
 * their strings straight through (the ANSI code page of Portals is UTF-8,
 * GetACP() = 65001). File handles are kernel handles (CloseHandle,
 * DuplicateHandle and WaitForSingleObject in kernel32.c work on them); the
 * console handles from GetStdHandle (0x100, 0x104, 0x108) are not, and
 * ReadFile/WriteFile send them to the console as before. The current
 * directory is kept by the kernel per process and inherited by children.
 *
 * Also here (their own kernel32 table at the end): folder change notices
 * (ReadDirectoryChangesW - synchronous or with an OVERLAPPED and its event,
 * FindFirst/Next/CloseChangeNotification; GetOverlappedResult, CancelIo: kio.c),
 * and memory-mapped files (CreateFileMapping, OpenFileMapping, MapViewOfFile
 * (Ex), UnmapViewOfFile, FlushViewOfFile; kernel: fs/win32/section.c).
 */
#include "files.h"
#include "../../fs/win32/files_abi.h"
#include "kio.h"

const char *kio_pipe_name(const char *p);                    /* kio.c */
u32 kio_pipe_open(const char *name, u32 access, u32 flags, u64 *h);
int kio_is_pipe(u64 h);
u32 kio_pipe_flush(u64 h);

typedef int BOOL;
typedef u32 DWORD;
typedef khandle HANDLE;
#define TRUE 1
#define FALSE 0
#define INVALID_HANDLE F_INVALID_HANDLE
#define H_STDIN  ((HANDLE)0x100)
#define H_STDOUT ((HANDLE)0x104)
#define H_STDERR ((HANDLE)0x108)

#define ERROR_FILE_NOT_FOUND      2
#define ERROR_PATH_NOT_FOUND      3
#define ERROR_ACCESS_DENIED       5
#define ERROR_INVALID_HANDLE      6
#define ERROR_NOT_ENOUGH_MEMORY   8
#define ERROR_INVALID_DRIVE       15
#define ERROR_NO_MORE_FILES       18
#define ERROR_HANDLE_EOF          38
#define ERROR_FILE_EXISTS         80
#define ERROR_INVALID_PARAMETER   87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_INVALID_NAME        123
#define ERROR_ALREADY_EXISTS      183
#define ERROR_FILENAME_EXCED_RANGE 206
#define INVALID_FILE_ATTRIBUTES   0xFFFFFFFFu
#define INVALID_SET_FILE_POINTER  0xFFFFFFFFu

/* the system calls (numbers: files_abi.h) */
USER_SYSCALL(wf_open, 0x1900);
USER_SYSCALL(k_sockobj, 0x1840);
USER_SYSCALL(wf_read, 0x1901);
USER_SYSCALL(wf_write, 0x1902);
USER_SYSCALL(wf_seek, 0x1903);
USER_SYSCALL(wf_set_eof, 0x1904);
USER_SYSCALL(wf_flush, 0x1905);
USER_SYSCALL(wf_fstat, 0x1906);
USER_SYSCALL(wf_stat, 0x1907);
USER_SYSCALL(wf_set_attr, 0x1908);
USER_SYSCALL(wf_set_times, 0x1909);
USER_SYSCALL(wf_find_first, 0x190A);
USER_SYSCALL(wf_find_next, 0x190B);
USER_SYSCALL(wf_mkdir, 0x190C);
USER_SYSCALL(wf_rmdir, 0x190D);
USER_SYSCALL(wf_delete, 0x190E);
USER_SYSCALL(wf_rename, 0x190F);
USER_SYSCALL(wf_copy, 0x1910);
USER_SYSCALL(wf_full_path, 0x1911);
USER_SYSCALL(wf_get_cwd, 0x1912);
USER_SYSCALL(wf_set_cwd, 0x1913);
USER_SYSCALL(wf_drives, 0x1914);
USER_SYSCALL(wf_volume, 0x1915);
USER_SYSCALL(wf_handle_kind, 0x1916);
USER_SYSCALL(wf_get_path, 0x1917);
USER_SYSCALL(wf_watch_read, 0x1918);
USER_SYSCALL(wf_watch_async, 0x1919);
USER_SYSCALL(wf_watch_cancel, 0x191A);
USER_SYSCALL(wf_change_first, 0x191B);
USER_SYSCALL(wf_change_next, 0x191C);
USER_SYSCALL(wf_lock, 0x191F);
USER_SYSCALL(wf_section_create, 0x1920);
USER_SYSCALL(wf_section_open, 0x1921);
USER_SYSCALL(wf_map_view, 0x1922);
USER_SYSCALL(wf_unmap_view, 0x1923);
USER_SYSCALL(wf_flush_view, 0x1924);
USER_SYSCALL(k_null_device, 0x1F15);
USER_SYSCALL(k_object_kind, 0x1F12);

_Static_assert(sizeof(f_info) == sizeof(wf_info), "f_info = wf_info");

void f_set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static BOOL fail(u32 e) { f_set_err(e); return FALSE; }
static BOOL result(u64 e) { if (e) return fail((u32)e); return TRUE; }

int f_is_console(HANDLE h) { return h == H_STDIN || h == H_STDOUT || h == H_STDERR || h == (HANDLE)0x10C; }

/* UTF-16 -> UTF-8 path (out: WF_PATH_MAX bytes). */
static u32 to8(const wchar *w, char *out)
{
    if (!w) return ERROR_INVALID_PARAMETER;
    size_t n = wcslen(w);
    if (utf16_to_utf8(w, n, NULL, 0) >= WF_PATH_MAX) return ERROR_FILENAME_EXCED_RANGE;
    size_t k = utf16_to_utf8(w, n, out, WF_PATH_MAX - 1);
    out[k] = 0;
    return 0;
}
/* UTF-8 -> UTF-16 into a buffer of `size` units: the length, or (size too
 * small) the size needed including the 0, like GetCurrentDirectoryW. */
static u32 to16(const char *s, wchar *out, u32 size)
{
    size_t n = strlen(s), need = utf8_to_utf16(s, n, NULL, 0);
    if (!out || need + 1 > size) return (u32)need + 1;
    utf8_to_utf16(s, n, out, size);
    out[need] = 0;
    return (u32)need;
}
static u32 to8_out(const char *s, char *out, u32 size)
{
    u32 n = (u32)strlen(s);
    if (!out || n + 1 > size) return n + 1;
    memcpy(out, s, n + 1);
    return n;
}

u32 f_stat(const char *path, f_info *out) { return (u32)KCALL(wf_stat, U(path), U(out)); }
u32 f_fstat(HANDLE h, f_info *out) { return (u32)KCALL(wf_fstat, U(h), U(out)); }
u32 f_find_first(const char *pattern, f_info *out, HANDLE *h) { u64 w = 0; u32 e = (u32)KCALL(wf_find_first, U(pattern), U(out), U(&w)); *h = (HANDLE)w; return e; }
u32 f_find_next(HANDLE h, f_info *out) { return (u32)KCALL(wf_find_next, U(h), U(out)); }

static void put64(void *p, u64 v) { memcpy(p, &v, 8); }

/* ==== CreateFile =========================================================== */
#define GENERIC_READ    0x80000000u
#define GENERIC_WRITE   0x40000000u
#define GENERIC_EXECUTE 0x20000000u
#define GENERIC_ALL     0x10000000u
#define MAXIMUM_ALLOWED 0x02000000u
#define DELETE_         0x00010000u

static u32 map_access(u32 a)
{
    u32 r = 0;
    if (a & (GENERIC_READ | GENERIC_EXECUTE | 0x1 | 0x20)) r |= WF_A_READ;          /* FILE_READ_DATA, FILE_EXECUTE */
    if (a & (GENERIC_WRITE | 0x2)) r |= WF_A_WRITE;                                  /* FILE_WRITE_DATA */
    if (a & 0x4) r |= WF_A_APPEND;                                                   /* FILE_APPEND_DATA */
    if (a & (GENERIC_ALL | MAXIMUM_ALLOWED)) r |= WF_A_READ | WF_A_WRITE;
    if (a & (GENERIC_ALL | DELETE_)) r |= WF_A_DELETE;
    return r;
}

static HANDLE create_file_a_(const char *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags, HANDLE tmpl)
{
    (void)sa; (void)tmpl;
    if (!name) { fail(ERROR_INVALID_PARAMETER); return INVALID_HANDLE; }
    if (!stricmp_(name, "CONOUT$")) return H_STDOUT;
    if (!stricmp_(name, "CONIN$")) return H_STDIN;
    {                                                        /* devices: "NUL", "\\\\.\\NUL", "CON" */
        const char *d = !strncmp(name, "\\\\.\\", 4) || !strncmp(name, "\\\\?\\", 4) ? name + 4 : name;
        if (!stricmp_(d, "NUL") || !stricmp_(d, "NUL:")) { u64 nh = KCALL(k_null_device); f_set_err(nh ? 0 : 8); return nh ? (HANDLE)nh : INVALID_HANDLE; }
        if (!stricmp_(d, "CON") || !stricmp_(d, "CON:")) return access & 0x40000000u ? H_STDOUT : H_STDIN;
        if (!stricmp_(d, "CONOUT$")) return H_STDOUT;
        if (!stricmp_(d, "CONIN$")) return H_STDIN;
    }
    if (disp < 1 || disp > 5) { fail(ERROR_INVALID_PARAMETER); return INVALID_HANDLE; }
    u64 h = 0;
    const char *pn = kio_pipe_name(name);
    if (pn) {                                                /* a named pipe */
        u32 a = map_access(access), pe = kio_pipe_open(pn, (a & WF_A_READ ? 1 : 0) | (a & (WF_A_WRITE | WF_A_APPEND) ? 2 : 0), flags, &h);
        if (pe) { fail(pe); return INVALID_HANDLE; }
        f_set_err(0);
        return (HANDLE)h;
    }
    u64 e = KCALL(wf_open, U(name), U(map_access(access)), U(share & 7), U(disp), U(flags), U(&h));
    if (e && e != ERROR_ALREADY_EXISTS) { fail((u32)e); return INVALID_HANDLE; }
    f_set_err((u32)e);                                       /* 0, or 183 for an existing file (OPEN/CREATE_ALWAYS) */
    return (HANDLE)h;
}
/* lpSecurityAttributes: the descriptor goes to the kernel for the object this call creates (security.c) */
int  se_sa_push(const void *sa);
void se_sa_pop(void);
HANDLE WINAPI k32f_CreateFileA(const char *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags, HANDLE tmpl)
{
    int pushed = se_sa_push(sa);
    HANDLE h = create_file_a_(name, access, share, sa, disp, flags, tmpl);
    if (pushed) se_sa_pop();
    if (h != INVALID_HANDLE && !f_is_console(h) && sa_inherits(sa)) kio_inherit(U(h));
    return h;
}

HANDLE WINAPI k32f_CreateFileW(const wchar *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags, HANDLE tmpl)
{
    char p[WF_PATH_MAX];
    u32 e = to8(name, p);
    if (e) { fail(e); return INVALID_HANDLE; }
    return k32f_CreateFileA(p, access, share, sa, disp, flags, tmpl);
}

/* ==== reading and writing ================================================== */
typedef struct { uptr Internal, InternalHigh; u32 Offset, OffsetHigh; HANDLE hEvent; } OVERLAPPED;
BOOL kio_rw(HANDLE h, void *buf, u32 n, u32 *done, void *ovl, int write, void *fn);        /* kio.c: files, pipes */

static void ovl_done(OVERLAPPED *o, u32 status, u32 n)       /* the console: done at once */
{
    if (!o) return;
    o->Internal = status; o->InternalHigh = n;
    if (o->hEvent) sys_event_op(U(o->hEvent) & ~1ull, 0);  /* SetEvent */
}

BOOL WINAPI k32f_ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, void *ovl)
{
    if (got) *got = 0;
    if (h == H_STDIN) {
        int k = k32_read_stdin(buf, (int)n);
        if (got) *got = (DWORD)k;
        ovl_done(ovl, 0, (u32)k);
        return TRUE;
    }
    if (f_is_console(h)) return fail(ERROR_ACCESS_DENIED);
    return kio_rw(h, buf, n, got, ovl, 0, NULL);
}

BOOL WINAPI k32f_WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *ovl)
{
    if (written) *written = 0;
    if (h == H_STDOUT || h == H_STDERR || h == (HANDLE)0x10C) {
        proc_flush_stdout();
        sys_write(h == H_STDERR ? 2 : 1, buf, n);
        if (written) *written = n;
        ovl_done(ovl, 0, n);
        return TRUE;
    }
    if (h == H_STDIN) return fail(ERROR_ACCESS_DENIED);
    return kio_rw(h, (void *)buf, n, written, ovl, 1, NULL);
}

BOOL WINAPI k32f_SetFilePointerEx(HANDLE h, s64 dist, s64 *newpos, DWORD method)
{
    u64 pos = 0;
    if (f_is_console(h)) return fail(ERROR_INVALID_HANDLE);
    u64 e = KCALL(wf_seek, U(h), U(dist), U(method), U(&pos));
    if (e) return fail((u32)e);
    if (newpos) *newpos = (s64)pos;
    return TRUE;
}

DWORD WINAPI k32f_SetFilePointer(HANDLE h, s32 lo, s32 *hi, DWORD method)
{
    s64 dist = hi ? (s64)((u64)(u32)*hi << 32 | (u32)lo) : (s64)lo, pos;
    if (!k32f_SetFilePointerEx(h, dist, &pos, method)) return INVALID_SET_FILE_POINTER;
    if (hi) *hi = (s32)(pos >> 32);
    else if (pos >> 32) { fail(ERROR_INVALID_PARAMETER); return INVALID_SET_FILE_POINTER; }
    f_set_err(0);                                            /* 0xFFFFFFFF may be a real position */
    return (DWORD)pos;
}

BOOL WINAPI k32f_SetEndOfFile(HANDLE h) { return result(KCALL(wf_set_eof, U(h))); }

BOOL WINAPI k32f_FlushFileBuffers(HANDLE h)
{
    if (f_is_console(h)) { proc_flush_stdout(); return TRUE; }
    if (!KCALL(wf_handle_kind, U(h)) && kio_is_pipe(U(h))) return result(kio_pipe_flush(U(h)));
    return result(KCALL(wf_flush, U(h)));
}

DWORD WINAPI k32f_GetFileType(HANDLE h)
{
    if (f_is_console(h)) return 2;                          /* FILE_TYPE_CHAR */
    u64 k = KCALL(wf_handle_kind, U(h));
    if (k == 1 || k == 2) { f_set_err(0); return 1; }        /* FILE_TYPE_DISK */
    if (kio_is_pipe(U(h))) { f_set_err(0); return 3; }       /* FILE_TYPE_PIPE */
    if (KCALL(k_sockobj, KA(1) /* SO_IS */, U(h))) { f_set_err(0); return 3; }     /* a socket */
    if (KCALL(k_object_kind, U(h)) & 2) { f_set_err(0); return 2; }  /* NUL */
    fail(ERROR_INVALID_HANDLE);
    return 0;                                               /* FILE_TYPE_UNKNOWN */
}

BOOL WINAPI k32f_GetFileSizeEx(HANDLE h, s64 *size)
{
    f_info i;
    u32 e = f_is_console(h) ? ERROR_INVALID_HANDLE : f_fstat(h, &i);
    if (e) return fail(e);
    *size = (s64)i.size;
    return TRUE;
}

DWORD WINAPI k32f_GetFileSize(HANDLE h, DWORD *hi)
{
    s64 s;
    if (!k32f_GetFileSizeEx(h, &s)) return 0xFFFFFFFFu;     /* INVALID_FILE_SIZE */
    if (hi) *hi = (DWORD)((u64)s >> 32);
    f_set_err(0);
    return (DWORD)s;
}

/* ==== information ============================================================ */
typedef struct {
    u32 attr; u8 ctime[8], atime[8], mtime[8]; u32 serial, size_hi, size_lo, nlinks, index_hi, index_lo;
} BY_HANDLE_INFO;
typedef struct { u32 attr; u8 ctime[8], atime[8], mtime[8]; u32 size_hi, size_lo; } FILE_ATTR_DATA;
_Static_assert(sizeof(BY_HANDLE_INFO) == 52 && sizeof(FILE_ATTR_DATA) == 36, "Win32 layouts");

BOOL WINAPI k32f_GetFileInformationByHandle(HANDLE h, void *out)
{
    f_info i;
    u32 e = f_is_console(h) ? ERROR_INVALID_HANDLE : f_fstat(h, &i);
    if (e) return fail(e);
    BY_HANDLE_INFO *b = out;
    b->attr = i.attr;
    put64(b->ctime, i.ctime); put64(b->atime, i.atime); put64(b->mtime, i.mtime);
    b->serial = i.serial; b->size_hi = (u32)(i.size >> 32); b->size_lo = (u32)i.size;
    b->nlinks = i.nlinks; b->index_hi = (u32)(i.index >> 32); b->index_lo = (u32)i.index;
    return TRUE;
}

BOOL WINAPI k32f_GetFileTime(HANDLE h, u64 *c, u64 *a, u64 *m)
{
    f_info i;
    u32 e = f_is_console(h) ? ERROR_INVALID_HANDLE : f_fstat(h, &i);
    if (e) return fail(e);
    if (c) put64(c, i.ctime);
    if (a) put64(a, i.atime);
    if (m) put64(m, i.mtime);
    return TRUE;
}

BOOL WINAPI k32f_SetFileTime(HANDLE h, const u64 *c, const u64 *a, const u64 *m)
{
    u64 t[3] = { 0, 0, 0 };
    if (c) memcpy(&t[0], c, 8);
    if (a) memcpy(&t[1], a, 8);
    if (m) memcpy(&t[2], m, 8);
    return result(KCALL(wf_set_times, U(h), U(t)));
}

DWORD WINAPI k32f_GetFileAttributesA(const char *name)
{
    f_info i;
    u32 e = name ? f_stat(name, &i) : ERROR_INVALID_PARAMETER;
    if (e) { fail(e); return INVALID_FILE_ATTRIBUTES; }
    return i.attr;
}
DWORD WINAPI k32f_GetFileAttributesW(const wchar *name)
{
    char p[WF_PATH_MAX];
    u32 e = to8(name, p);
    if (e) { fail(e); return INVALID_FILE_ATTRIBUTES; }
    return k32f_GetFileAttributesA(p);
}

BOOL WINAPI k32f_GetFileAttributesExA(const char *name, int level, void *out)
{
    if (level != 0) return fail(ERROR_INVALID_PARAMETER);   /* GetFileExInfoStandard */
    f_info i;
    u32 e = name ? f_stat(name, &i) : ERROR_INVALID_PARAMETER;
    if (e) return fail(e);
    FILE_ATTR_DATA *d = out;
    d->attr = i.attr;
    put64(d->ctime, i.ctime); put64(d->atime, i.atime); put64(d->mtime, i.mtime);
    d->size_hi = (u32)(i.size >> 32); d->size_lo = (u32)i.size;
    return TRUE;
}
BOOL WINAPI k32f_GetFileAttributesExW(const wchar *name, int level, void *out)
{
    char p[WF_PATH_MAX];
    u32 e = to8(name, p);
    if (e) return fail(e);
    return k32f_GetFileAttributesExA(p, level, out);
}

BOOL WINAPI k32f_SetFileAttributesA(const char *name, DWORD attr) { return result(KCALL(wf_set_attr, U(name), U(attr))); }
BOOL WINAPI k32f_SetFileAttributesW(const wchar *name, DWORD attr)
{
    char p[WF_PATH_MAX];
    u32 e = to8(name, p);
    return e ? fail(e) : k32f_SetFileAttributesA(p, attr);
}

DWORD WINAPI k32f_GetFinalPathNameByHandleW(HANDLE h, wchar *buf, DWORD size, DWORD flags)
{
    char p[WF_PATH_MAX + 40], q[WF_PATH_MAX];
    u64 e = KCALL(wf_get_path, U(h), U(q));
    if (e) { fail((u32)e); return 0; }
    if (flags & 2) fmt_snprintf(p, sizeof p, "\\Device\\HarddiskVolume%d%s", q[0] - 'C' + 1, q + 2);     /* VOLUME_NAME_NT */
    else if (flags & 4) strcpy(p, q + 2);                      /* VOLUME_NAME_NONE */
    else { strcpy(p, "\\\\?\\"); strcat(p, q); }
    return to16(p, buf, size);
}

/* ==== FindFirstFile / FindNextFile ================================================ */
typedef struct {
    u32 attr; u8 ctime[8], atime[8], mtime[8]; u32 size_hi, size_lo, res0, res1;
    wchar name[260]; wchar alt[14];
} FIND_DATAW;
typedef struct {
    u32 attr; u8 ctime[8], atime[8], mtime[8]; u32 size_hi, size_lo, res0, res1;
    char name[260]; char alt[14];
} FIND_DATAA;
_Static_assert(sizeof(FIND_DATAW) == 592 && sizeof(FIND_DATAA) == 320, "WIN32_FIND_DATA layouts");

static void find_fill(const f_info *i, void *out, int wide)
{
    FIND_DATAW *w = out;                                    /* same header for A and W */
    w->attr = i->attr;
    put64(w->ctime, i->ctime); put64(w->atime, i->atime); put64(w->mtime, i->mtime);
    w->size_hi = (u32)(i->size >> 32); w->size_lo = (u32)i->size; w->res0 = w->res1 = 0;
    if (wide) {
        size_t n = utf8_to_utf16(i->name, strlen(i->name), w->name, 259);
        w->name[n] = 0;
        n = utf8_to_utf16(i->short_name, strlen(i->short_name), w->alt, 13);
        w->alt[n] = 0;
        if (!strcmp(i->name, i->short_name)) w->alt[0] = 0;  /* Windows leaves it empty when the name is 8.3 */
    } else {
        FIND_DATAA *a = out;
        strncpy(a->name, i->name, 259); a->name[259] = 0;
        strncpy(a->alt, strcmp(i->name, i->short_name) ? i->short_name : "", 13); a->alt[13] = 0;
    }
}

static HANDLE find_first(const char *pattern, void *out, int wide)
{
    f_info i;
    HANDLE h = 0;
    u32 e = f_find_first(pattern, &i, &h);
    if (e) { fail(e); return INVALID_HANDLE; }
    find_fill(&i, out, wide);
    f_set_err(0);
    return h;
}
HANDLE WINAPI k32f_FindFirstFileA(const char *pattern, void *out)
{
    if (!pattern) { fail(ERROR_INVALID_PARAMETER); return INVALID_HANDLE; }
    return find_first(pattern, out, 0);
}
HANDLE WINAPI k32f_FindFirstFileW(const wchar *pattern, void *out)
{
    char p[WF_PATH_MAX];
    u32 e = to8(pattern, p);
    if (e) { fail(e); return INVALID_HANDLE; }
    return find_first(p, out, 1);
}
HANDLE WINAPI k32f_FindFirstFileExA(const char *pattern, int level, void *out, int op, void *filter, DWORD flags)
{
    (void)level; (void)op; (void)filter; (void)flags;       /* FindExInfoStandard/Basic; FindExSearchNameMatch */
    return k32f_FindFirstFileA(pattern, out);
}
HANDLE WINAPI k32f_FindFirstFileExW(const wchar *pattern, int level, void *out, int op, void *filter, DWORD flags)
{
    (void)level; (void)op; (void)filter; (void)flags;
    return k32f_FindFirstFileW(pattern, out);
}
static BOOL find_next(HANDLE h, void *out, int wide)
{
    f_info i;
    u32 e = f_find_next(h, &i);
    if (e) return fail(e);
    find_fill(&i, out, wide);
    return TRUE;
}
BOOL WINAPI k32f_FindNextFileA(HANDLE h, void *out) { return find_next(h, out, 0); }
BOOL WINAPI k32f_FindNextFileW(HANDLE h, void *out) { return find_next(h, out, 1); }
BOOL WINAPI k32f_FindClose(HANDLE h)
{
    if (KCALL(wf_handle_kind, U(h)) != 3) return fail(ERROR_INVALID_HANDLE);
    return result(sys_close(U(h)) == ~0ull ? ERROR_INVALID_HANDLE : 0);
}

/* ==== names ============================================================================ */
#define W1(name, call)                                                       \
    BOOL WINAPI k32f_##name##W(const wchar *a)                               \
    {                                                                        \
        char p[WF_PATH_MAX];                                                 \
        u32 e = to8(a, p);                                                   \
        return e ? fail(e) : k32f_##name##A(p);                              \
    }
BOOL WINAPI k32f_DeleteFileA(const char *a) { return result(KCALL(wf_delete, U(a))); }
BOOL WINAPI k32f_RemoveDirectoryA(const char *a) { return result(KCALL(wf_rmdir, U(a))); }
BOOL WINAPI k32f_SetCurrentDirectoryA(const char *a) { return result(KCALL(wf_set_cwd, U(a))); }
W1(DeleteFile, wf_delete)
W1(RemoveDirectory, wf_rmdir)
W1(SetCurrentDirectory, wf_set_cwd)

BOOL WINAPI k32f_CreateDirectoryA(const char *a, void *sa)
{
    int pushed = se_sa_push(sa);
    u64 e = KCALL(wf_mkdir, U(a));
    if (pushed) se_sa_pop();
    return result(e);
}
BOOL WINAPI k32f_CreateDirectoryW(const wchar *a, void *sa)
{
    char p[WF_PATH_MAX];
    u32 e = to8(a, p);
    return e ? fail(e) : k32f_CreateDirectoryA(p, sa);
}

#define MOVEFILE_REPLACE_EXISTING 1
#define MOVEFILE_COPY_ALLOWED     2
#define MOVEFILE_DELAY_UNTIL_REBOOT 4
BOOL WINAPI k32f_MoveFileExA(const char *from, const char *to, DWORD flags)
{
    if (!from) return fail(ERROR_INVALID_PARAMETER);
    if (!to) return flags & MOVEFILE_DELAY_UNTIL_REBOOT ? TRUE : fail(ERROR_INVALID_PARAMETER);
    return result(KCALL(wf_rename, U(from), U(to), U(flags)));
}
BOOL WINAPI k32f_MoveFileA(const char *from, const char *to) { return k32f_MoveFileExA(from, to, MOVEFILE_COPY_ALLOWED); }
BOOL WINAPI k32f_MoveFileExW(const wchar *from, const wchar *to, DWORD flags)
{
    char a[WF_PATH_MAX], b[WF_PATH_MAX];
    u32 e = to8(from, a);
    if (!e && to) e = to8(to, b);
    return e ? fail(e) : k32f_MoveFileExA(a, to ? b : NULL, flags);
}
BOOL WINAPI k32f_MoveFileW(const wchar *from, const wchar *to) { return k32f_MoveFileExW(from, to, MOVEFILE_COPY_ALLOWED); }

BOOL WINAPI k32f_CopyFileA(const char *from, const char *to, BOOL fail_if_exists)
{
    if (!from || !to) return fail(ERROR_INVALID_PARAMETER);
    return result(KCALL(wf_copy, U(from), U(to), U(fail_if_exists != 0)));
}
BOOL WINAPI k32f_CopyFileW(const wchar *from, const wchar *to, BOOL fail_if_exists)
{
    char a[WF_PATH_MAX], b[WF_PATH_MAX];
    u32 e = to8(from, a);
    if (!e) e = to8(to, b);
    return e ? fail(e) : k32f_CopyFileA(a, b, fail_if_exists);
}

/* ==== paths and the current directory =================================================== */
static char *last_part(char *p) { char *b = strrchr(p, '\\'); return b && b[1] ? b + 1 : NULL; }

/* GetFullPathName: names in the \\?\ and \\.\ spaces and server paths stay as they are; "NUL" is \\.\NUL;
 * a '\' at the end is kept. */
static u64 full_path(const char *name, char *p)
{
    if (!name[0]) return ERROR_INVALID_NAME;
    if ((name[0] == '\\' || name[0] == '/') && (name[1] == '\\' || name[1] == '/')) {
        if (strlen(name) >= WF_PATH_MAX) return ERROR_FILENAME_EXCED_RANGE;
        strcpy(p, name);
        for (char *q = p; *q; q++) if (*q == '/') *q = '\\';
        return 0;
    }
    if (!stricmp_(name, "NUL")) { strcpy(p, "\\\\.\\NUL"); return 0; }
    u64 e = KCALL(wf_full_path, U(name), U(p));
    size_t n = strlen(name), k = e ? 0 : strlen(p);
    if (k && (name[n - 1] == '\\' || name[n - 1] == '/') && p[k - 1] != '\\' && k + 1 < WF_PATH_MAX) { p[k] = '\\'; p[k + 1] = 0; }
    return e;
}

DWORD WINAPI k32f_GetFullPathNameA(const char *name, DWORD size, char *buf, char **filepart)
{
    char p[WF_PATH_MAX];
    u64 e = name ? full_path(name, p) : ERROR_INVALID_PARAMETER;
    if (e) { fail((u32)e); return 0; }
    u32 n = to8_out(p, buf, size);
    if (filepart && n < size) *filepart = last_part(buf);
    return n;
}
DWORD WINAPI k32f_GetFullPathNameW(const wchar *name, DWORD size, wchar *buf, wchar **filepart)
{
    char a[WF_PATH_MAX], p[WF_PATH_MAX];
    u64 e = to8(name, a);
    if (!e) e = full_path(a, p);
    if (e) { fail((u32)e); return 0; }
    u32 n = to16(p, buf, size);
    if (filepart && n < size) {
        *filepart = NULL;
        for (u32 i = 0; i < n; i++) if (buf[i] == '\\' && buf[i + 1]) *filepart = buf + i + 1;
    }
    return n;
}
DWORD WINAPI k32f_GetLongPathNameW(const wchar *s, wchar *out, DWORD size)
{
    char p[WF_PATH_MAX];
    f_info i;
    u32 e = to8(s, p);
    if (!e) e = f_stat(p, &i);
    if (e) { fail(e); return 0; }
    return to16(p, out, size);
}

DWORD WINAPI k32f_GetCurrentDirectoryA(DWORD size, char *buf)
{
    char p[WF_PATH_MAX];
    if (KCALL(wf_get_cwd, U(p))) return 0;
    return to8_out(p, buf, size);
}
DWORD WINAPI k32f_GetCurrentDirectoryW(DWORD size, wchar *buf)
{
    char p[WF_PATH_MAX];
    if (KCALL(wf_get_cwd, U(p))) return 0;
    return to16(p, buf, size);
}

/* ==== drives and volumes =============================================================== */
DWORD WINAPI k32f_GetLogicalDrives(void) { return (DWORD)KCALL(wf_drives); }
DWORD WINAPI k32f_GetLogicalDriveStringsW(DWORD size, wchar *buf)
{
    u32 m = (u32)KCALL(wf_drives), need = 1, o = 0;
    for (int i = 0; i < 26; i++) if (m & (1u << i)) need += 4;
    if (!buf || size < need) return need;
    for (int i = 0; i < 26; i++)
        if (m & (1u << i)) { buf[o++] = (wchar)('A' + i); buf[o++] = ':'; buf[o++] = '\\'; buf[o++] = 0; }
    buf[o] = 0;
    return need - 1;
}

/* The drive letter a root path names ("C:\", "c:", NULL = the current drive). */
static char drive_of(const char *root)
{
    char p[WF_PATH_MAX];
    if (!root || !root[0]) { if (KCALL(wf_get_cwd, U(p))) return 0; root = p; }
    char d = root[0];
    if (d >= 'a' && d <= 'z') d -= 32;
    if (d < 'A' || d > 'Z' || root[1] != ':') {             /* a relative folder: its drive */
        if (KCALL(wf_full_path, U(root), U(p))) return 0;
        d = p[0];
    }
    return d;
}
static char drive_ofW(const wchar *root)
{
    char p[WF_PATH_MAX];
    if (!root) return drive_of(NULL);
    if (to8(root, p)) return 0;
    return drive_of(p);
}

DWORD WINAPI k32f_GetDriveTypeA(const char *root)
{
    char d = drive_of(root);
    return d && (KCALL(wf_drives) & (1u << (d - 'A'))) ? 3 : 1;   /* DRIVE_FIXED : DRIVE_NO_ROOT_DIR */
}
DWORD WINAPI k32f_GetDriveTypeW(const wchar *root)
{
    char d = drive_ofW(root);
    return d && (KCALL(wf_drives) & (1u << (d - 'A'))) ? 3 : 1;
}

static BOOL volinfo(char d, wf_volinfo *v)
{
    if (!d) return fail(ERROR_INVALID_DRIVE);
    return result(KCALL(wf_volume, U(d), U(v)));
}

BOOL WINAPI k32f_GetVolumeInformationA(const char *root, char *label, DWORD lsize, DWORD *serial, DWORD *maxlen,
                                       DWORD *flags, char *fs, DWORD fsize)
{
    wf_volinfo v;
    if (!volinfo(drive_of(root), &v)) return FALSE;
    if (label && lsize) { if (to8_out(v.label, label, lsize) >= lsize) return fail(ERROR_INSUFFICIENT_BUFFER); }
    if (fs && fsize) { if (to8_out(v.fs_name, fs, fsize) >= fsize) return fail(ERROR_INSUFFICIENT_BUFFER); }
    if (serial) *serial = v.serial;
    if (maxlen) *maxlen = 255;
    if (flags) *flags = 0x2 | 0x4 | (v.read_only ? 0x80000 : 0);   /* CASE_PRESERVED, UNICODE_ON_DISK, READ_ONLY_VOLUME */
    return TRUE;
}
BOOL WINAPI k32f_GetVolumeInformationW(const wchar *root, wchar *label, DWORD lsize, DWORD *serial, DWORD *maxlen,
                                       DWORD *flags, wchar *fs, DWORD fsize)
{
    wf_volinfo v;
    if (!volinfo(drive_ofW(root), &v)) return FALSE;
    if (label && lsize) { if (to16(v.label, label, lsize) >= lsize) return fail(ERROR_INSUFFICIENT_BUFFER); }
    if (fs && fsize) { if (to16(v.fs_name, fs, fsize) >= fsize) return fail(ERROR_INSUFFICIENT_BUFFER); }
    if (serial) *serial = v.serial;
    if (maxlen) *maxlen = 255;
    if (flags) *flags = 0x2 | 0x4 | (v.read_only ? 0x80000 : 0);
    return TRUE;
}

static BOOL free_space(char d, u64 *avail, u64 *total, u64 *free_)
{
    wf_volinfo v;
    if (!volinfo(d, &v)) return FALSE;
    if (avail) put64(avail, v.free_bytes);
    if (total) put64(total, v.total_bytes);
    if (free_) put64(free_, v.free_bytes);
    return TRUE;
}
BOOL WINAPI k32f_GetDiskFreeSpaceExA(const char *dir, u64 *avail, u64 *total, u64 *free_) { return free_space(drive_of(dir), avail, total, free_); }
BOOL WINAPI k32f_GetDiskFreeSpaceExW(const wchar *dir, u64 *avail, u64 *total, u64 *free_) { return free_space(drive_ofW(dir), avail, total, free_); }
static BOOL free_space_old(char d, DWORD *spc, DWORD *bps, DWORD *nfree, DWORD *ntotal)
{
    wf_volinfo v;
    if (!volinfo(d, &v)) return FALSE;
    u32 cs = v.cluster_size ? v.cluster_size : 4096;
    u64 f = v.free_bytes / cs, t = v.total_bytes / cs;
    if (spc) *spc = cs / 512;
    if (bps) *bps = 512;
    if (nfree) *nfree = f > 0xFFFFFFFFu ? 0xFFFFFFFFu : (DWORD)f;
    if (ntotal) *ntotal = t > 0xFFFFFFFFu ? 0xFFFFFFFFu : (DWORD)t;
    return TRUE;
}
BOOL WINAPI k32f_GetDiskFreeSpaceA(const char *r, DWORD *a, DWORD *b, DWORD *c, DWORD *d) { return free_space_old(drive_of(r), a, b, c, d); }
BOOL WINAPI k32f_GetDiskFreeSpaceW(const wchar *r, DWORD *a, DWORD *b, DWORD *c, DWORD *d) { return free_space_old(drive_ofW(r), a, b, c, d); }

/* ==== temporary files =================================================================== */
const char *env_get(const char *name);                       /* kernel32.c */

/* TMP, TEMP, else C:\TEMP (made if missing); always ends with '\'. */
static void temp_dir(char *out)
{
    const char *t = env_get("TMP");
    if (!t || !*t) t = env_get("TEMP");
    if (!t || !*t || KCALL(wf_full_path, U(t), U(out))) {
        strcpy(out, "C:\\TEMP");
        f_info i;
        if (f_stat(out, &i)) KCALL(wf_mkdir, U(out));
    }
    size_t n = strlen(out);
    if (n && out[n - 1] != '\\' && n + 1 < WF_PATH_MAX) { out[n] = '\\'; out[n + 1] = 0; }
}
DWORD WINAPI k32f_GetTempPathA(DWORD size, char *buf) { char p[WF_PATH_MAX]; temp_dir(p); return to8_out(p, buf, size); }
DWORD WINAPI k32f_GetTempPathW(DWORD size, wchar *buf) { char p[WF_PATH_MAX]; temp_dir(p); return to16(p, buf, size); }

/* "<path>\<pre><hex>.TMP"; unique 0 = find a free number and create the file. */
DWORD WINAPI k32f_GetTempFileNameA(const char *path, const char *prefix, u32 unique, char *out)
{
    if (!path || !out) { fail(ERROR_INVALID_PARAMETER); return 0; }
    char pre[4] = { 0, 0, 0, 0 };
    for (int i = 0; prefix && prefix[i] && i < 3; i++) pre[i] = prefix[i];
    size_t pl = strlen(path);
    const char *sep = pl && path[pl - 1] != '\\' && path[pl - 1] != '/' ? "\\" : "";
    u32 start = unique ? unique & 0xFFFF : ((u32)tick_ms() ^ (u32)rdtsc_()) & 0xFFFF;
    if (!start) start = 1;
    for (u32 k = 0; k < 0x10000; k++) {
        u32 n = unique ? start : ((start + k - 1) & 0xFFFF) + 1;
        if (n > 0xFFFF) n = 1;
        char tmp[WF_PATH_MAX];
        fmt_snprintf(tmp, sizeof tmp, "%s%s%s%X.TMP", path, sep, pre, n);
        if (strlen(tmp) >= 260) { fail(ERROR_FILENAME_EXCED_RANGE); return 0; }
        if (unique) { strcpy(out, tmp); return n; }
        HANDLE h = k32f_CreateFileA(tmp, GENERIC_WRITE, 0, NULL, 1 /* CREATE_NEW */, 0x80, NULL);
        if (h != INVALID_HANDLE) { sys_close(U(h)); strcpy(out, tmp); return n; }
        u32 e = TEB_LAST_ERROR(teb());
        if (e != ERROR_FILE_EXISTS && e != ERROR_ALREADY_EXISTS && e != 5) return 0;
    }
    return 0;
}
DWORD WINAPI k32f_GetTempFileNameW(const wchar *path, const wchar *prefix, u32 unique, wchar *out)
{
    char p[WF_PATH_MAX], pre[16] = { 0 }, res[WF_PATH_MAX];
    u32 e = to8(path, p);
    if (e) { fail(e); return 0; }
    if (prefix) { size_t k = utf16_to_utf8(prefix, wcslen(prefix) < 3 ? wcslen(prefix) : 3, pre, 15); pre[k] = 0; }
    u32 n = k32f_GetTempFileNameA(p, pre, unique, res);
    if (n) to16(res, out, 260);
    return n;
}

/* ==== odds and ends ========================================================================= */
BOOL WINAPI k32f_AreFileApisANSI(void) { return TRUE; }
void WINAPI k32f_SetFileApisToANSI(void) { }
/* Byte range locks (fs/win32/files_sys.c). A call that waits looks every few milliseconds, also for an overlapped
 * handle: it is then finished when it returns, which its caller has to expect anyway. */
static BOOL lock_file(HANDLE h, u64 at, u64 len, u32 flags)
{
    for (u64 e; (e = KCALL(wf_lock, U(h), flags & 2 ? 1 : 0, at, len)); sys_sleep(3))       /* LOCKFILE_EXCLUSIVE_LOCK */
        if (e != 33 || (flags & 1)) return fail((u32)e);                              /* LOCKFILE_FAIL_IMMEDIATELY */
    return TRUE;
}
static BOOL lock_done(void *o)
{
    if (!o) return TRUE;
    OVERLAPPED *ov = o;
    u64 ev = U(ov->hEvent) & ~1ull;
    ov->Internal = ov->InternalHigh = 0;
    if (ev) { static BOOL (WINAPI *set)(HANDLE); if (!set) set = (BOOL (WINAPI *)(HANDLE))find_export(find_dll("kernel32.dll"), "SetEvent"); set((HANDLE)ev); }
    return TRUE;
}
BOOL WINAPI k32f_LockFile(HANDLE h, DWORD a, DWORD ah, DWORD n, DWORD nh) { return lock_file(h, a | (u64)ah << 32, n | (u64)nh << 32, 3); }
BOOL WINAPI k32f_UnlockFile(HANDLE h, DWORD a, DWORD ah, DWORD n, DWORD nh)
{
    u64 e = KCALL(wf_lock, U(h), 2, a | KA(ah) << 32, n | KA(nh) << 32);
    return e ? fail((u32)e) : TRUE;
}
static u64 ovl_at(const OVERLAPPED *o) { return o->Offset | (u64)o->OffsetHigh << 32; }
BOOL WINAPI k32f_LockFileEx(HANDLE h, DWORD flags, DWORD r, DWORD n, DWORD nh, void *o)
{
    if (!o || r) return fail(ERROR_INVALID_PARAMETER);
    return lock_file(h, ovl_at(o), n | (u64)nh << 32, flags) && lock_done(o);
}
BOOL WINAPI k32f_UnlockFileEx(HANDLE h, DWORD r, DWORD n, DWORD nh, void *o)
{
    if (!o || r) return fail(ERROR_INVALID_PARAMETER);
    u64 at = ovl_at(o);
    return k32f_UnlockFile(h, (u32)at, (u32)(at >> 32), n, nh) && lock_done(o);
}

/* ==== folder change notices ================================================================ */
#define STATUS_PENDING_   0x103
#define ERROR_IO_PENDING_ 997
#define ERROR_IO_INCOMPLETE_ 996
#define ERROR_OPERATION_ABORTED_ 995
#define ERROR_NOT_SUPPORTED_ 50

static BOOL WINAPI k32n_ReadDirectoryChangesW(HANDLE h, void *buf, DWORD len, BOOL subtree, DWORD filter, DWORD *ret,
                                             void *ovl, void *completion)
{
    OVERLAPPED *o = ovl;
    u64 how = (u64)(filter & 0x17F) | (subtree ? 1ull << 31 : 0);
    if (ret) *ret = 0;
    if (!buf || !len) return fail(ERROR_INVALID_PARAMETER);
    if (completion) return fail(ERROR_NOT_SUPPORTED_);       /* completion routines for folder changes: not yet */
    if (!o) {
        u32 got = 0;
        u64 e = KCALL(wf_watch_read, U(h), U(buf), U(len), U(&got), how, ~0ull);
        if (ret) *ret = got;
        return result(e);
    }
    u64 ev = (uptr)o->hEvent & ~1ull;
    if (ev) sys_event_op(ev, 1);                               /* ResetEvent, like Windows does */
    *(volatile uptr *)&o->Internal = STATUS_PENDING_;
    o->InternalHigh = 0;
    u64 e = KCALL(wf_watch_async, U(h), U(buf), U(len), U(o), how, ev);
    if (e == 0) { if (ret) *ret = (DWORD)o->InternalHigh; return TRUE; }
    if (e == ERROR_IO_PENDING_) return TRUE;                   /* queued: GetOverlappedResult / the event */
    *(volatile uptr *)&o->Internal = 0;
    return fail((u32)e);
}

static HANDLE WINAPI k32n_FindFirstChangeNotificationA(const char *path, BOOL subtree, DWORD filter)
{
    u64 h = 0;
    u64 e = path ? KCALL(wf_change_first, U(path), U(subtree != 0), U(filter), U(&h)) : ERROR_INVALID_PARAMETER;
    if (e) { fail((u32)e); return INVALID_HANDLE; }
    return (HANDLE)h;
}
static HANDLE WINAPI k32n_FindFirstChangeNotificationW(const wchar *path, BOOL subtree, DWORD filter)
{
    char p[WF_PATH_MAX];
    u32 e = to8(path, p);
    if (e) { fail(e); return INVALID_HANDLE; }
    return k32n_FindFirstChangeNotificationA(p, subtree, filter);
}
static BOOL WINAPI k32n_FindNextChangeNotification(HANDLE h) { return result(KCALL(wf_change_next, U(h))); }
static BOOL WINAPI k32n_FindCloseChangeNotification(HANDLE h)
{
    if (KCALL(wf_handle_kind, U(h)) != 4) return fail(ERROR_INVALID_HANDLE);
    return result(sys_close(U(h)) == ~0ull ? ERROR_INVALID_HANDLE : 0);
}

/* ==== memory-mapped files ==================================================================== */
static u32 name8(const wchar *w, char *out)
{
    if (!w) { out[0] = 0; return 0; }
    size_t n = wcslen(w);
    if (n > 120) return ERROR_FILENAME_EXCED_RANGE;
    size_t k = utf16_to_utf8(w, n, out, 255);
    out[k] = 0;
    return 0;
}

static HANDLE create_mapping_a_(HANDLE file, void *sa, DWORD prot, DWORD hi, DWORD lo, const char *name)
{
    (void)sa;
    u64 h = 0, size = (u64)hi << 32 | lo;
    u64 e = KCALL(wf_section_create, file == INVALID_HANDLE ? 0 : U(file), U(prot), size, U(name && name[0] ? name : NULL), U(&h));
    if (e && e != ERROR_ALREADY_EXISTS) { fail((u32)e); return NULL; }
    f_set_err((u32)e);                                         /* 183: it existed (a handle to it) */
    return (HANDLE)h;
}
/* SEC_IMAGE: a program or DLL laid out as the loader would, for those who want to look at its headers, exports or
 * resources (LoadLibrary does not come here). A section in memory with a copy of the file's sections in their places;
 * nothing is relocated, and no view of it can be executed. */
#define SEC_IMAGE_ 0x01000000u
static u32 image_copy(const u8 *f, u64 n, HANDLE *out)
{
    u32 pe, soh, soi, sects, tab;
    if (n < 0x40 || f[0] != 'M' || f[1] != 'Z') return 193;                  /* ERROR_BAD_EXE_FORMAT */
    memcpy(&pe, f + 0x3C, 4);
    if ((u64)pe + 24 + 64 > n || memcmp(f + pe, "PE\0\0", 4)) return 193;
    sects = f[pe + 6] | (u32)f[pe + 7] << 8;
    tab = pe + 24 + (f[pe + 20] | (u32)f[pe + 21] << 8);
    memcpy(&soi, f + pe + 24 + 56, 4); memcpy(&soh, f + pe + 24 + 60, 4);
    if (!soi || soi > 0x7FFF0000u || sects > 96 || (u64)tab + 40ull * sects > n) return 193;
    HANDLE h = create_mapping_a_(INVALID_HANDLE, NULL, 0x04, 0, soi, NULL);
    if (!h) return TEB_LAST_ERROR(teb());
    u64 base = 0;
    u64 e = KCALL(wf_map_view, U(h), 2, 0, 0, U(&base));
    if (e) { sys_close(U(h)); return (u32)e; }
    u8 *m = (u8 *)(uptr)base;
    if (soh > n) soh = (u32)n;
    memcpy(m, f, soh < soi ? soh : soi);
    for (u32 i = 0; i < sects; i++) {
        u32 s[4];                                                                /* VirtualSize, VirtualAddress, SizeOfRawData, PointerToRawData */
        memcpy(s, f + tab + 40 * i + 8, 16);
        if (s[0] && s[2] > s[0]) s[2] = s[0];
        if (s[1] >= soi || s[3] >= n) continue;
        if (s[2] > soi - s[1]) s[2] = soi - s[1];
        if (s[2] > n - s[3]) s[2] = (u32)(n - s[3]);
        memcpy(m + s[1], f + s[3], s[2]);
    }
    KCALL(wf_unmap_view, U(m));
    *out = h;
    return 0;
}
static HANDLE image_mapping(HANDLE file)
{
    u64 base = 0, size = 0;
    HANDLE h = create_mapping_a_(file, NULL, 0x02, 0, 0, NULL), out = NULL;
    if (!h) return NULL;
    u32 e = (u32)KCALL(wf_map_view, U(h), 4, 0, 0, U(&base));
    sys_close(U(h));
    if (!e && !k32f_GetFileSizeEx(file, (s64 *)&size)) e = TEB_LAST_ERROR(teb());
    if (!e) e = image_copy((const u8 *)(uptr)base, size, &out);
    if (base) KCALL(wf_unmap_view, U((void *)(uptr)base));
    f_set_err(e);
    return e ? NULL : out;
}
static HANDLE WINAPI k32n_CreateFileMappingA(HANDLE file, void *sa, DWORD prot, DWORD hi, DWORD lo, const char *name)
{
    if ((prot & SEC_IMAGE_) && file != INVALID_HANDLE) return image_mapping(file);
    int pushed = se_sa_push(sa);
    HANDLE h = create_mapping_a_(file, sa, prot, hi, lo, name);
    if (pushed) se_sa_pop();
    return h;
}
static HANDLE WINAPI k32n_CreateFileMappingW(HANDLE file, void *sa, DWORD prot, DWORD hi, DWORD lo, const wchar *name)
{
    char n[256];
    u32 e = name8(name, n);
    if (e) { fail(e); return NULL; }
    return k32n_CreateFileMappingA(file, sa, prot, hi, lo, name ? n : NULL);
}
static HANDLE WINAPI k32n_CreateFileMappingNumaW(HANDLE file, void *sa, DWORD prot, DWORD hi, DWORD lo, const wchar *name, DWORD node)
{
    (void)node;
    return k32n_CreateFileMappingW(file, sa, prot, hi, lo, name);
}
static HANDLE WINAPI k32n_OpenFileMappingA(DWORD access, BOOL inherit, const char *name)
{
    (void)inherit;
    u64 h = 0;
    u64 e = name ? KCALL(wf_section_open, U(name), U(access), U(&h)) : ERROR_INVALID_PARAMETER;
    if (e) { fail((u32)e); return NULL; }
    return (HANDLE)h;
}
static HANDLE WINAPI k32n_OpenFileMappingW(DWORD access, BOOL inherit, const wchar *name)
{
    char n[256];
    u32 e = name ? name8(name, n) : ERROR_INVALID_PARAMETER;
    if (e) { fail(e); return NULL; }
    return k32n_OpenFileMappingA(access, inherit, n);
}
static void *WINAPI k32n_MapViewOfFileEx(HANDLE h, DWORD access, DWORD hi, DWORD lo, uptr size, void *want)
{
    u64 base = (uptr)want;
    u64 e = KCALL(wf_map_view, U(h), U(access), KA(hi) << 32 | lo, size, U(&base));
    if (e) { fail((u32)e); return NULL; }
    return (void *)base;
}
static void *WINAPI k32n_MapViewOfFile(HANDLE h, DWORD access, DWORD hi, DWORD lo, uptr size)
{
    return k32n_MapViewOfFileEx(h, access, hi, lo, size, NULL);
}
static void *WINAPI k32n_MapViewOfFileExNuma(HANDLE h, DWORD access, DWORD hi, DWORD lo, uptr size, void *want, DWORD node)
{
    (void)node;
    return k32n_MapViewOfFileEx(h, access, hi, lo, size, want);
}
static BOOL WINAPI k32n_UnmapViewOfFile(const void *base) { return result(KCALL(wf_unmap_view, U(base))); }
static BOOL WINAPI k32n_UnmapViewOfFileEx(const void *base, DWORD flags) { (void)flags; return result(KCALL(wf_unmap_view, U(base))); }
static BOOL WINAPI k32n_FlushViewOfFile(const void *base, uptr size) { return result(KCALL(wf_flush_view, U(base), size)); }

#define N(x) { #x, (void *)k32n_##x }
static const export_t files_k32_more[] = {
    N(CreateFileMappingA), N(CreateFileMappingNumaW), N(CreateFileMappingW),
    N(FindCloseChangeNotification), N(FindFirstChangeNotificationA), N(FindFirstChangeNotificationW),
    N(FindNextChangeNotification), N(FlushViewOfFile),
    N(MapViewOfFile), N(MapViewOfFileEx), N(MapViewOfFileExNuma), N(OpenFileMappingA), N(OpenFileMappingW),
    N(ReadDirectoryChangesW), N(UnmapViewOfFile), N(UnmapViewOfFileEx),
    { NULL, NULL }
};
#undef N
USER_DLL(files_k32, "kernel32.dll", files_k32_more);
