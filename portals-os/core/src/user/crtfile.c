/*
 * crtfile.c - files in the C runtime: FILE streams (fopen, fread, fwrite,
 * fseek, ftell, ungetc, fprintf...), low-level descriptors (_open, _read,
 * _write, _lseek, _close...), _stat, _findfirst, remove, rename, _mkdir,
 * _getcwd... on the Win32 file API in files.c.
 *
 * Descriptors 0, 1, 2 are the standard handles the program was started with:
 * the console, a file or a pipe (more descriptors may be inherited from a
 * parent's C runtime: STARTUPINFO.lpReserved2). stdin, stdout and stderr are
 * streams on them; the program sees them as the FILEs in msvcrt.c's _iob.
 * stdout to the console is written at the end of each line (or before the
 * program waits, reads or ends); to a file or pipe when the buffer is full;
 * stderr at once. Text mode works like Microsoft's runtime:
 * "\n" is written as "\r\n" and "\r\n" reads back as "\n" (a Ctrl+Z ends
 * a text file); binary mode ("b", _O_BINARY) passes bytes unchanged.
 * Streams keep their buffer in the file's own bytes, so ftell/fseek are
 * exact in both modes. All streams are flushed when the program exits.
 */
#define CRT_SOURCE
#include "crtfile.h"
#include "files.h"

#define EOF (-1)
#define ENOENT 2
#define EBADF 9
#define ENOMEM 12
#define EACCES 13
#define EEXIST 17
#define EXDEV 18
#define ENOTDIR 20
#define EINVAL 22
#define EMFILE 24
#define ENOSPC 28
#define ENOTEMPTY 41

#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_RDWR   0x0002
#define O_APPEND 0x0008
#define O_CREAT  0x0100
#define O_TRUNC  0x0200
#define O_EXCL   0x0400
#define O_TEXT   0x4000
#define O_BINARY 0x8000
#define O_TEMPORARY 0x0040
#define O_NOINHERIT 0x0080

typedef khandle HANDLE;
#define INVALID ((HANDLE)~0ull)

static void set_errno(int e) { TEB_ERRNO(teb()) = e; }
static int errno_of(u32 w)                                    /* also makes it GetLastError(), which programs look at too */
{
    if (w) TEB_LAST_ERROR(teb()) = w;
    switch (w) {
    case 2: case 3: case 15: case 18: case 123: case 161: return ENOENT;
    case 5: case 19: case 32: case 33: return EACCES;
    case 6: return EBADF;
    case 8: case 14: return ENOMEM;
    case 17: return EXDEV;
    case 80: case 183: return EEXIST;
    case 112: return ENOSPC;
    case 145: return ENOTEMPTY;
    case 267: return ENOTDIR;
    case 4: return EMFILE;
    default: return EINVAL;
    }
}
static int fail_w(void) { set_errno(errno_of(TEB_LAST_ERROR(teb()))); return -1; }

/* UTF-16 -> UTF-8 for the _w functions. */
static int narrow(const wchar *w, char *out, size_t size)
{
    if (!w) { set_errno(EINVAL); return -1; }
    size_t n = wcslen(w);
    if (utf16_to_utf8(w, n, NULL, 0) >= size) { set_errno(ENOENT); return -1; }
    out[utf16_to_utf8(w, n, out, size - 1)] = 0;
    return 0;
}

/* ==== descriptors ============================================================== */
#define MAX_FD 256
#define FD_OPEN   1
#define FD_APPEND 2
#define FD_TEXT   4
#define FD_EOF    8
#define FD_DEV    16                                            /* the console or a pipe: no position */
#define FD_CON    32                                            /* the console: "\n" is enough for it */
#define FD_NOINH  64
typedef struct { HANDLE h; int flags; } fd_t;
static fd_t fds[MAX_FD];
static ulock_t fd_lock;

static int dev_flags(HANDLE h) { u32 t = k32f_GetFileType(h); return t == 2 ? FD_DEV | (f_is_console(h) ? FD_CON : 0) : t == 3 ? FD_DEV : 0; }

static int fd_new(HANDLE h, int flags)
{
    flags |= dev_flags(h);
    ulock(&fd_lock);
    int fd = -1;
    for (int i = 0; i < MAX_FD; i++) if (!(fds[i].flags & FD_OPEN)) { fds[i].h = h; fds[i].flags = flags | FD_OPEN; fd = i; break; }
    uunlock(&fd_lock);
    if (fd < 0) set_errno(EMFILE);
    return fd;
}
static fd_t *fd_get(int fd)
{
    if (fd < 0 || fd >= MAX_FD || !(fds[fd].flags & FD_OPEN)) { set_errno(EBADF); return NULL; }
    return &fds[fd];
}
void *crtf_get_osfhandle(int fd) { fd_t *d = fd_get(fd); return d ? d->h : INVALID; }

static int raw_write(fd_t *d, const void *buf, u32 n)
{
    u32 done = 0;
    if ((d->flags & (FD_APPEND | FD_DEV)) == FD_APPEND) k32f_SetFilePointerEx(d->h, 0, NULL, 2);
    if (!k32f_WriteFile(d->h, buf, n, &done, NULL)) return fail_w();
    if (done < n) { set_errno(ENOSPC); return done ? (int)done : -1; }
    return (int)done;
}
static int raw_read(fd_t *d, void *buf, u32 n)
{
    u32 got = 0;
    if (d->flags & FD_CON) crtf_flush_console();
    if (!k32f_ReadFile(d->h, buf, n, &got, NULL)) return TEB_LAST_ERROR(teb()) == 109 ? 0 : fail_w();    /* ERROR_BROKEN_PIPE: the end */
    return (int)got;
}
static s64 raw_seek(fd_t *d, s64 off, int whence)
{
    s64 pos;
    if (whence < 0 || whence > 2) { set_errno(EINVAL); return -1; }
    if (d->flags & FD_DEV) { set_errno(29); return -1; }        /* ESPIPE */
    if (!k32f_SetFilePointerEx(d->h, off, &pos, (u32)whence)) return fail_w();
    d->flags &= ~FD_EOF;
    return pos;
}

static void std_text(int fd, int text);
int WINAPI crtf__sopen(const char *path, int oflag, int shflag, int pmode)
{
    if (!path) { set_errno(EINVAL); return -1; }
    u32 access = (oflag & 3) == O_WRONLY ? 0x40000000u : (oflag & 3) == O_RDWR ? 0xC0000000u : 0x80000000u;
    u32 disp = (oflag & O_CREAT) ? ((oflag & O_EXCL) ? 1 : (oflag & O_TRUNC) ? 2 : 4) : (oflag & O_TRUNC) ? 5 : 3;
    u32 share = shflag == 0x10 ? 0 : shflag == 0x20 ? 1 : shflag == 0x30 ? 2 : 3;      /* _SH_DENYRW/WR/RD/NO */
    u32 attr = (oflag & O_CREAT) && pmode && !(pmode & 0x80) ? 1 : 0x80;               /* no _S_IWRITE: read-only */
    if (oflag & O_TEMPORARY) { attr |= 0x04000000; share |= 4; access |= 0x10000; }   /* FILE_FLAG_DELETE_ON_CLOSE */
    if ((disp == 2 || disp == 5) && (oflag & 3) == O_RDONLY) access |= 0x40000000u;
    HANDLE h = k32f_CreateFileA(path, access, share, NULL, disp, attr, NULL);
    if (h == INVALID) return fail_w();
    int text = (oflag & O_TEXT) || !(oflag & O_BINARY);
    int fd = fd_new(h, (oflag & O_APPEND ? FD_APPEND : 0) | (text ? FD_TEXT : 0));
    if (fd < 0) sys_close(KA(h));
    return fd;
}
int WINAPI crtf__open(const char *path, int oflag, int pmode) { return crtf__sopen(path, oflag, 0x40, pmode); }
int WINAPI crtf__creat(const char *path, int pmode) { return crtf__open(path, O_CREAT | O_TRUNC | O_WRONLY, pmode); }
int WINAPI crtf__sopen_s(int *fd, const char *path, int oflag, int sh, int pmode)
{
    *fd = crtf__sopen(path, oflag, sh, pmode);
    return *fd < 0 ? TEB_ERRNO(teb()) : 0;
}
int WINAPI crtf__wopen(const wchar *path, int oflag, int pmode)
{
    char p[1024];
    return narrow(path, p, sizeof p) ? -1 : crtf__open(p, oflag, pmode);
}
int WINAPI crtf__open_osfhandle(sptr h, int flags) { return fd_new((HANDLE)h, (flags & O_APPEND ? FD_APPEND : 0) | (flags & O_TEXT ? FD_TEXT : 0)); }

int WINAPI crtf__close(int fd)
{
    fd_t *d = fd_get(fd);
    if (!d) return -1;
    HANDLE h = d->h;
    ulock(&fd_lock);
    d->flags = 0; d->h = NULL;
    uunlock(&fd_lock);
    if (fd < 3 && std_handle(fd) == (uptr)h) STD_HANDLE(fd) = 0;
    if (!f_is_console(h) && sys_close(KA(h)) == ~0ull) { set_errno(EBADF); return -1; }
    return 0;
}

u64 sys_dup_simple(u64 h, int inherit);                         /* kio.c */
int WINAPI crtf__dup2(int from, int to)
{
    fd_t *d = fd_get(from);
    if (!d || to < 0 || to >= MAX_FD) { set_errno(EBADF); return -1; }
    if (from == to) return 0;
    HANDLE h = f_is_console(d->h) ? d->h : (HANDLE)sys_dup_simple(KA(d->h), 1);
    if (!h) { set_errno(EMFILE); return -1; }
    if (to == 1 || to == 2) crtf_flushall();
    if (fds[to].flags & FD_OPEN) crtf__close(to);
    ulock(&fd_lock);
    fds[to].h = h; fds[to].flags = d->flags & ~(FD_EOF | FD_NOINH);
    uunlock(&fd_lock);
    if (to < 3) STD_HANDLE(to) = (uptr)h;                        /* the runtime keeps the standard handles in step */
    return 0;
}
int WINAPI crtf__dup(int fd)
{
    fd_t *d = fd_get(fd);
    if (!d) return -1;
    HANDLE h = f_is_console(d->h) ? d->h : (HANDLE)sys_dup_simple(KA(d->h), 1);
    if (!h) { set_errno(EMFILE); return -1; }
    return fd_new(h, d->flags & (FD_TEXT | FD_APPEND));
}
u32 kio_pipe_pair(u64 out[2], u32 size, int inherit);
int WINAPI crtf__pipe(int *out, unsigned size, int mode)
{
    u64 h[2];
    if (!out || kio_pipe_pair(h, size, !(mode & O_NOINHERIT))) { set_errno(EMFILE); return -1; }
    int text = (mode & O_TEXT) || !(mode & O_BINARY) ? FD_TEXT : 0;
    out[0] = fd_new((HANDLE)h[0], text); out[1] = fd_new((HANDLE)h[1], text);
    return out[0] < 0 || out[1] < 0 ? -1 : 0;
}
int WINAPI crtf__setmode(int fd, int mode)
{
    fd_t *d = fd_get(fd);
    if (!d) return -1;
    int old = d->flags & FD_TEXT ? O_TEXT : O_BINARY;
    if (mode != O_BINARY && mode != O_TEXT && mode != 0x10000 && mode != 0x20000 && mode != 0x40000) { set_errno(EINVAL); return -1; }   /* _O_WTEXT, _O_U16TEXT, _O_U8TEXT: our text is UTF-8 */
    if (mode == O_BINARY) d->flags &= ~FD_TEXT; else d->flags |= FD_TEXT;
    std_text(fd, mode != O_BINARY);
    return old;
}
int WINAPI crtf__isatty(int fd) { fd_t *d = fd_get(fd); return d ? (d->flags & FD_CON ? 0x40 : 0) : 0; }

/* STARTUPINFO.lpReserved2 for a child: count, flags, handles (the format of Microsoft's runtime). */
u32 crtf_pack(u8 *out, u32 max)
{
    int n = 3;
    for (int i = 3; i < MAX_FD; i++) if ((fds[i].flags & (FD_OPEN | FD_NOINH)) == FD_OPEN) n = i + 1;
    enum { W = sizeof(HANDLE) };
    u32 size = 4 + (u32)n * (1 + W);
    if (size > max) return 0;
    memset(out, 0, size);
    *(u32 *)out = (u32)n;
    for (int i = 0; i < n; i++) {
        int f = fds[i].flags;
        HANDLE h = INVALID;
        if ((f & (FD_OPEN | FD_NOINH)) == FD_OPEN) {
            out[4 + i] = (u8)(1 | (f & FD_CON ? 0x40 : f & FD_DEV ? 8 : 0) | (f & FD_APPEND ? 0x20 : 0) | (f & FD_TEXT ? 0x80 : 0));
            h = fds[i].h;
        }
        memcpy(out + 4 + n + W * i, &h, W);
    }
    return size;
}

/* Text mode: "\n" goes out as "\r\n"; returns the bytes of buf written. */
#define CRLF(d) (((d)->flags & (FD_TEXT | FD_CON)) == FD_TEXT)
int crtf_write(int fd, const void *buf, unsigned n)
{
    fd_t *d = fd_get(fd);
    if (!d) return -1;
    if (fd == 1 || fd == 2) crtf_flush_console();
    if (!CRLF(d)) return raw_write(d, buf, n);
    const char *s = buf;
    char out[1024];
    unsigned i = 0;
    while (i < n) {
        unsigned o = 0, start = i;
        while (i < n && o < sizeof out - 1) { if (s[i] == '\n') out[o++] = '\r'; out[o++] = s[i++]; }
        int w = raw_write(d, out, o);
        if (w < 0) return start ? (int)start : -1;
        if ((unsigned)w < o) return (int)start;
    }
    return (int)n;
}

/* Text mode: "\r\n" reads as "\n", Ctrl+Z ends the file. */
int crtf_read(int fd, void *buf, unsigned n)
{
    fd_t *d = fd_get(fd);
    if (!d) return -1;
    if (!n || (d->flags & FD_EOF)) return 0;
    int got = raw_read(d, buf, n);
    if (got <= 0 || !(d->flags & FD_TEXT)) return got;
    char *b = buf;
    int o = 0;
    for (int i = 0; i < got; i++) {
        if (b[i] == 0x1A) { if (!(d->flags & FD_DEV)) raw_seek(d, i - got, 1); d->flags |= FD_EOF; break; }
        if (b[i] == '\r') {
            char nx;
            if (i + 1 < got) { if (b[i + 1] == '\n') continue; }
            else if (!(d->flags & FD_DEV) && raw_read(d, &nx, 1) == 1) {                  /* a '\r' at the end: look at the next byte */
                if (nx == '\n') { b[o++] = '\n'; break; }
                raw_seek(d, -1, 1);
            }
        }
        b[o++] = b[i];
    }
    return o;
}

s64 WINAPI crtf__lseeki64(int fd, s64 off, int whence) { fd_t *d = fd_get(fd); return d ? raw_seek(d, off, whence) : -1; }
long WINAPI crtf__lseek(int fd, long off, int whence)
{
    s64 r = crtf__lseeki64(fd, off, whence);
    if (r > 0x7FFFFFFF) { set_errno(EINVAL); return -1; }
    return (long)r;
}
s64 WINAPI crtf__telli64(int fd) { return crtf__lseeki64(fd, 0, 1); }
long WINAPI crtf__tell(int fd) { return crtf__lseek(fd, 0, 1); }
s64 WINAPI crtf__filelengthi64(int fd)
{
    fd_t *d = fd_get(fd);
    s64 s;
    if (!d) return -1;
    if (!k32f_GetFileSizeEx(d->h, &s)) return fail_w();
    return s;
}
long WINAPI crtf__filelength(int fd) { return (long)crtf__filelengthi64(fd); }
int WINAPI crtf__eof(int fd)
{
    s64 pos = crtf__telli64(fd), len = crtf__filelengthi64(fd);
    return pos < 0 || len < 0 ? -1 : pos >= len;
}
int WINAPI crtf__chsize_s(int fd, s64 size)
{
    fd_t *d = fd_get(fd);
    if (!d) return EBADF;
    s64 pos = raw_seek(d, 0, 1);
    if (pos < 0 || raw_seek(d, size, 0) < 0 || !k32f_SetEndOfFile(d->h)) { fail_w(); raw_seek(d, pos, 0); return TEB_ERRNO(teb()); }
    raw_seek(d, pos, 0);
    return 0;
}
int WINAPI crtf__chsize(int fd, long size) { int e = crtf__chsize_s(fd, size); if (e) { set_errno(e); return -1; } return 0; }
int WINAPI crtf__commit(int fd)
{
    fd_t *d = fd_get(fd);
    if (!d) return -1;
    return k32f_FlushFileBuffers(d->h) ? 0 : fail_w();
}

/* ==== streams ===================================================================== */
#define SMAGIC 0x504F5254u                                      /* "PORT" */
#define BUFSZ 4096
typedef struct stream {
    char *ptr; int cnt; char *base; int flag; int file; int charbuf; int bufsiz; char *tmpfname;   /* msvcrt's FILE */
    /* 0x30: msvcrt's _FILEX has a CRITICAL_SECTION here, and mingw-w64's
     * own _lock_file() (linked into programs) does EnterCriticalSection on
     * it for every stream outside _iob: leave it to them. */
    uptr crit[ON64(5, 6)];
    u32 magic;
    int mode;                         /* 0 idle, 1 reading (buf[pos..len) unread), 2 writing (buf[0..len) pending) */
    int pos, len, size;
    int ungot;                        /* ungetc() character or -1 */
    int eof, err, text, unbuffered;
    ulock_t lock;                     /* recursive: _lock_file */
    u32 owner; int depth;
    char *buf;
    struct stream *next;
} stream;
_Static_assert(__builtin_offsetof(stream, crit) == ON64(0x30, 0x20), "_FILEX lock at 0x30");
static stream *streams;
static ulock_t streams_lock;
static stream std[3];                                           /* what _iob[0..2] stand for */
static char std_buf[3][BUFSZ];
static u8 *iob_base;                                            /* msvcrt.c's _iob */
#define IOB_SIZE ON64(48, 32)                                    /* a FILE there */

static stream *S(void *f)
{
    u64 o = (u64)((u8 *)f - iob_base);
    stream *s = o < 3 * IOB_SIZE ? &std[o / IOB_SIZE] : f;
    if (!s || s->magic != SMAGIC) { set_errno(EBADF); return NULL; }
    return s;
}
static void std_text(int fd, int text) { if (fd >= 0 && fd < 3 && std[fd].file == fd) std[fd].text = text; }
static int s_is_con(stream *s) { return s->file >= 0 && s->file < MAX_FD && (fds[s->file].flags & FD_CON); }

static void s_lock(stream *s)
{
    u32 me = current_tid_u();
    if (s->owner == me) { s->depth++; return; }
    ulock(&s->lock);
    s->owner = me; s->depth = 1;
}
static void s_unlock(stream *s)
{
    if (--s->depth) return;
    s->owner = 0;
    uunlock(&s->lock);
}

static int s_flush_write(stream *s)
{
    if (s->mode != 2) return 0;
    int r = 0;
    if (s->len) {
        fd_t *d = fd_get(s->file);
        int w = d ? raw_write(d, s->buf, (u32)s->len) : -1;
        if (w != s->len) { s->err = 1; r = EOF; }
    }
    s->len = 0; s->mode = 0;
    return r;
}
/* Leave read mode: the descriptor goes back to where the reader is. */
static void s_drop_read(stream *s)
{
    if (s->mode != 1) return;
    fd_t *d = fd_get(s->file);
    if (d && (d->flags & FD_DEV)) return;                       /* what a pipe or the console gave cannot go back: keep it */
    s64 back = (s64)(s->len - s->pos) + (s->ungot >= 0 ? 1 : 0);
    if (d && back) raw_seek(d, -back, 1);
    s->pos = s->len = 0; s->ungot = -1; s->mode = 0;
}

static int s_getraw(stream *s)
{
    if (s->mode == 2) s_flush_write(s);
    if (s->mode != 1 || s->pos >= s->len) {
        fd_t *d = fd_get(s->file);
        if (!d) { s->err = 1; return EOF; }
        int got = raw_read(d, s->buf, (u32)s->size);
        s->mode = 1; s->pos = 0; s->len = got > 0 ? got : 0;
        if (got < 0) { s->err = 1; return EOF; }
        if (got == 0) { s->eof = 1; return EOF; }
    }
    return (u8)s->buf[s->pos++];
}
static int s_getc(stream *s)
{
    if (s->ungot >= 0) { int c = s->ungot; s->ungot = -1; return c; }
    int c = s_getraw(s);
    if (!s->text || c == EOF) return c;
    if (c == 0x1A) { s->eof = 1; if (s->mode == 1) s->pos--; return EOF; }
    if (c == '\r') {
        int n = s_getraw(s);
        if (n == '\n') return '\n';
        if (n != EOF) s->pos--;                                     /* (the buffer was just filled or holds it) */
        else s->eof = 0;
    }
    return c;
}
static int s_putraw(stream *s, char c)
{
    if (s->mode == 1) { s_drop_read(s); s->pos = s->len = 0; }
    s->mode = 2;
    s->buf[s->len++] = c;
    if (s->len >= s->size) return s_flush_write(s);
    return 0;
}
/* The end of an output call (the lock held): what must not stay in the buffer? */
static void s_after_write(stream *s, int nl)
{
    if (s->unbuffered || (nl && s_is_con(s))) s_flush_write(s);
}
static int s_putc(stream *s, int c)
{
    if (s->text && c == '\n' && !s_is_con(s) && s_putraw(s, '\r')) return EOF;
    if (s_putraw(s, (char)c)) return EOF;
    return (u8)c;
}

static void WINAPI flush_at_exit(void) { crtf_flushall(); }
void crtf_init(void *iob)
{
    iob_base = iob;
    u8 *pp = PEB_PARAMS(cur->peb);
    u16 rl = PP_LEN(pp, PP_RUNTIME);                               /* RuntimeData: a parent's descriptors */
    u8 *rd = (u8 *)PP_BUF(pp, PP_RUNTIME);
    u32 n = rd && rl >= 4 ? *(u32 *)rd : 0;
    const u32 w = n && n <= MAX_FD ? (rl >= 4 + 9 * n ? 8 : rl >= 4 + 5 * n ? 4 : 0) : 0;      /* a 32-bit parent's handles have 4 bytes */
    if (w)
        for (u32 i = 0; i < n; i++) {
            s64 wide = 0;
            memcpy(&wide, rd + 4 + n + w * i, w);
            const uptr h = (uptr)(w == 4 ? (s32)wide : wide);
            u8 f = rd[4 + i];
            if (!(f & 1) || h == ~(uptr)0 || !h || (i < 3 && h != std_handle(i))) continue;
            fds[i].h = (HANDLE)h;
            fds[i].flags = FD_OPEN | (f & 0x20 ? FD_APPEND : 0) | (f & 0x80 ? FD_TEXT : 0) | dev_flags((HANDLE)h);
        }
    for (int i = 0; i < 3; i++) {
        uptr h = std_handle(i);
        if (!(fds[i].flags & FD_OPEN) && h && h != ~(uptr)0) { fds[i].h = (HANDLE)h; fds[i].flags = FD_OPEN | FD_TEXT | dev_flags((HANDLE)h); }
        stream *s = &std[i];
        s->magic = SMAGIC; s->file = fds[i].flags & FD_OPEN ? i : -2; s->flag = i ? 2 : 1;
        s->buf = s->base = std_buf[i]; s->size = s->bufsiz = BUFSZ; s->ungot = -1; s->text = 1; s->unbuffered = i == 2;
        s->next = streams; streams = s;
    }
    TEB_LAST_ERROR(teb()) = 0;
    if (cur->n_onexit < MAX_ONEXIT) cur->onexit[cur->n_onexit++] = flush_at_exit;   /* first registered: runs last */
}
/* stdout's unfinished line, if stdout is the console (before the program waits, reads, or writes past the C runtime) */
void crtf_flush_console(void)
{
    stream *s = &std[1];
    if (s->magic != SMAGIC || s->mode != 2 || !s->len || !s_is_con(s)) return;
    if (s->lock.v && s->owner == current_tid_u()) return;       /* (we are inside an output call) */
    s_lock(s);
    s_flush_write(s);
    s_unlock(s);
}

static stream *s_new(int fd, int flags, int text)
{
    stream *s = proc_alloc(sizeof *s);
    char *b = proc_alloc(BUFSZ);
    if (!s || !b) { proc_free(s); proc_free(b); set_errno(ENOMEM); return NULL; }
    memset(s, 0, sizeof *s);
    s->magic = SMAGIC; s->file = fd; s->flag = flags; s->buf = b; s->size = BUFSZ; s->ungot = -1; s->text = text;
    s->base = b; s->bufsiz = BUFSZ; s->charbuf = 0;
    ulock(&streams_lock);
    s->next = streams; streams = s;
    uunlock(&streams_lock);
    return s;
}

/* "r", "w+", "ab", "rt", "wx", ", ccs=UTF-8" ... -> _open flags; -1 if bad */
static int parse_mode(const char *m, int *sflag)
{
    int o;
    switch (*m++) {
    case 'r': o = O_RDONLY; *sflag = 1; break;                  /* _IOREAD */
    case 'w': o = O_WRONLY | O_CREAT | O_TRUNC; *sflag = 2; break;   /* _IOWRT */
    case 'a': o = O_WRONLY | O_CREAT | O_APPEND; *sflag = 2; break;
    default: return -1;
    }
    for (; *m && *m != ','; m++) {
        if (*m == '+') { o = (o & ~3) | O_RDWR; *sflag = 0x80; }  /* _IORW */
        else if (*m == 'b') o |= O_BINARY;
        else if (*m == 't') o |= O_TEXT;
        else if (*m == 'x') o |= O_EXCL;
        else if (*m == 'D') o |= O_TEMPORARY;
    }
    return o;
}

void *crtf_fopen(const char *name, const char *mode)
{
    int sflag, o = name && mode ? parse_mode(mode, &sflag) : -1;
    if (o < 0) { set_errno(EINVAL); return NULL; }
    int fd = crtf__sopen(name, o, 0x40, 0x180);
    if (fd < 0) return NULL;
    stream *s = s_new(fd, sflag, (fds[fd].flags & FD_TEXT) != 0);
    if (!s) crtf__close(fd);
    return s;
}
void *WINAPI crtf__fsopen(const char *name, const char *mode, int sh)
{
    int sflag, o = name && mode ? parse_mode(mode, &sflag) : -1;
    if (o < 0) { set_errno(EINVAL); return NULL; }
    int fd = crtf__sopen(name, o, sh, 0x180);
    if (fd < 0) return NULL;
    stream *s = s_new(fd, sflag, (fds[fd].flags & FD_TEXT) != 0);
    if (!s) crtf__close(fd);
    return s;
}
void *WINAPI crtf__wfopen(const wchar *name, const wchar *mode)
{
    char p[1024], m[16];
    if (narrow(name, p, sizeof p) || narrow(mode, m, sizeof m)) return NULL;
    return crtf_fopen(p, m);
}
int WINAPI crtf_fopen_s(void **out, const char *name, const char *mode)
{
    if (!out) return EINVAL;
    *out = crtf_fopen(name, mode);
    return *out ? 0 : TEB_ERRNO(teb());
}
int WINAPI crtf__wfopen_s(void **out, const wchar *name, const wchar *mode)
{
    if (!out) return EINVAL;
    *out = crtf__wfopen(name, mode);
    return *out ? 0 : TEB_ERRNO(teb());
}
void *WINAPI crtf__fdopen(int fd, const char *mode)
{
    int sflag;
    if (!fd_get(fd) || !mode || parse_mode(mode, &sflag) < 0) { set_errno(EINVAL); return NULL; }
    int text = strchr(mode, 'b') ? 0 : strchr(mode, 't') ? 1 : (fds[fd].flags & FD_TEXT) != 0;
    return s_new(fd, sflag, text);
}
void *WINAPI crtf_tmpfile(void)
{
    char dir[1024], name[1024];
    if (!k32f_GetTempPathA(sizeof dir, dir) || !k32f_GetTempFileNameA(dir, "t", 0, name)) { fail_w(); return NULL; }
    int fd = crtf__sopen(name, O_RDWR | O_CREAT | O_TRUNC | O_BINARY | O_TEMPORARY, 0x40, 0x180);
    if (fd < 0) return NULL;
    stream *s = s_new(fd, 0x80, 0);
    if (!s) crtf__close(fd);
    return s;
}

int crtf_fflush(void *f)
{
    stream *s = S(f);
    if (!s) return EOF;
    s_lock(s);
    int r = s_flush_write(s);
    s_drop_read(s);
    s_unlock(s);
    return r;
}
void crtf_flushall(void)
{
    ulock(&streams_lock);
    for (stream *s = streams; s; s = s->next) { s_lock(s); s_flush_write(s); s_unlock(s); }
    uunlock(&streams_lock);
}

int crtf_fclose(void *f)
{
    stream *s = S(f);
    if (!s) return EOF;
    s_lock(s);
    int r = s_flush_write(s), is_std = s >= std && s < std + 3;
    s->magic = is_std ? SMAGIC : 0;
    s_unlock(s);
    if (is_std) {                                               /* fclose(stdout): the FILE stays, without a file */
        if (s->file >= 0 && crtf__close(s->file)) r = EOF;
        s->file = -2;
        return r;
    }
    ulock(&streams_lock);
    for (stream **pp = &streams; *pp; pp = &(*pp)->next) if (*pp == s) { *pp = s->next; break; }
    uunlock(&streams_lock);
    if (crtf__close(s->file)) r = EOF;
    proc_free(s->buf);
    proc_free(s);
    return r;
}

void *WINAPI crtf_freopen(const char *name, const char *mode, void *f)
{
    stream *s = S(f);
    int sflag, o = s && name && mode ? parse_mode(mode, &sflag) : -1;
    if (o < 0) { set_errno(EINVAL); return NULL; }
    int fd = s->file, std_ = s >= std && s < std + 3;
    crtf_fflush(f);
    if (fd >= 0) crtf__close(fd);
    int n = crtf__sopen(name, o, 0x40, 0x180);
    if (n < 0) { if (!std_) { s->file = -2; crtf_fclose(f); } else s->file = -2; return NULL; }
    if (fd >= 0 && n != fd) { crtf__dup2(n, fd); crtf__close(n); n = fd; }          /* the same descriptor as before */
    else if (fd >= 0 && fd < 3) STD_HANDLE(fd) = (uptr)fds[fd].h;
    s_lock(s);
    s->file = n; s->flag = sflag; s->text = (fds[n].flags & FD_TEXT) != 0; s->mode = 0; s->pos = s->len = 0; s->ungot = -1; s->eof = s->err = 0;
    s_unlock(s);
    return f;
}
void *WINAPI crtf__wfreopen(const wchar *name, const wchar *mode, void *f)
{
    char p[1024], m[16];
    return narrow(name, p, sizeof p) || narrow(mode, m, sizeof m) ? NULL : crtf_freopen(p, m, f);
}
int WINAPI crtf_freopen_s(void **out, const char *name, const char *mode, void *f) { *out = crtf_freopen(name, mode, f); return *out ? 0 : TEB_ERRNO(teb()); }
int WINAPI crtf__fileno(void *f) { stream *s = S(f); return s ? s->file : -1; }
void WINAPI crtf__lock_file(void *f) { stream *s = S(f); if (s) s_lock(s); }
void WINAPI crtf__unlock_file(void *f) { stream *s = S(f); if (s) s_unlock(s); }
int WINAPI crtf__fclose_nolock(void *f) { return crtf_fclose(f); }
/* The C++ runtime's filebuf reads through these; a count of 0 says that nothing is buffered there. */
int WINAPI crtf__get_stream_buffer_pointers(void *f, char ***base, char ***ptr, int **cnt)
{
    stream *s = S(f);
    if (!s) return EINVAL;
    if (base) *base = &s->base;
    if (ptr) *ptr = &s->ptr;
    if (cnt) *cnt = &s->cnt;
    return 0;
}
int WINAPI crtf__fcloseall(void)
{
    int n = 0;
    for (;;) {
        stream *s = streams;
        while (s && s >= std && s < std + 3) s = s->next;
        if (!s) return n;
        crtf_fclose(s);
        n++;
    }
}

size_t crtf_fwrite(const void *p, size_t sz, size_t n, void *f)
{
    stream *s = S(f);
    if (!s || !sz || !n) return 0;
    size_t total = sz * n, done = 0;
    const char *b = p;
    s_lock(s);
    if (!s->text && total >= (size_t)s->size) {                 /* big binary block: straight to the file */
        if (s->mode == 1) s_drop_read(s);
        if (!s_flush_write(s)) {
            fd_t *d = fd_get(s->file);
            while (d && done < total) {
                u32 k = total - done > 0x40000000 ? 0x40000000 : (u32)(total - done);
                int w = raw_write(d, b + done, k);
                if (w <= 0) { s->err = 1; break; }
                done += (size_t)w;
                if ((u32)w < k) { s->err = 1; break; }
            }
        }
    } else {
        int nl = 0;
        for (; done < total; done++) { if (b[done] == '\n') nl = 1; if (s_putc(s, (u8)b[done]) == EOF) { s->err = 1; break; } }
        s_after_write(s, nl);
    }
    s_unlock(s);
    return done / sz;
}

size_t WINAPI crtf_fread(void *p, size_t sz, size_t n, void *f)
{
    stream *s = S(f);
    if (!s || !sz || !n) return 0;
    size_t total = sz * n, done = 0;
    char *b = p;
    s_lock(s);
    if (!s->text) {
        if (s->ungot >= 0 && done < total) { b[done++] = (char)s->ungot; s->ungot = -1; }
        if (s->mode == 2) s_flush_write(s);
        if (s->mode == 1 && s->pos < s->len) {                  /* what is buffered */
            size_t k = (size_t)(s->len - s->pos) < total - done ? (size_t)(s->len - s->pos) : total - done;
            memcpy(b + done, s->buf + s->pos, k);
            s->pos += (int)k; done += k;
        }
        if (total - done >= (size_t)s->size) {                  /* the rest straight in */
            fd_t *d = fd_get(s->file);
            s->pos = s->len = 0; s->mode = 0;
            while (d && done < total) {
                u32 k = total - done > 0x40000000 ? 0x40000000 : (u32)(total - done);
                int got = raw_read(d, b + done, k);
                if (got < 0) { s->err = 1; break; }
                if (got == 0) { s->eof = 1; break; }
                done += (size_t)got;
            }
        }
    }
    while (done < total) {
        int c = s_getc(s);
        if (c == EOF) break;
        b[done++] = (char)c;
    }
    s_unlock(s);
    return done / sz;
}

int crtf_fgetc(void *f)
{
    stream *s = S(f);
    if (!s) return EOF;
    s_lock(s);
    int c = s_getc(s);
    s_unlock(s);
    return c;
}

int WINAPI crtf_ungetc(int c, void *f)
{
    stream *s = S(f);
    if (!s || c == EOF) return EOF;
    s_lock(s);
    int r = EOF;
    if (s->ungot < 0) { if (s->mode == 2) s_flush_write(s); s->ungot = (u8)c; s->eof = 0; r = (u8)c; if (!s->mode) s->mode = 1; }
    s_unlock(s);
    return r;
}

int crtf_feof(void *f) { stream *s = S(f); return s ? s->eof : 0; }
int crtf_ferror(void *f) { stream *s = S(f); return s ? s->err : 0; }
void WINAPI crtf_clearerr(void *f) { stream *s = S(f); if (s) s->eof = s->err = 0; }
int crtf_setvbuf(void *f, char *buf, int mode, size_t size)
{
    (void)buf; (void)size;
    stream *s = S(f);
    if (!s) return -1;
    s->unbuffered = mode == 4;                                  /* _IONBF */
    return 0;
}

/* The position the program sees (exact: the buffer holds the file's own bytes). */
static s64 s_tell(stream *s)
{
    fd_t *d = fd_get(s->file);
    if (!d) return -1;
    s64 pos = raw_seek(d, 0, 1);
    if (pos < 0) return -1;
    if (s->mode == 1) pos -= s->len - s->pos;
    if (s->mode == 2) pos += s->len;
    if (s->ungot >= 0) pos--;
    return pos;
}
s64 WINAPI crtf__ftelli64(void *f)
{
    stream *s = S(f);
    if (!s) return -1;
    s_lock(s);
    s64 r = s_tell(s);
    s_unlock(s);
    return r;
}
long WINAPI crtf_ftell(void *f) { s64 r = crtf__ftelli64(f); if (r > 0x7FFFFFFF) { set_errno(EINVAL); return -1; } return (long)r; }

int WINAPI crtf__fseeki64(void *f, s64 off, int whence)
{
    stream *s = S(f);
    if (!s || whence < 0 || whence > 2) { set_errno(EINVAL); return -1; }
    s_lock(s);
    int r = 0;
    if (whence == 1) { s64 p = s_tell(s); if (p < 0) r = -1; else { off += p; whence = 0; } }
    if (!r && s_flush_write(s)) r = -1;
    if (!r) {
        s->pos = s->len = 0; s->mode = 0; s->ungot = -1; s->eof = 0;
        fd_t *d = fd_get(s->file);
        if (!d || raw_seek(d, off, whence) < 0) r = -1;
    }
    s_unlock(s);
    return r;
}
int WINAPI crtf_fseek(void *f, long off, int whence) { return crtf__fseeki64(f, off, whence); }
void WINAPI crtf_rewind(void *f) { if (!crtf__fseeki64(f, 0, 0)) crtf_clearerr(f); }
int WINAPI crtf_fgetpos(void *f, s64 *pos) { s64 p = crtf__ftelli64(f); if (p < 0) return -1; *pos = p; return 0; }
int WINAPI crtf_fsetpos(void *f, const s64 *pos) { return crtf__fseeki64(f, *pos, 0); }

/* fprintf and friends on our streams */
typedef struct { stream *s; int nl; } psink;
static void psink_out(void *ctx, char c)
{
    psink *k = ctx;
    if (c == '\n') k->nl = 1;
    if (s_putc(k->s, (u8)c) == EOF) k->s->err = 1;
}
int crtf_vfprintf(void *f, const char *fmt, va_list ap, int exp3)
{
    stream *s = S(f);
    if (!s) return -1;
    psink k;
    k.s = s; k.nl = 0;
    s_lock(s);
    fmt_exp_digits = exp3 ? 3 : 2;
    int r = fmt_vformat(psink_out, &k, fmt, ap);
    fmt_exp_digits = 2;
    s_after_write(s, k.nl);
    int err = s->err;
    s_unlock(s);
    return err ? -1 : r;
}

/* ==== names ======================================================================== */
int WINAPI crtf_remove(const char *p)
{
    if (!p) { set_errno(EINVAL); return -1; }
    if (k32f_DeleteFileA(p)) return 0;
    return fail_w();
}
int WINAPI crtf__unlink(const char *p) { return crtf_remove(p); }
int WINAPI crtf_rename(const char *a, const char *b)
{
    if (!a || !b) { set_errno(EINVAL); return -1; }
    return k32f_MoveFileExA(a, b, 2 /* COPY_ALLOWED */) ? 0 : fail_w();
}
int WINAPI crtf__mkdir(const char *p) { return k32f_CreateDirectoryA(p, NULL) ? 0 : fail_w(); }
int WINAPI crtf__rmdir(const char *p) { return k32f_RemoveDirectoryA(p) ? 0 : fail_w(); }
int WINAPI crtf__chdir(const char *p) { return k32f_SetCurrentDirectoryA(p) ? 0 : fail_w(); }
char *WINAPI crtf__getcwd(char *buf, int size)
{
    char p[1024];
    u32 n = k32f_GetCurrentDirectoryA(sizeof p, p);
    if (!n || n >= sizeof p) { set_errno(ENOENT); return NULL; }
    if (!buf) {
        int need = (int)n + 1 > size ? (int)n + 1 : size;
        buf = proc_alloc((size_t)need);
        if (!buf) { set_errno(ENOMEM); return NULL; }
    } else if ((int)n + 1 > size) { set_errno(34); return NULL; }   /* ERANGE */
    memcpy(buf, p, n + 1);
    return buf;
}
int WINAPI crtf__getdrive(void)
{
    char p[1024];
    if (!k32f_GetCurrentDirectoryA(sizeof p, p)) return 0;
    return (p[0] | 32) - 'a' + 1;
}
char *WINAPI crtf__fullpath(char *out, const char *rel, size_t size)
{
    char p[1024];
    u32 n = k32f_GetFullPathNameA(rel && *rel ? rel : ".", sizeof p, p, NULL);
    if (!n || n >= sizeof p) { set_errno(ENOENT); return NULL; }
    if (!out) { out = proc_alloc(n + 1); if (!out) { set_errno(ENOMEM); return NULL; } size = n + 1; }
    if (n + 1 > size) { set_errno(34); return NULL; }
    memcpy(out, p, n + 1);
    return out;
}
int WINAPI crtf__access(const char *p, int mode)
{
    u32 a = p ? k32f_GetFileAttributesA(p) : 0xFFFFFFFFu;
    if (a == 0xFFFFFFFFu) return fail_w();
    if ((mode & 2) && (a & 1) && !(a & 0x10)) { set_errno(EACCES); return -1; }
    return 0;
}
int WINAPI crtf__get_errno(int *e) { if (!e) return EINVAL; *e = TEB_ERRNO(teb()); return 0; }

#define WRAP1(name, call) int WINAPI crtf_##name(const wchar *w) { char p[1024]; return narrow(w, p, sizeof p) ? -1 : call(p); }
WRAP1(_wremove, crtf_remove)
WRAP1(_wunlink, crtf_remove)
WRAP1(_wmkdir, crtf__mkdir)
WRAP1(_wrmdir, crtf__rmdir)
WRAP1(_wchdir, crtf__chdir)
int WINAPI crtf__waccess(const wchar *w, int m) { char p[1024]; return narrow(w, p, sizeof p) ? -1 : crtf__access(p, m); }
int WINAPI crtf__wrename(const wchar *a, const wchar *b)
{
    char p[1024], q[1024];
    return narrow(a, p, sizeof p) || narrow(b, q, sizeof q) ? -1 : crtf_rename(p, q);
}

/* ==== _stat ========================================================================== */
static s64 unix_time(u64 ft) { return ft > 116444736000000000ull ? (s64)((ft - 116444736000000000ull) / 10000000ull) : 0; }

typedef struct { u32 dev; u16 ino, mode; s16 nlink, uid, gid; u32 rdev; s64 size; s64 at, mt, ct; } st_all;
/* variant: 0 = _stat32 (36 bytes), 1 = _stat32i64 (48), 2 = _stat64i32 (48), 3 = _stat64 (56) */
static void st_out(const st_all *a, void *out, int v)
{
    u8 *o = out;
    memset(o, 0, v == 0 ? 36 : v == 3 ? 56 : 48);
    memcpy(o + 0, &a->dev, 4); memcpy(o + 4, &a->ino, 2); memcpy(o + 6, &a->mode, 2);
    memcpy(o + 8, &a->nlink, 2); memcpy(o + 16, &a->rdev, 4);
    s32 s32v, t32[3] = { (s32)a->at, (s32)a->mt, (s32)a->ct };
    switch (v) {
    case 0: s32v = (s32)a->size; memcpy(o + 20, &s32v, 4); memcpy(o + 24, t32, 12); break;
    case 1: memcpy(o + 24, &a->size, 8); memcpy(o + 32, t32, 12); break;
    case 2: s32v = (s32)a->size; memcpy(o + 20, &s32v, 4); memcpy(o + 24, &a->at, 24); break;
    default: memcpy(o + 24, &a->size, 8); memcpy(o + 32, &a->at, 24); break;
    }
}
static void st_fill(const f_info *i, const char *path, st_all *a)
{
    memset(a, 0, sizeof *a);
    int dir = (i->attr & 0x10) != 0;
    a->mode = (u16)(dir ? 0x4000 | 0555 : 0x8000 | 0444);
    if (!(i->attr & 1)) a->mode |= 0222;
    if (!dir && path) {
        size_t n = strlen(path);
        if (n >= 4 && (!stricmp_(path + n - 4, ".exe") || !stricmp_(path + n - 4, ".bat") ||
                       !stricmp_(path + n - 4, ".cmd") || !stricmp_(path + n - 4, ".com"))) a->mode |= 0111;
    }
    a->nlink = 1;
    a->size = dir ? 0 : (s64)i->size;
    a->at = unix_time(i->atime ? i->atime : i->mtime);
    a->mt = unix_time(i->mtime);
    a->ct = unix_time(i->ctime ? i->ctime : i->mtime);
}
static int do_stat(const char *path, void *out, int v)
{
    f_info i;
    char full[1024];
    if (!path) { set_errno(EINVAL); return -1; }
    u32 e = f_stat(path, &i);
    if (e) { set_errno(errno_of(e)); return -1; }
    st_all a;
    st_fill(&i, path, &a);
    if (k32f_GetFullPathNameA(path, sizeof full, full, NULL) && full[1] == ':')
        a.dev = a.rdev = (u32)((full[0] | 32) - 'a');
    st_out(&a, out, v);
    return 0;
}
static int do_fstat(int fd, void *out, int v)
{
    st_all a;
    memset(&a, 0, sizeof a);
    fd_t *d = fd_get(fd);
    if (!d) return -1;
    if (d->flags & FD_DEV) { a.mode = (d->flags & FD_CON ? 0x2000 : 0x1000) | 0666; a.nlink = 1; a.dev = a.rdev = (u32)fd; st_out(&a, out, v); return 0; }   /* _S_IFCHR, _S_IFIFO */
    f_info i;
    u32 e = f_fstat(d->h, &i);
    if (e) { set_errno(errno_of(e)); return -1; }
    st_fill(&i, NULL, &a);
    st_out(&a, out, v);
    return 0;
}
int WINAPI crtf__stat32(const char *p, void *o) { return do_stat(p, o, 0); }
int WINAPI crtf__stat32i64(const char *p, void *o) { return do_stat(p, o, 1); }
int WINAPI crtf__stat64i32(const char *p, void *o) { return do_stat(p, o, 2); }
int WINAPI crtf__stat64(const char *p, void *o) { return do_stat(p, o, 3); }
int WINAPI crtf__stat(const char *p, void *o) { return do_stat(p, o, ON64(2, 0)); }       /* x64 msvcrt: 64-bit time_t; the 32-bit one: 32 bits */
int WINAPI crtf__stati64(const char *p, void *o) { return do_stat(p, o, ON64(3, 1)); }
int WINAPI crtf__fstat32(int fd, void *o) { return do_fstat(fd, o, 0); }
int WINAPI crtf__fstat32i64(int fd, void *o) { return do_fstat(fd, o, 1); }
int WINAPI crtf__fstat64i32(int fd, void *o) { return do_fstat(fd, o, 2); }
int WINAPI crtf__fstat64(int fd, void *o) { return do_fstat(fd, o, 3); }
int WINAPI crtf__fstat(int fd, void *o) { return do_fstat(fd, o, ON64(2, 0)); }
int WINAPI crtf__fstati64(int fd, void *o) { return do_fstat(fd, o, ON64(3, 1)); }
int WINAPI crtf__wstat(const wchar *w, void *o) { char p[1024]; return narrow(w, p, sizeof p) ? -1 : do_stat(p, o, ON64(2, 0)); }
int WINAPI crtf__wstat64(const wchar *w, void *o) { char p[1024]; return narrow(w, p, sizeof p) ? -1 : do_stat(p, o, 3); }
int WINAPI crtf__wstati64(const wchar *w, void *o) { char p[1024]; return narrow(w, p, sizeof p) ? -1 : do_stat(p, o, ON64(3, 1)); }

/* ==== _findfirst / _findnext =========================================================== */
/* variant: 0 = _finddata32_t (280), 1 = 32i64 (288), 2 = 64i32 (296), 3 = 64 (304) */
static void fd_out(const f_info *i, void *out, int v)
{
    u8 *o = out;
    memset(o, 0, v == 0 ? 280 : v == 1 ? 288 : v == 2 ? 296 : 304);
    u32 attr = i->attr == 0x80 ? 0 : i->attr;                   /* _A_NORMAL is 0 */
    memcpy(o, &attr, 4);
    s64 t[3] = { unix_time(i->ctime), unix_time(i->atime ? i->atime : i->mtime), unix_time(i->mtime) };
    u32 sz32 = (u32)i->size;
    char *name;
    if (v <= 1) {
        s32 t32[3] = { (s32)t[0], (s32)t[1], (s32)t[2] };
        memcpy(o + 4, t32, 12);
        if (v == 0) { memcpy(o + 16, &sz32, 4); name = (char *)o + 20; }
        else { memcpy(o + 16, &i->size, 8); name = (char *)o + 24; }
    } else {
        memcpy(o + 8, t, 24);
        if (v == 2) { memcpy(o + 32, &sz32, 4); name = (char *)o + 36; }
        else { memcpy(o + 32, &i->size, 8); name = (char *)o + 40; }
    }
    strncpy(name, i->name, 259);
}
static s64 do_findfirst(const char *spec, void *out, int v)
{
    f_info i;
    HANDLE h;
    if (!spec) { set_errno(EINVAL); return -1; }
    u32 e = f_find_first(spec, &i, &h);
    if (e) { set_errno(errno_of(e)); return -1; }
    fd_out(&i, out, v);
    return (sptr)h;
}
static int do_findnext(s64 h, void *out, int v)
{
    f_info i;
    u32 e = f_find_next((HANDLE)h, &i);
    if (e) { set_errno(errno_of(e)); return -1; }
    fd_out(&i, out, v);
    return 0;
}
sptr WINAPI crtf__findfirst32(const char *s, void *o) { return do_findfirst(s, o, 0); }
sptr WINAPI crtf__findfirst32i64(const char *s, void *o) { return do_findfirst(s, o, 1); }
sptr WINAPI crtf__findfirst64i32(const char *s, void *o) { return do_findfirst(s, o, 2); }
sptr WINAPI crtf__findfirst64(const char *s, void *o) { return do_findfirst(s, o, 3); }
sptr WINAPI crtf__findfirst(const char *s, void *o) { return do_findfirst(s, o, ON64(2, 0)); }   /* x64 msvcrt */
sptr WINAPI crtf__findfirsti64(const char *s, void *o) { return do_findfirst(s, o, ON64(3, 1)); }
int WINAPI crtf__findnext32(sptr h, void *o) { return do_findnext(h, o, 0); }
int WINAPI crtf__findnext32i64(sptr h, void *o) { return do_findnext(h, o, 1); }
int WINAPI crtf__findnext64i32(sptr h, void *o) { return do_findnext(h, o, 2); }
int WINAPI crtf__findnext64(sptr h, void *o) { return do_findnext(h, o, 3); }
int WINAPI crtf__findnext(sptr h, void *o) { return do_findnext(h, o, ON64(2, 0)); }
int WINAPI crtf__findnexti64(sptr h, void *o) { return do_findnext(h, o, ON64(3, 1)); }
int WINAPI crtf__findclose(sptr h) { return k32f_FindClose((HANDLE)h) ? 0 : fail_w(); }

/* ==== the export table (names msvcrt.c does not have) ================================== */
#define X(n) { #n, (void *)crtf_##n }
const export_t crtfile_exports[] = {
    X(_access), X(_chdir), X(_chsize), X(_chsize_s), X(_close), X(_commit), X(_creat), X(_eof), X(_fdopen),
    X(_filelength), X(_filelengthi64), X(_findclose), X(_findfirst), X(_findfirst32), X(_findfirst32i64),
    X(_findfirst64), X(_findfirst64i32), X(_findfirsti64), X(_findnext), X(_findnext32), X(_findnext32i64),
    X(_findnext64), X(_findnext64i32), X(_findnexti64), X(_fseeki64), X(_fstat), X(_fstat32), X(_fstat32i64),
    X(_fstat64), X(_fstat64i32), X(_fstati64), X(_fsopen), X(_ftelli64), X(_fullpath), X(_getcwd), X(_getdrive),
    X(_lseek), X(_lseeki64), X(_mkdir), X(_open), X(_open_osfhandle), X(_rmdir), X(_sopen), X(_sopen_s), X(_stat),
    X(_stat32), X(_stat32i64), X(_stat64), X(_stat64i32), X(_stati64), X(_tell), X(_telli64), X(_unlink),
    X(_waccess), X(_wchdir), X(_wfopen), X(_wfopen_s), X(_wmkdir), X(_wopen), X(_wremove), X(_wrename), X(_wrmdir),
    X(_wstat), X(_wstat64), X(_wstati64), X(_wunlink), X(clearerr), X(fgetpos), X(fopen_s), X(fread), X(freopen),
    X(fseek), X(fsetpos), X(ftell), X(remove), X(rename), X(rewind), X(tmpfile), X(ungetc), X(_get_errno),
    X(_dup), X(_dup2), X(_pipe), X(_setmode), X(_isatty), X(_fileno), X(_wfreopen), X(freopen_s), X(_lock_file), X(_unlock_file),
    X(_fclose_nolock), X(_get_stream_buffer_pointers), X(_fcloseall), { "isatty", (void *)crtf__isatty }, { "setmode", (void *)crtf__setmode },
    { "fileno", (void *)crtf__fileno }, { "dup", (void *)crtf__dup }, { "dup2", (void *)crtf__dup2 }, { "_fflush_nolock", (void *)crtf_fflush },
    { "unlink", (void *)crtf__unlink }, { "access", (void *)crtf__access }, { "mkdir", (void *)crtf__mkdir },
    { "rmdir", (void *)crtf__rmdir }, { "chdir", (void *)crtf__chdir }, { "getcwd", (void *)crtf__getcwd },
    { "open", (void *)crtf__open }, { "close", (void *)crtf__close }, { "lseek", (void *)crtf__lseek },
    { "fdopen", (void *)crtf__fdopen }, { "_fseek_nolock", (void *)crtf_fseek }, { "_ftell_nolock", (void *)crtf_ftell },
    { "_fread_nolock", (void *)crtf_fread }, { "fgetpos64", (void *)crtf_fgetpos }, { "fsetpos64", (void *)crtf_fsetpos },
    { "_fseeko64", (void *)crtf__fseeki64 }, { "_ftello64", (void *)crtf__ftelli64 },
    { NULL, NULL }
};
