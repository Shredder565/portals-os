/*
 * winmm.c - winmm.dll for Windows programs (user mode, inside portals.dll):
 * waveOut* (playback), waveIn* (capture), PlaySound / sndPlaySound, the
 * multimedia timer (timeGetTime, timeSetEvent ...), joyGetPosEx and harmless answers for
 * MIDI, mixer, aux and MCI ("no such device").
 *
 * Sound goes to the kernel mixer through system calls 0x1C00.. (see
 * ../wave_abi.h); several programs (and several streams of one program)
 * play at the same time, mixed in the kernel.
 *
 * waveOut: every open device handle has a feeder thread (priority
 * TIME_CRITICAL, like winmm's own). waveOutWrite queues the header; the
 * feeder copies queued headers in order into the kernel stream's buffer
 * (blocking while it is full), records for each header the stream byte
 * position where it ends, and marks a header WHDR_DONE and sends WOM_DONE
 * when the kernel reports that the sound card has played up to that
 * position (the DMA position, not just "copied"). So WOM_DONE arrives in
 * queue order, at about the time the buffer has been heard. Callbacks:
 * CALLBACK_FUNCTION (called in the feeder thread, as on Windows, for
 * WOM_DONE; WOM_OPEN/WOM_CLOSE in the caller's thread), CALLBACK_EVENT,
 * CALLBACK_WINDOW (PostMessage MM_WOM_*), CALLBACK_THREAD (PostThreadMessage;
 * the Portals user32 delivers thread messages to the poster's own thread
 * for now). Loops (WHDR_BEGINLOOP/ENDLOOP, dwLoops), waveOutBreakLoop,
 * Pause/Restart, Reset (all buffers back as done), GetPosition (what was
 * heard, in bytes, samples or ms), Set/GetVolume (a handle: the stream's
 * left/right volume; a device id: the program's own volume).
 * waveIn: the same with a capture thread that fills queued buffers and
 * returns them with WIM_DATA.
 * PlaySound: WAV files (PCM 8/16/24/32-bit, float, WAVE_FORMAT_EXTENSIBLE)
 * from disk through the files API, from memory (SND_MEMORY), system sound
 * aliases (generated tones), SND_ASYNC / SND_SYNC / SND_LOOP / SND_NOSTOP /
 * SND_PURGE; one PlaySound sound per process at a time, like Windows.
 * Not yet: SND_RESOURCE (needs FindResource), the registry's sound scheme.
 * WASAPI/MMDevAPI and DirectSound use the same kernel streams: core/win32/mmdevapi.
 */
#include "../../../src/user/user.h"
#include "../wave_abi.h"
#include "../../xinput/gamepad_abi.h"

typedef u32 DWORD, UINT, MMRESULT;
typedef u16 WORD;
typedef int BOOL;
typedef khandle HANDLE;
typedef uptr DWORD_PTR;
typedef uptr UINT_PTR_;
#define TRUE 1
#define FALSE 0

USER_SYSCALL(NtSndOpen, 0x1C00);
USER_SYSCALL(NtSndWrite, 0x1C01);
USER_SYSCALL(NtSndRead, 0x1C02);
USER_SYSCALL(NtSndPos, 0x1C03);
USER_SYSCALL(NtSndWait, 0x1C04);
USER_SYSCALL(NtSndCtl, 0x1C05);
USER_SYSCALL(NtSndInfo, 0x1C06);
USER_SYSCALL(NtSndBeep, 0x1C07);
USER_SYSCALL(NtSndMaster, 0x1C08);
USER_SYSCALL(NtSndDevs, 0x1C09);
USER_SYSCALL(NtSndOpenOn, 0x1C0C);

#define MMSYSERR_NOERROR      0
#define MMSYSERR_ERROR        1
#define MMSYSERR_BADDEVICEID  2
#define MMSYSERR_ALLOCATED    4
#define MMSYSERR_INVALHANDLE  5
#define MMSYSERR_NODRIVER     6
#define MMSYSERR_NOMEM        7
#define MMSYSERR_NOTSUPPORTED 8
#define MMSYSERR_BADERRNUM    9
#define MMSYSERR_INVALFLAG    10
#define MMSYSERR_INVALPARAM   11
#define WAVERR_BADFORMAT      32
#define WAVERR_STILLPLAYING   33
#define WAVERR_UNPREPARED     34
#define WAVE_MAPPER           0xFFFFFFFFu
#define WAVE_FORMAT_QUERY     1
#define CALLBACK_TYPEMASK     0x00070000u
#define CALLBACK_NULL         0x00000000u
#define CALLBACK_WINDOW       0x00010000u
#define CALLBACK_THREAD       0x00020000u
#define CALLBACK_FUNCTION     0x00030000u
#define CALLBACK_EVENT        0x00050000u
#define WOM_OPEN  0x3BB
#define WOM_CLOSE 0x3BC
#define WOM_DONE  0x3BD
#define WIM_OPEN  0x3BE
#define WIM_CLOSE 0x3BF
#define WIM_DATA  0x3C0
#define WHDR_DONE      1
#define WHDR_PREPARED  2
#define WHDR_BEGINLOOP 4
#define WHDR_ENDLOOP   8
#define WHDR_INQUEUE   0x10
#define TIME_MS      1
#define TIME_SAMPLES 2
#define TIME_BYTES   4

typedef struct wavehdr {
    char *lpData;
    DWORD dwBufferLength, dwBytesRecorded;
    DWORD_PTR dwUser;
    DWORD dwFlags, dwLoops;
    struct wavehdr *lpNext;
    DWORD_PTR reserved;
} WAVEHDR;
typedef struct __attribute__((packed)) {
    WORD wFormatTag, nChannels;
    DWORD nSamplesPerSec, nAvgBytesPerSec;
    WORD nBlockAlign, wBitsPerSample, cbSize;
} WAVEFORMATEX;
typedef struct __attribute__((packed)) { UINT wType; DWORD u[2]; } MMTIME;
typedef void (WINAPI *wave_cb)(HANDLE h, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR p2);

/* ---- kernel32 / user32 functions (looked up once) --------------------------------- */
static void *k32(const char *n) { return find_export(find_dll("kernel32.dll"), n); }
static void *u32fn(const char *n) { const dll_t *d = find_dll("user32.dll"); return d ? find_export(d, n) : NULL; }
typedef HANDLE (WINAPI *CreateThread_t)(void *, size_t, DWORD (WINAPI *)(void *), void *, DWORD, DWORD *);
typedef HANDLE (WINAPI *CreateEventW_t)(void *, BOOL, BOOL, const wchar *);
typedef BOOL (WINAPI *Handle_t)(HANDLE);
typedef DWORD (WINAPI *Wait_t)(HANDLE, DWORD);
typedef BOOL (WINAPI *SetPrio_t)(HANDLE, int);
typedef HANDLE (WINAPI *CreateFileW_t)(const wchar *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
typedef BOOL (WINAPI *ReadFile_t)(HANDLE, void *, DWORD, DWORD *, void *);
typedef DWORD (WINAPI *GetFileSize_t)(HANDLE, DWORD *);
typedef BOOL (WINAPI *Post_t)(HANDLE, UINT, DWORD_PTR, DWORD_PTR);
typedef BOOL (WINAPI *PostT_t)(DWORD, UINT, DWORD_PTR, DWORD_PTR);
static struct {
    int ok;
    CreateThread_t CreateThread; CreateEventW_t CreateEventW; Handle_t SetEvent, CloseHandle;
    Wait_t WaitForSingleObject; SetPrio_t SetThreadPriority;
    CreateFileW_t CreateFileW; ReadFile_t ReadFile; GetFileSize_t GetFileSize;
} K;
static void kinit(void)
{
    if (K.ok) return;
    K.CreateThread = (CreateThread_t)k32("CreateThread");
    K.CreateEventW = (CreateEventW_t)k32("CreateEventW");
    K.SetEvent = (Handle_t)k32("SetEvent");
    K.CloseHandle = (Handle_t)k32("CloseHandle");
    K.WaitForSingleObject = (Wait_t)k32("WaitForSingleObject");
    K.SetThreadPriority = (SetPrio_t)k32("SetThreadPriority");
    K.CreateFileW = (CreateFileW_t)k32("CreateFileW");
    K.ReadFile = (ReadFile_t)k32("ReadFile");
    K.GetFileSize = (GetFileSize_t)k32("GetFileSize");
    K.ok = 1;
}
static void set_last_error(u32 e) { TEB_LAST_ERROR(teb()) = e; }

/* ---- formats ---------------------------------------------------------------------- */
static int parse_fmt(const WAVEFORMATEX *wf, snd_fmt *f)
{
    if (!wf) return -1;
    WAVEFORMATEX w;
    memcpy(&w, wf, sizeof w);
    int is_float = 0;
    if (w.wFormatTag == 0xFFFE) {                           /* WAVE_FORMAT_EXTENSIBLE: the SubFormat GUID */
        if (w.cbSize < 22) return -1;
        u32 sub;
        memcpy(&sub, (const u8 *)wf + 24, 4);
        if (sub == 3) is_float = 1;
        else if (sub != 1) return -1;
    } else if (w.wFormatTag == 3) is_float = 1;
    else if (w.wFormatTag != 1) return -1;
    if (is_float && w.wBitsPerSample != 32) return -1;
    if (!is_float && w.wBitsPerSample != 8 && w.wBitsPerSample != 16 && w.wBitsPerSample != 24 && w.wBitsPerSample != 32) return -1;
    if (w.nChannels < 1 || w.nChannels > 8 || w.nSamplesPerSec < 1000 || w.nSamplesPerSec > 192000) return -1;
    if (w.nBlockAlign != w.nChannels * w.wBitsPerSample / 8) return -1;
    f->rate = w.nSamplesPerSec; f->channels = w.nChannels; f->bits = w.wBitsPerSample;
    f->is_float = (u16)is_float; f->block = w.nBlockAlign;
    return 0;
}

/* waveOut / waveIn device numbers: 0 is the default device, the others follow in the order they came. NULL = how many. */
static UINT wave_dev(int in, UINT nth, snd_dev *out)
{
    snd_dev d;
    UINT n = 0;
    for (int pass = 0; pass < 2; pass++)
        for (u64 i = 0; KCALL(NtSndDevs, i, &d) == 0; i++) {
            if (!((d.dirs >> in) & 1) || (int)((d.deflt >> in) & 1) == pass) continue;
            if (out && n == nth) { *out = d; return 1; }
            n++;
        }
    return out ? 0 : n;
}
static int have_device(int capture)
{
    snd_info i;
    if (KCALL(NtSndInfo, &i) != 0) return 0;                      /* no kernel half */
    return capture ? (int)i.capture : (int)i.present;
}

/* ---- wave devices (in and out share this) ------------------------------------------ */
#define MAX_WAVE 32
typedef struct wdev {
    u32 magic;                      /* 'WOUT' or 'WIN_' */
    int in;
    UINT id;                        /* the device number it was opened with */
    u64 kh;
    snd_fmt f;
    u32 avg;                        /* bytes per second */
    u32 vol;                        /* waveOutSetVolume of this handle: left | right << 16 */
    u32 cbtype; DWORD_PTR cb, inst;
    ulock_t lk;
    WAVEHDR *head, *tail;           /* queued headers, in order (lpNext) */
    WAVEHDR *sub;                   /* out: next header to copy into the kernel; in: the one being filled */
    u32 sub_off;
    WAVEHDR *loop_start;
    u32 loops_left;
    u64 total;                      /* bytes given to the kernel since open/reset */
    HANDLE thread, wake, ack;
    u32 feeder_tid;
    volatile int quit, reset_req, started, stop_req;
} wdev;
static wdev *wave_tab[MAX_WAVE];
static u32 session_vol = 0xFFFFFFFFu;                       /* waveOutSetVolume(device id) */
static void apply_vol(wdev *w);
static ulock_t tab_lk;
#define MAGIC_OUT 0x54554F57u
#define MAGIC_IN  0x5F4E4957u

static wdev *wget(HANDLE h, int in)
{
    wdev *r = NULL;
    ulock(&tab_lk);
    for (int i = 0; i < MAX_WAVE; i++)
        if (wave_tab[i] && (HANDLE)wave_tab[i] == h && wave_tab[i]->in == in) { r = wave_tab[i]; break; }
    uunlock(&tab_lk);
    return r;
}

static void notify(wdev *w, UINT msg, DWORD_PTR p1)
{
    switch (w->cbtype) {
    case CALLBACK_FUNCTION: if (w->cb) ((wave_cb)w->cb)((HANDLE)w, msg, w->inst, p1, 0); break;
    case CALLBACK_EVENT:    if (w->cb) K.SetEvent((HANDLE)w->cb); break;
    case CALLBACK_WINDOW: { Post_t p = (Post_t)u32fn("PostMessageW"); if (p && w->cb) p((HANDLE)w->cb, msg, (DWORD_PTR)w, p1); break; }
    case CALLBACK_THREAD: { PostT_t p = (PostT_t)u32fn("PostThreadMessageW"); if (p) p((DWORD)w->cb, msg, (DWORD_PTR)w, p1); break; }
    }
}

static void set_sub(wdev *w, WAVEHDR *h)
{
    w->sub = h;
    w->sub_off = 0;
    if (h && (h->dwFlags & WHDR_BEGINLOOP) && h != w->loop_start) {
        w->loop_start = h;
        w->loops_left = h->dwLoops ? h->dwLoops : 1;
    }
}

/* the current header has been copied completely (lk held) */
static void advance(wdev *w)
{
    WAVEHDR *s = w->sub;
    s->reserved = w->total;                                 /* where it ends in the stream */
    if ((s->dwFlags & WHDR_ENDLOOP) && w->loop_start) {
        if (w->loops_left > 1) { w->loops_left--; w->sub = w->loop_start; w->sub_off = 0; return; }
        w->loop_start = NULL;
    }
    set_sub(w, s->lpNext);
}

/* Return every queued header as done (reset/stop), in order. */
static void flush_all(wdev *w)
{
    ulock(&w->lk);
    WAVEHDR *list = w->head;
    w->head = w->tail = NULL;
    w->sub = NULL; w->sub_off = 0; w->loop_start = NULL; w->loops_left = 0;
    uunlock(&w->lk);
    KCALL(NtSndCtl, w->kh, SNDCTL_RESET, 0, 0);
    ulock(&w->lk);
    w->total = 0;
    uunlock(&w->lk);
    while (list) {
        WAVEHDR *n = list->lpNext;
        list->dwFlags = (list->dwFlags & ~(u32)WHDR_INQUEUE) | WHDR_DONE;
        notify(w, w->in ? WIM_DATA : WOM_DONE, (DWORD_PTR)list);
        list = n;
    }
}

/* out: mark headers whose end has been played */
static void complete_played(wdev *w)
{
    snd_pos p;
    if (KCALL(NtSndPos, w->kh, &p) != 0) return;
    for (;;) {
        ulock(&w->lk);
        WAVEHDR *h = w->head;
        if (!h || h == w->sub || (w->loop_start && w->loops_left > 1 && h == w->loop_start) || p.played < h->reserved) {
            uunlock(&w->lk);
            return;
        }
        w->head = h->lpNext;
        if (!w->head) w->tail = NULL;
        h->dwFlags = (h->dwFlags & ~(u32)WHDR_INQUEUE) | WHDR_DONE;
        uunlock(&w->lk);
        notify(w, WOM_DONE, (DWORD_PTR)h);
    }
}

static DWORD WINAPI out_thread(void *arg)
{
    wdev *w = arg;
    w->feeder_tid = current_tid_u();
    for (;;) {
        ulock(&w->lk);
        if (w->quit) { uunlock(&w->lk); break; }
        if (w->reset_req) {
            w->reset_req = 0;
            uunlock(&w->lk);
            flush_all(w);
            K.SetEvent(w->ack);
            continue;
        }
        WAVEHDR *s = w->sub;
        const char *ptr = NULL;
        u32 left = 0;
        if (s) {
            ptr = s->lpData + w->sub_off;
            left = s->dwBufferLength - w->sub_off;
            if (left < w->f.block) { advance(w); uunlock(&w->lk); continue; }   /* (a partial frame at the end is dropped) */
        }
        uunlock(&w->lk);
        if (s) {
            u64 r = KCALL(NtSndWrite, w->kh, ptr, KA(left), 20);
            if (r == ~0ull) r = 0;
            ulock(&w->lk);
            if (w->sub == s && !w->reset_req) {
                w->sub_off += (u32)r;
                w->total += r;
                if (s->dwBufferLength - w->sub_off < w->f.block) advance(w);
            }
            uunlock(&w->lk);
        }
        complete_played(w);
        if (!s) {
            ulock(&w->lk);
            WAVEHDR *h = w->head;
            u64 target = h ? h->reserved : 0;
            uunlock(&w->lk);
            if (h) KCALL(NtSndWait, w->kh, target, 50);
            else K.WaitForSingleObject(w->wake, 200);
        }
    }
    return 0;
}

static DWORD WINAPI in_thread(void *arg)
{
    wdev *w = arg;
    w->feeder_tid = current_tid_u();
    for (;;) {
        ulock(&w->lk);
        if (w->quit) { uunlock(&w->lk); break; }
        if (w->reset_req) { w->reset_req = 0; uunlock(&w->lk); flush_all(w); K.SetEvent(w->ack); continue; }
        if (w->stop_req) {                                  /* waveInStop: the partly filled buffer goes back */
            w->stop_req = 0;
            WAVEHDR *h = w->head;
            if (h && h->dwBytesRecorded) {
                w->head = h->lpNext;
                if (!w->head) w->tail = NULL;
                h->dwFlags = (h->dwFlags & ~(u32)WHDR_INQUEUE) | WHDR_DONE;
                uunlock(&w->lk);
                notify(w, WIM_DATA, (DWORD_PTR)h);
            } else uunlock(&w->lk);
            K.SetEvent(w->ack);
            continue;
        }
        WAVEHDR *h = w->started ? w->head : NULL;
        uunlock(&w->lk);
        if (!h) { K.WaitForSingleObject(w->wake, 200); continue; }
        u32 room = h->dwBufferLength - h->dwBytesRecorded;
        u64 r = room >= w->f.block ? KCALL(NtSndRead, w->kh, h->lpData + h->dwBytesRecorded, KA(room), 50) : 0;
        if (r == ~0ull) r = 0;
        ulock(&w->lk);
        int full = 0;
        if (w->head == h && !w->reset_req) {
            h->dwBytesRecorded += (u32)r;
            w->total += r;
            if (h->dwBufferLength - h->dwBytesRecorded < w->f.block) {
                full = 1;
                w->head = h->lpNext;
                if (!w->head) w->tail = NULL;
                h->dwFlags = (h->dwFlags & ~(u32)WHDR_INQUEUE) | WHDR_DONE;
            }
        }
        uunlock(&w->lk);
        if (full) notify(w, WIM_DATA, (DWORD_PTR)h);
    }
    return 0;
}

static MMRESULT wave_open(HANDLE *ph, UINT dev, const WAVEFORMATEX *wf, DWORD_PTR cb, DWORD_PTR inst, DWORD flags, int in)
{
    kinit();
    snd_fmt f;
    snd_dev sd = { 0 };
    if (dev != WAVE_MAPPER && !wave_dev(in, dev, &sd)) return MMSYSERR_BADDEVICEID;
    if (!have_device(in)) return dev == WAVE_MAPPER ? MMSYSERR_NODRIVER : MMSYSERR_BADDEVICEID;
    if (parse_fmt(wf, &f)) return WAVERR_BADFORMAT;
    if (flags & WAVE_FORMAT_QUERY) return MMSYSERR_NOERROR;
    if (!ph) return MMSYSERR_INVALPARAM;
    u32 ct = flags & CALLBACK_TYPEMASK;
    if (ct != CALLBACK_NULL && ct != CALLBACK_WINDOW && ct != CALLBACK_THREAD && ct != CALLBACK_FUNCTION && ct != CALLBACK_EVENT)
        return MMSYSERR_INVALFLAG;
    wdev *w = proc_alloc(sizeof *w);
    if (!w) return MMSYSERR_NOMEM;
    memset(w, 0, sizeof *w);
    w->magic = in ? MAGIC_IN : MAGIC_OUT;
    w->in = in;
    w->f = f;
    w->avg = f.rate * f.block;
    w->cbtype = ct; w->cb = cb; w->inst = inst;
    u64 r = KCALL(NtSndOpenOn, KA(in), &f, KA((in ? 500 : 250)), &w->kh, KA((dev == WAVE_MAPPER || dev == 0 ? 0 : sd.id)));     /* number 0 follows the default device */
    w->id = dev == WAVE_MAPPER ? 0 : dev;
    if (r) { proc_free(w); return r == ~0ull ? MMSYSERR_NODRIVER : (MMRESULT)r; }
    int slot = -1;
    ulock(&tab_lk);
    for (int i = 0; i < MAX_WAVE; i++) if (!wave_tab[i]) { wave_tab[i] = w; slot = i; break; }
    uunlock(&tab_lk);
    if (slot < 0) { K.CloseHandle((HANDLE)w->kh); proc_free(w); return MMSYSERR_ALLOCATED; }
    w->wake = K.CreateEventW(NULL, FALSE, FALSE, NULL);
    w->ack = K.CreateEventW(NULL, FALSE, FALSE, NULL);
    w->thread = K.CreateThread(NULL, 0, in ? in_thread : out_thread, w, 0, NULL);
    if (!w->thread) {
        ulock(&tab_lk); wave_tab[slot] = NULL; uunlock(&tab_lk);
        K.CloseHandle((HANDLE)w->kh); proc_free(w);
        return MMSYSERR_NOMEM;
    }
    K.SetThreadPriority(w->thread, 15);                     /* THREAD_PRIORITY_TIME_CRITICAL */
    w->vol = 0xFFFFFFFFu;
    if (!in && session_vol != 0xFFFFFFFFu) apply_vol(w);
    *ph = (HANDLE)w;
    notify(w, in ? WIM_OPEN : WOM_OPEN, 0);
    return MMSYSERR_NOERROR;
}

static MMRESULT wave_close(HANDLE h, int in)
{
    wdev *w = wget(h, in);
    if (!w) return MMSYSERR_INVALHANDLE;
    ulock(&w->lk);
    int busy = w->head != NULL;
    uunlock(&w->lk);
    if (busy) return WAVERR_STILLPLAYING;
    if (current_tid_u() == w->feeder_tid) return MMSYSERR_ERROR;      /* not from inside its own callback */
    ulock(&tab_lk);
    for (int i = 0; i < MAX_WAVE; i++) if (wave_tab[i] == w) wave_tab[i] = NULL;
    uunlock(&tab_lk);
    w->quit = 1;
    KCALL(NtSndCtl, w->kh, SNDCTL_KICK, 0, 0);
    K.SetEvent(w->wake);
    K.WaitForSingleObject(w->thread, 5000);
    K.CloseHandle(w->thread);
    K.CloseHandle(w->wake);
    K.CloseHandle(w->ack);
    K.CloseHandle((HANDLE)w->kh);
    notify(w, in ? WIM_CLOSE : WOM_CLOSE, 0);
    w->magic = 0;
    proc_free(w);
    return MMSYSERR_NOERROR;
}

static MMRESULT wave_reset(HANDLE h, int in)
{
    wdev *w = wget(h, in);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (in) { KCALL(NtSndCtl, w->kh, SNDCTL_STOP, 0, 0); w->started = 0; }
    if (current_tid_u() == w->feeder_tid) { flush_all(w); return MMSYSERR_NOERROR; }
    ulock(&w->lk);
    w->reset_req = 1;
    uunlock(&w->lk);
    KCALL(NtSndCtl, w->kh, SNDCTL_KICK, 0, 0);
    K.SetEvent(w->wake);
    K.WaitForSingleObject(w->ack, 5000);
    return MMSYSERR_NOERROR;
}

static MMRESULT wave_prepare(HANDLE h, WAVEHDR *hdr, UINT cb, int in, int prepare)
{
    if (!wget(h, in)) return MMSYSERR_INVALHANDLE;
    if (!hdr || cb < sizeof(WAVEHDR) || !hdr->lpData) return MMSYSERR_INVALPARAM;
    if (prepare) { hdr->dwFlags |= WHDR_PREPARED; hdr->dwFlags &= ~(u32)WHDR_DONE; return MMSYSERR_NOERROR; }
    if (hdr->dwFlags & WHDR_INQUEUE) return WAVERR_STILLPLAYING;
    hdr->dwFlags &= ~(u32)WHDR_PREPARED;
    return MMSYSERR_NOERROR;
}

static MMRESULT wave_queue(HANDLE h, WAVEHDR *hdr, UINT cb, int in)
{
    wdev *w = wget(h, in);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (!hdr || cb < sizeof(WAVEHDR) || !hdr->lpData) return MMSYSERR_INVALPARAM;
    if (!(hdr->dwFlags & WHDR_PREPARED)) return WAVERR_UNPREPARED;
    if (hdr->dwFlags & WHDR_INQUEUE) return WAVERR_STILLPLAYING;
    hdr->dwFlags = (hdr->dwFlags & ~(u32)WHDR_DONE) | WHDR_INQUEUE;
    hdr->lpNext = NULL;
    hdr->reserved = 0;
    if (in) hdr->dwBytesRecorded = 0;
    ulock(&w->lk);
    if (w->tail) w->tail->lpNext = hdr; else w->head = hdr;
    w->tail = hdr;
    if (!in && !w->sub) set_sub(w, hdr);
    uunlock(&w->lk);
    K.SetEvent(w->wake);
    return MMSYSERR_NOERROR;
}

static MMRESULT wave_pos(HANDLE h, MMTIME *t, UINT cb, int in)
{
    wdev *w = wget(h, in);
    if (!w) return MMSYSERR_INVALHANDLE;
    if (!t || cb < 8) return MMSYSERR_INVALPARAM;
    snd_pos p;
    if (KCALL(NtSndPos, w->kh, &p)) return MMSYSERR_ERROR;
    u64 b = p.played;
    if (in) b = w->total;
    switch (t->wType) {
    case TIME_SAMPLES: t->u[0] = (DWORD)(b / w->f.block); break;
    case TIME_MS:      t->u[0] = (DWORD)(b * 1000 / w->avg); break;
    default:           t->wType = TIME_BYTES; t->u[0] = (DWORD)b; break;
    }
    return MMSYSERR_NOERROR;
}

static MMRESULT wave_caps(UINT_PTR_ dev, void *caps, UINT cb, int in, int wide);

/* ---- waveOut ------------------------------------------------------------------------ */
static UINT WINAPI waveOutGetNumDevs(void) { return wave_dev(0, 0, NULL); }
static MMRESULT WINAPI waveOutOpen(HANDLE *ph, UINT dev, const WAVEFORMATEX *wf, DWORD_PTR cb, DWORD_PTR inst, DWORD fl)
{ return wave_open(ph, dev, wf, cb, inst, fl, 0); }
static MMRESULT WINAPI waveOutClose(HANDLE h) { return wave_close(h, 0); }
static MMRESULT WINAPI waveOutPrepareHeader(HANDLE h, WAVEHDR *p, UINT cb) { return wave_prepare(h, p, cb, 0, 1); }
static MMRESULT WINAPI waveOutUnprepareHeader(HANDLE h, WAVEHDR *p, UINT cb) { return wave_prepare(h, p, cb, 0, 0); }
static MMRESULT WINAPI waveOutWrite(HANDLE h, WAVEHDR *p, UINT cb) { return wave_queue(h, p, cb, 0); }
static MMRESULT WINAPI waveOutReset(HANDLE h) { return wave_reset(h, 0); }
static MMRESULT WINAPI waveOutGetPosition(HANDLE h, MMTIME *t, UINT cb) { return wave_pos(h, t, cb, 0); }
static MMRESULT WINAPI waveOutPause(HANDLE h)
{ wdev *w = wget(h, 0); if (!w) return MMSYSERR_INVALHANDLE; KCALL(NtSndCtl, w->kh, SNDCTL_PAUSE, 0, 0); return 0; }
static MMRESULT WINAPI waveOutRestart(HANDLE h)
{ wdev *w = wget(h, 0); if (!w) return MMSYSERR_INVALHANDLE; KCALL(NtSndCtl, w->kh, SNDCTL_RESUME, 0, 0); return 0; }
static MMRESULT WINAPI waveOutBreakLoop(HANDLE h)
{
    wdev *w = wget(h, 0);
    if (!w) return MMSYSERR_INVALHANDLE;
    ulock(&w->lk);
    if (w->loop_start) w->loops_left = 1;
    uunlock(&w->lk);
    return 0;
}
/* Volume, as on Windows Vista and later: a handle's volume is that stream's;
 * a device id sets the program's own volume (its "session"), which scales
 * every stream of the program - not the master volume of the machine
 * ("sound vol" in the shell). Kernel streams get the product of both. */
static void apply_vol(wdev *w)
{
    u32 l = (w->vol & 0xFFFF) * (session_vol & 0xFFFF) / 0xFFFF, r = (w->vol >> 16) * (session_vol >> 16) / 0xFFFF;
    KCALL(NtSndCtl, w->kh, SNDCTL_SETVOL, KA((l | r << 16)), 0);
}
static MMRESULT WINAPI waveOutSetVolume(HANDLE h, DWORD vol)
{
    wdev *w = wget(h, 0);
    if (w) { w->vol = vol; apply_vol(w); return 0; }
    if ((uptr)h > 15 && (uptr)h != WAVE_MAPPER) return MMSYSERR_INVALHANDLE;
    session_vol = vol;
    ulock(&tab_lk);
    for (int i = 0; i < MAX_WAVE; i++) if (wave_tab[i] && !wave_tab[i]->in) apply_vol(wave_tab[i]);
    uunlock(&tab_lk);
    return 0;
}
static MMRESULT WINAPI waveOutGetVolume(HANDLE h, DWORD *vol)
{
    if (!vol) return MMSYSERR_INVALPARAM;
    wdev *w = wget(h, 0);
    if (w) { *vol = w->vol; return 0; }
    if ((uptr)h > 15 && (uptr)h != WAVE_MAPPER) return MMSYSERR_INVALHANDLE;
    *vol = session_vol;
    return 0;
}
static MMRESULT WINAPI waveOutGetDevCapsA(UINT_PTR_ dev, void *c, UINT cb) { return wave_caps(dev, c, cb, 0, 0); }
static MMRESULT WINAPI waveOutGetDevCapsW(UINT_PTR_ dev, void *c, UINT cb) { return wave_caps(dev, c, cb, 0, 1); }
static MMRESULT WINAPI waveOutGetID(HANDLE h, UINT *id) { wdev *w = wget(h, 0); if (!w) return MMSYSERR_INVALHANDLE; if (!id) return MMSYSERR_INVALPARAM; *id = w->id; return 0; }
static MMRESULT WINAPI waveOutNotSupported(HANDLE h, DWORD *p) { (void)h; (void)p; return MMSYSERR_NOTSUPPORTED; }
static MMRESULT WINAPI waveOutMessage(HANDLE h, UINT m, DWORD_PTR a, DWORD_PTR b) { (void)h; (void)m; (void)a; (void)b; return MMSYSERR_NOTSUPPORTED; }

/* ---- waveIn ---------------------------------------------------------------------------- */
static UINT WINAPI waveInGetNumDevs(void) { return wave_dev(1, 0, NULL); }
static MMRESULT WINAPI waveInOpen(HANDLE *ph, UINT dev, const WAVEFORMATEX *wf, DWORD_PTR cb, DWORD_PTR inst, DWORD fl)
{ return wave_open(ph, dev, wf, cb, inst, fl, 1); }
static MMRESULT WINAPI waveInClose(HANDLE h) { return wave_close(h, 1); }
static MMRESULT WINAPI waveInPrepareHeader(HANDLE h, WAVEHDR *p, UINT cb) { return wave_prepare(h, p, cb, 1, 1); }
static MMRESULT WINAPI waveInUnprepareHeader(HANDLE h, WAVEHDR *p, UINT cb) { return wave_prepare(h, p, cb, 1, 0); }
static MMRESULT WINAPI waveInAddBuffer(HANDLE h, WAVEHDR *p, UINT cb) { return wave_queue(h, p, cb, 1); }
static MMRESULT WINAPI waveInReset(HANDLE h) { return wave_reset(h, 1); }
static MMRESULT WINAPI waveInGetPosition(HANDLE h, MMTIME *t, UINT cb) { return wave_pos(h, t, cb, 1); }
static MMRESULT WINAPI waveInStart(HANDLE h)
{
    wdev *w = wget(h, 1);
    if (!w) return MMSYSERR_INVALHANDLE;
    KCALL(NtSndCtl, w->kh, SNDCTL_START, 0, 0);
    w->started = 1;
    K.SetEvent(w->wake);
    return 0;
}
static MMRESULT WINAPI waveInStop(HANDLE h)
{
    wdev *w = wget(h, 1);
    if (!w) return MMSYSERR_INVALHANDLE;
    KCALL(NtSndCtl, w->kh, SNDCTL_STOP, 0, 0);
    w->started = 0;
    if (current_tid_u() == w->feeder_tid) return 0;
    ulock(&w->lk);
    w->stop_req = 1;
    uunlock(&w->lk);
    KCALL(NtSndCtl, w->kh, SNDCTL_KICK, 0, 0);
    K.SetEvent(w->wake);
    K.WaitForSingleObject(w->ack, 5000);
    return 0;
}
static MMRESULT WINAPI waveInGetDevCapsA(UINT_PTR_ dev, void *c, UINT cb) { return wave_caps(dev, c, cb, 1, 0); }
static MMRESULT WINAPI waveInGetDevCapsW(UINT_PTR_ dev, void *c, UINT cb) { return wave_caps(dev, c, cb, 1, 1); }
static MMRESULT WINAPI waveInGetID(HANDLE h, UINT *id) { wdev *w = wget(h, 1); if (!w) return MMSYSERR_INVALHANDLE; if (!id) return MMSYSERR_INVALPARAM; *id = w->id; return 0; }
static MMRESULT WINAPI waveInMessage(HANDLE h, UINT m, DWORD_PTR a, DWORD_PTR b) { (void)h; (void)m; (void)a; (void)b; return MMSYSERR_NOTSUPPORTED; }

/* WAVEOUTCAPS / WAVEINCAPS (packed): wMid, wPid, vDriverVersion, szPname[32],
 * dwFormats, wChannels, wReserved1, (out only) dwSupport */
static MMRESULT wave_caps(UINT_PTR_ dev, void *caps, UINT cb, int in, int wide)
{
    snd_info i;
    snd_dev sd;
    UINT id = dev == WAVE_MAPPER || dev == 0xFFFFFFFFFFFFFFFFull ? 0 : dev < 256 ? (UINT)dev : wget((HANDLE)dev, in) ? wget((HANDLE)dev, in)->id : 0xFFFF;
    if (!wave_dev(in, id, &sd)) return MMSYSERR_BADDEVICEID;
    memcpy(i.desc, sd.desc, sizeof i.desc);
    if (!caps) return MMSYSERR_INVALPARAM;
    u8 b[84];
    memset(b, 0, sizeof b);
    int nl = wide ? 64 : 32, size = 8 + nl + 8 + (in ? 0 : 4);
    *(u16 *)b = 1;                                          /* MM_MICROSOFT */
    *(u16 *)(b + 2) = in ? 101 : 100;                       /* MM_WAVE_MAPPER-ish product ids */
    *(u32 *)(b + 4) = 0x0100;
    char name[32];
    fmt_snprintf(name, sizeof name, "%s", i.desc);
    for (int k = 0; k < 31 && name[k]; k++) { if (wide) ((u16 *)(b + 8))[k] = (u8)name[k]; else b[8 + k] = (u8)name[k]; }
    *(u32 *)(b + 8 + nl) = 0xFFFFF;                         /* WAVE_FORMAT_1M08 .. 96S16 */
    *(u16 *)(b + 12 + nl) = 2;
    if (!in) *(u32 *)(b + 16 + nl) = 0x4 | 0x8 | 0x20;     /* WAVECAPS_VOLUME | LRVOLUME | SAMPLEACCURATE */
    memcpy(caps, b, cb < (UINT)size ? cb : (UINT)size);
    return MMSYSERR_NOERROR;
}

static const char *const mm_err[] = {
    "The specified command was carried out.", "Undefined external error.", "A device ID has been used that is out of range for your system.",
    "The driver was not enabled.", "The specified device is already in use.", "The device handle specified is invalid.",
    "There is no driver installed on your system.", "There is not enough memory available for this task.",
    "This function is not supported.", "An error number was specified that is not defined in the system.",
    "An invalid flag was passed to a system function.", "An invalid parameter was passed to a system function.",
};
static const char *err_text(UINT e)
{
    if (e < sizeof mm_err / sizeof mm_err[0]) return mm_err[e];
    if (e == WAVERR_BADFORMAT) return "The specified format is not supported or cannot be translated.";
    if (e == WAVERR_STILLPLAYING) return "Cannot perform this operation while media data is still playing.";
    if (e == WAVERR_UNPREPARED) return "The wave header was not prepared.";
    return NULL;
}
static MMRESULT WINAPI waveGetErrorTextA(UINT e, char *s, UINT n)
{
    const char *t = err_text(e);
    if (!s || !n) return MMSYSERR_INVALPARAM;
    if (!t) { s[0] = 0; return MMSYSERR_BADERRNUM; }
    UINT k = 0;
    for (; t[k] && k + 1 < n; k++) s[k] = t[k];
    s[k] = 0;
    return 0;
}
static MMRESULT WINAPI waveGetErrorTextW(UINT e, wchar *s, UINT n)
{
    const char *t = err_text(e);
    if (!s || !n) return MMSYSERR_INVALPARAM;
    if (!t) { s[0] = 0; return MMSYSERR_BADERRNUM; }
    UINT k = 0;
    for (; t[k] && k + 1 < n; k++) s[k] = (u8)t[k];
    s[k] = 0;
    return 0;
}

/* ---- PlaySound ------------------------------------------------------------------------------ */
#define SND_ASYNC     0x0001
#define SND_NODEFAULT 0x0002
#define SND_MEMORY    0x0004
#define SND_LOOP      0x0008
#define SND_NOSTOP    0x0010
#define SND_PURGE     0x0040
#define SND_ALIAS     0x00010000
#define SND_FILENAME  0x00020000
#define SND_RESOURCE  0x00040004
#define SND_ALIAS_ID  0x00110000

static struct {
    ulock_t lk;
    HANDLE thread;
    u64 kh;
    volatile int stop, playing;
    u8 *owned;                                              /* file data or copy for SND_ASYNC */
    snd_fmt f;
    const u8 *data; u32 len;
    int loop;
} ps;

/* RIFF/WAVE: the fmt and data chunks */
static int parse_wav(const u8 *p, u64 n, snd_fmt *f, const u8 **data, u32 *len)
{
    if (n < 12 || memcmp(p, "RIFF", 4) || memcmp(p + 8, "WAVE", 4)) return -1;
    u32 riff = *(const u32 *)(p + 4);
    if (riff + 8ull < n) n = riff + 8ull;
    int have_fmt = 0;
    u64 o = 12;
    while (o + 8 <= n) {
        u32 sz = *(const u32 *)(p + o + 4);
        const u8 *c = p + o + 8;
        u64 avail = n - o - 8;
        if (!memcmp(p + o, "fmt ", 4)) {
            if (sz < 16 || sz > avail) return -1;
            u8 tmp[40];
            memset(tmp, 0, sizeof tmp);
            memcpy(tmp, c, sz < 40 ? sz : 40);
            if (parse_fmt((const WAVEFORMATEX *)tmp, f)) return -2;
            have_fmt = 1;
        } else if (!memcmp(p + o, "data", 4)) {
            if (!have_fmt) return -1;
            *data = c;
            *len = (u32)(sz < avail ? sz : avail);
            *len -= *len % f->block;
            return 0;
        }
        o += 8 + (u64)sz + (sz & 1);
    }
    return -1;
}

/* Play ps.data once (or looping) on a new stream; returns when done or stopped. */
static void ps_play(void)
{
    u64 kh = 0;
    if (KCALL(NtSndOpen, 0, &ps.f, 250, &kh)) return;
    ulock(&ps.lk);
    ps.kh = kh;
    int stop = ps.stop;
    uunlock(&ps.lk);
    u64 total = 0;
    while (!stop) {
        u32 off = 0;
        while (off < ps.len && !ps.stop) {
            u64 r = KCALL(NtSndWrite, kh, ps.data + off, KA((ps.len - off)), 100);
            if (r == ~0ull) { ps.stop = 1; break; }
            off += (u32)r;
            total += r;
        }
        if (!ps.loop || ps.stop) break;
    }
    while (!ps.stop) {
        u64 r = KCALL(NtSndWait, kh, total, 100);
        if (r == 0) break;
    }
    ulock(&ps.lk);
    ps.kh = 0;
    uunlock(&ps.lk);
    K.CloseHandle((HANDLE)kh);
}

static DWORD WINAPI ps_thread(void *arg)
{
    (void)arg;
    ps_play();
    ps.playing = 0;
    return 0;
}

static void ps_stop(void)
{
    ulock(&ps.lk);
    ps.stop = 1;
    if (ps.kh) KCALL(NtSndCtl, ps.kh, SNDCTL_KICK, 0, 0);
    HANDLE t = ps.thread;
    ps.thread = NULL;
    uunlock(&ps.lk);
    if (t) { K.WaitForSingleObject(t, 5000); K.CloseHandle(t); }
    if (ps.owned) { proc_free(ps.owned); ps.owned = NULL; }
    ps.playing = 0;
}

static u8 *read_file(const wchar *name, u64 *n)
{
    HANDLE f = K.CreateFileW(name, 0x80000000u, 1, NULL, 3, 0, NULL);
    if (f == (HANDLE)~0ull || !f) return NULL;
    DWORD hi = 0, sz = K.GetFileSize(f, &hi);
    u8 *b = NULL;
    if (!hi && sz != 0xFFFFFFFFu && sz <= 64u << 20 && (b = proc_alloc(sz ? sz : 1))) {
        DWORD got = 0;
        if (!K.ReadFile(f, b, sz, &got, NULL) || got != sz) { proc_free(b); b = NULL; }
        else *n = sz;
    }
    K.CloseHandle(f);
    return b;
}

/* System sounds: Portals has no sound scheme yet, so they are tones (MessageBeep types). */
static int alias_type(const wchar *n)
{
    static const struct { const char *name; int type; } a[] = {
        { "SystemAsterisk", 0x40 }, { "SystemExclamation", 0x30 }, { "SystemHand", 0x10 }, { "SystemQuestion", 0x20 },
        { "SystemDefault", 0 }, { ".Default", 0 }, { "SystemStart", 0x40 }, { "SystemExit", 0x40 },
        { "SystemNotification", 0x40 }, { "MailBeep", 0 }, { "Notification.Default", 0 },
    };
    if (!n) return -1;
    for (u32 i = 0; i < sizeof a / sizeof a[0]; i++) {
        const char *s = a[i].name;
        int k = 0;
        while (s[k] && n[k] && tolower_((u8)s[k]) == tolower_(n[k] < 128 ? n[k] : 0)) k++;
        if (!s[k] && !n[k]) return a[i].type;
    }
    return -1;
}

static BOOL WINAPI PlaySoundW(const wchar *name, HANDLE mod, DWORD flags)
{
    (void)mod;
    kinit();
    if ((flags & SND_NOSTOP) && ps.playing) return FALSE;
    ps_stop();
    if (!name || (flags & SND_PURGE)) return TRUE;
    if (!have_device(0)) return FALSE;
    if ((flags & SND_ALIAS_ID) == SND_ALIAS_ID) {             /* SND_ALIAS_SYSTEM* ids: 'S' | 'x' << 8 */
        u32 id = (u32)(uptr)name, t = (id >> 8) & 0xFF;
        int ty = t == '*' ? 0x40 : t == '!' ? 0x30 : t == 'H' ? 0x10 : t == '?' ? 0x20 : 0;
        KCALL(NtSndBeep, KA(ty), 0, KA((SNDBEEP_MSGBEEP | ((flags & SND_ASYNC) ? SNDBEEP_ASYNC : 0))));
        return TRUE;
    }
    if ((flags & SND_RESOURCE) == SND_RESOURCE) { set_last_error(50); return FALSE; }   /* not yet */
    const u8 *p = NULL;
    u64 n = 0;
    u8 *file = NULL;
    if (flags & SND_MEMORY) {
        p = (const u8 *)name;
        n = 12 + 8ull + *(const u32 *)(p + 4);
    } else {
        int ty = (flags & SND_FILENAME) ? -1 : alias_type(name);
        if (ty >= 0) {
            KCALL(NtSndBeep, KA(ty), 0, KA((SNDBEEP_MSGBEEP | ((flags & SND_ASYNC) ? SNDBEEP_ASYNC : 0))));
            return TRUE;
        }
        if (!(flags & SND_ALIAS)) file = read_file(name, &n);
        p = file;
    }
    snd_fmt f;
    const u8 *data = NULL;
    u32 len = 0;
    if (!p || parse_wav(p, n, &f, &data, &len)) {
        if (file) proc_free(file);
        if (!(flags & SND_NODEFAULT))
            KCALL(NtSndBeep, 0, 0, KA((SNDBEEP_MSGBEEP | ((flags & SND_ASYNC) ? SNDBEEP_ASYNC : 0))));
        set_last_error(2);
        return FALSE;
    }
    if ((flags & SND_ASYNC) && !file) {                     /* keep our own copy of the sound */
        u8 *c = proc_alloc(len ? len : 1);
        if (!c) return FALSE;
        memcpy(c, data, len);
        data = c;
        file = c;
    }
    ulock(&ps.lk);
    ps.f = f; ps.data = data; ps.len = len;
    ps.loop = (flags & SND_LOOP) && (flags & SND_ASYNC);
    ps.stop = 0;
    ps.owned = file;
    ps.playing = 1;
    uunlock(&ps.lk);
    if (flags & SND_ASYNC) {
        HANDLE t = K.CreateThread(NULL, 0, ps_thread, NULL, 0, NULL);
        if (!t) { ps_stop(); return FALSE; }
        K.SetThreadPriority(t, 2);                          /* THREAD_PRIORITY_HIGHEST */
        ulock(&ps.lk);
        ps.thread = t;
        uunlock(&ps.lk);
        return TRUE;
    }
    ps_play();
    ps.playing = 0;
    if (ps.owned) { proc_free(ps.owned); ps.owned = NULL; }
    return TRUE;
}

static wchar *to_w(const char *s, wchar *buf, int n)
{
    size_t k = utf8_to_utf16(s, strlen(s), buf, (size_t)n - 1);
    buf[k] = 0;
    return buf;
}
static BOOL WINAPI PlaySoundA(const char *name, HANDLE mod, DWORD flags)
{
    wchar w[300];
    if (!name || (flags & SND_MEMORY) || (flags & SND_ALIAS_ID) == SND_ALIAS_ID || (flags & SND_RESOURCE) == SND_RESOURCE)
        return PlaySoundW((const wchar *)name, mod, flags);
    return PlaySoundW(to_w(name, w, 300), mod, flags);
}
static BOOL WINAPI sndPlaySoundW(const wchar *name, UINT flags) { return PlaySoundW(name, NULL, flags & 0xFF); }
static BOOL WINAPI sndPlaySoundA(const char *name, UINT flags) { return PlaySoundA(name, NULL, flags & 0xFF); }

/* ---- the multimedia timer --------------------------------------------------------------------- */
typedef void (WINAPI *time_cb)(UINT id, UINT msg, DWORD_PTR user, DWORD_PTR a, DWORD_PTR b);
#define MAX_TIMERS 16
static struct mmtimer { volatile int used, kill; UINT delay, flags; time_cb cb; DWORD_PTR user; HANDLE thread; u32 tid; } timers[MAX_TIMERS];
static ulock_t timer_lk;

static DWORD WINAPI WINAPI_timeGetTime(void) { return (DWORD)tick_ms(); }
static MMRESULT WINAPI timeBeginPeriod(UINT p) { return p ? 0 : 97; }   /* TIMERR_NOCANDO for 0 */
static MMRESULT WINAPI timeEndPeriod(UINT p) { return p ? 0 : 97; }
static MMRESULT WINAPI timeGetDevCaps(UINT *tc, UINT cb) { if (!tc || cb < 8) return 97; tc[0] = 1; tc[1] = 1000000; return 0; }
static MMRESULT WINAPI timeGetSystemTime(MMTIME *t, UINT cb) { if (!t || cb < 8) return 97; t->wType = TIME_MS; t->u[0] = (DWORD)tick_ms(); return 0; }

static DWORD WINAPI timer_thread(void *arg)
{
    struct mmtimer *t = arg;
    UINT id = (UINT)(t - timers) + 1;
    u64 due = tick_ms() + t->delay;
    while (!t->kill) {
        u64 now = tick_ms();
        if (now < due) { sys_sleep(due - now > 50 ? 50 : due - now); continue; }
        if (t->kill) break;
        UINT kind = t->flags & 0xF0;
        if (kind == 0x10) K.SetEvent((HANDLE)t->cb);                         /* TIME_CALLBACK_EVENT_SET */
        else if (kind == 0x20) { K.SetEvent((HANDLE)t->cb); }               /* EVENT_PULSE (auto-reset events behave alike) */
        else t->cb(id, 0, t->user, 0, 0);
        if (!(t->flags & 1)) break;                                          /* TIME_ONESHOT */
        due += t->delay ? t->delay : 1;
        if (tick_ms() > due + 1000) due = tick_ms();                         /* far behind: do not burst */
    }
    ulock(&timer_lk);
    if (t->kill || !(t->flags & 1)) { K.CloseHandle(t->thread); t->used = 0; }
    uunlock(&timer_lk);
    return 0;
}

static UINT WINAPI timeSetEvent(UINT delay, UINT res, time_cb cb, DWORD_PTR user, UINT flags)
{
    (void)res;
    kinit();
    if (!cb) return 0;
    ulock(&timer_lk);
    int i = 0;
    for (; i < MAX_TIMERS && timers[i].used; i++) {}
    if (i == MAX_TIMERS) { uunlock(&timer_lk); return 0; }
    struct mmtimer *t = &timers[i];
    t->used = 1; t->kill = 0; t->delay = delay; t->flags = flags; t->cb = cb; t->user = user;
    t->thread = K.CreateThread(NULL, 0, timer_thread, t, 0, NULL);
    if (!t->thread) { t->used = 0; uunlock(&timer_lk); return 0; }
    K.SetThreadPriority(t->thread, 15);
    uunlock(&timer_lk);
    return (UINT)i + 1;
}

static MMRESULT WINAPI timeKillEvent(UINT id)
{
    if (id < 1 || id > MAX_TIMERS || !timers[id - 1].used) return 97;
    timers[id - 1].kill = 1;
    return 0;
}

/* ---- devices Portals does not have yet: MIDI, mixer, aux, joystick, MCI ---------------------------- */
static UINT WINAPI zero_devs(void) { return 0; }
static MMRESULT WINAPI bad_device4(uptr a, uptr b, uptr c, uptr d) { (void)a; (void)b; (void)c; (void)d; return MMSYSERR_BADDEVICEID; }
/* ---- joysticks: the kernel's list of game controllers (drivers/input/gamepad_sys.c) ---- */
USER_SYSCALL(MmGamepad, 0x1E60);
#define JOYERR_PARMS 165
#define JOYERR_UNPLUGGED 167
typedef struct { DWORD dwSize, dwFlags, dwXpos, dwYpos, dwZpos, dwRpos, dwUpos, dwVpos, dwButtons, dwButtonNumber, dwPOV, r1, r2; } JOYINFOEX_;
static int joy_info(u64 id, pad_info *i) { return id < 16 && KCALL(MmGamepad, KA(PADOP_ENUM), id, i, 0ull) == 0; }
static UINT WINAPI joyGetNumDevs(void) { return 16; }            /* how many there could be, as on Windows */
/* winmm's six axes: X Y Z R U V. R is Rz; a pad without Rz (Xbox) has its right stick on U and R. */
static void joy_axes(const pad_info *i, const pad_state *s, DWORD *a)
{
    int rz = (i->axis_mask >> PAD_AX_RZ) & 1;
    a[0] = s->ax[PAD_AX_X]; a[1] = s->ax[PAD_AX_Y]; a[2] = s->ax[PAD_AX_Z];
    a[3] = s->ax[rz ? PAD_AX_RZ : PAD_AX_RY]; a[4] = s->ax[PAD_AX_RX]; a[5] = rz ? s->ax[PAD_AX_RY] : 0;
    if (!((i->axis_mask >> PAD_AX_Z) & 1) && ((i->axis_mask >> PAD_AX_S0) & 1)) a[2] = s->ax[PAD_AX_S0];      /* a throttle */
}
static MMRESULT WINAPI joyGetPosEx(UINT id, JOYINFOEX_ *j)
{
    pad_info i; pad_state s;
    if (!j || j->dwSize < sizeof *j) return JOYERR_PARMS;
    if (id >= 16) return JOYERR_PARMS;
    if (!joy_info(id, &i) || KCALL(MmGamepad, KA(PADOP_STATE), KA(i.id), &s, 0ull)) return JOYERR_UNPLUGGED;
    DWORD a[6];
    joy_axes(&i, &s, a);
    j->dwXpos = a[0]; j->dwYpos = a[1]; j->dwZpos = a[2]; j->dwRpos = a[3]; j->dwUpos = a[4]; j->dwVpos = a[5];
    j->dwButtons = s.buttons;
    j->dwButtonNumber = 0;
    for (u32 b = s.buttons; b; b &= b - 1) j->dwButtonNumber++;
    j->dwPOV = i.npov && s.pov[0] >= 0 ? (DWORD)s.pov[0] : 0xFFFF;
    return 0;
}
static MMRESULT WINAPI joyGetPos(UINT id, DWORD *o)              /* JOYINFO: x, y, z, buttons */
{
    JOYINFOEX_ j = { .dwSize = sizeof j };
    if (!o) return MMSYSERR_INVALPARAM;
    MMRESULT r = joyGetPosEx(id, &j);
    if (r) return r;
    o[0] = j.dwXpos; o[1] = j.dwYpos; o[2] = j.dwZpos; o[3] = j.dwButtons & 15;
    return 0;
}
static MMRESULT joy_caps(u64 id, u8 *c, UINT cb, int wide)
{
    pad_info i;
    u32 need = wide ? 728 : 404, n = wide ? 64 : 32;             /* JOYCAPSW / JOYCAPSA */
    if (!c || cb < 4) return JOYERR_PARMS;
    if (id == (u64)-1) id = 0;
    if (id >= 16) return MMSYSERR_NODRIVER;
    if (!joy_info(id, &i)) return JOYERR_PARMS;
    u8 b[728];
    memset(b, 0, sizeof b);
    *(u16 *)b = i.vid; *(u16 *)(b + 2) = i.pid;
    if (wide) for (int k = 0; k < 31 && i.name[k]; k++) ((wchar *)(b + 4))[k] = (u8)i.name[k];
    else memcpy(b + 4, i.name, 31);
    u32 *v = (u32 *)(b + 4 + n);
    int rz = (i.axis_mask >> PAD_AX_RZ) & 1, naxes = i.naxes > 6 ? 6 : i.naxes;
    u32 caps = 0;
    if (i.axis_mask & (1u << PAD_AX_Z | 1u << PAD_AX_S0)) caps |= 1;             /* JOYCAPS_HASZ, HASR, HASU, HASV, HASPOV, POV4DIR, POVCTS */
    if (rz || (i.axis_mask >> PAD_AX_RY & 1)) caps |= 2;
    if (i.axis_mask >> PAD_AX_RX & 1) caps |= 4;
    if (rz && (i.axis_mask >> PAD_AX_RY & 1)) caps |= 8;
    if (i.npov) caps |= 0x10 | 0x20;
    u32 vals[19] = { 0, 65535, 0, 65535, 0, 65535, (u32)i.nbtn, 10, 1000, 0, 65535, 0, 65535, 0, 65535, caps, 6, (u32)naxes, 32 };
    memcpy(v, vals, sizeof vals);
    if (cb > need) cb = need;
    memcpy(c, b, cb);
    return 0;
}
static MMRESULT WINAPI joyGetDevCapsA(uptr id, u8 *c, UINT cb) { return joy_caps((u64)(sptr)id, c, cb, 0); }
static MMRESULT WINAPI joyGetDevCapsW(uptr id, u8 *c, UINT cb) { return joy_caps((u64)(sptr)id, c, cb, 1); }
static MMRESULT WINAPI joyGetThreshold(UINT id, UINT *t) { pad_info i; if (!t) return JOYERR_PARMS; *t = 0; return joy_info(id, &i) ? 0 : JOYERR_PARMS; }
static MMRESULT WINAPI joySetThreshold(UINT id, UINT t) { pad_info i; (void)t; return joy_info(id, &i) ? 0 : JOYERR_PARMS; }
static MMRESULT WINAPI joySetCapture(void *w, UINT id, UINT p, BOOL c) { (void)w; (void)id; (void)p; (void)c; return JOYERR_UNPLUGGED; }
static MMRESULT WINAPI joyReleaseCapture(UINT id) { (void)id; return 0; }
static void WINAPI joyConfigChanged_(void) { }
static MMRESULT WINAPI mci_unsupported(uptr a, uptr b, uptr c, uptr d) { (void)a; (void)b; (void)c; (void)d; return 261; }   /* MCIERR_UNRECOGNIZED_COMMAND */
static BOOL WINAPI mciGetErrorStringA(DWORD e, char *s, UINT n)
{
    (void)e;
    const char *t = "The specified command is not supported by Portals yet.";
    if (!s || !n) return FALSE;
    UINT k = 0;
    for (; t[k] && k + 1 < n; k++) s[k] = t[k];
    s[k] = 0;
    return TRUE;
}
static BOOL WINAPI mciGetErrorStringW(DWORD e, wchar *s, UINT n)
{
    char b[80];
    if (!s || !n) return FALSE;
    mciGetErrorStringA(e, b, sizeof b);
    UINT k = 0;
    for (; b[k] && k + 1 < n; k++) s[k] = (u8)b[k];
    s[k] = 0;
    return TRUE;
}

#define E(n) { #n, (void *)n }
static const export_t winmm_exports[] = {
    E(waveOutGetNumDevs), E(waveOutOpen), E(waveOutClose), E(waveOutPrepareHeader), E(waveOutUnprepareHeader),
    E(waveOutWrite), E(waveOutReset), E(waveOutGetPosition), E(waveOutPause), E(waveOutRestart), E(waveOutBreakLoop),
    E(waveOutSetVolume), E(waveOutGetVolume), E(waveOutGetDevCapsA), E(waveOutGetDevCapsW), E(waveOutGetID),
    E(waveOutMessage),
    { "waveOutGetErrorTextA", (void *)waveGetErrorTextA }, { "waveOutGetErrorTextW", (void *)waveGetErrorTextW },
    { "waveOutGetPitch", (void *)waveOutNotSupported }, { "waveOutSetPitch", (void *)waveOutNotSupported },
    { "waveOutGetPlaybackRate", (void *)waveOutNotSupported }, { "waveOutSetPlaybackRate", (void *)waveOutNotSupported },
    E(waveInGetNumDevs), E(waveInOpen), E(waveInClose), E(waveInPrepareHeader), E(waveInUnprepareHeader),
    E(waveInAddBuffer), E(waveInStart), E(waveInStop), E(waveInReset), E(waveInGetPosition), E(waveInGetDevCapsA),
    E(waveInGetDevCapsW), E(waveInGetID), E(waveInMessage),
    { "waveInGetErrorTextA", (void *)waveGetErrorTextA }, { "waveInGetErrorTextW", (void *)waveGetErrorTextW },
    E(PlaySoundA), E(PlaySoundW), { "PlaySound", (void *)PlaySoundA }, E(sndPlaySoundA), E(sndPlaySoundW),
    { "timeGetTime", (void *)WINAPI_timeGetTime }, E(timeBeginPeriod), E(timeEndPeriod), E(timeGetDevCaps),
    E(timeGetSystemTime), E(timeSetEvent), E(timeKillEvent),
    { "midiOutGetNumDevs", (void *)zero_devs }, { "midiInGetNumDevs", (void *)zero_devs }, { "auxGetNumDevs", (void *)zero_devs },
    { "mixerGetNumDevs", (void *)zero_devs },
    { "midiOutOpen", (void *)bad_device4 }, { "midiInOpen", (void *)bad_device4 }, { "midiOutGetDevCapsA", (void *)bad_device4 },
    { "midiOutGetDevCapsW", (void *)bad_device4 }, { "mixerOpen", (void *)bad_device4 }, { "mixerGetDevCapsA", (void *)bad_device4 },
    { "mixerGetDevCapsW", (void *)bad_device4 }, { "auxGetDevCapsA", (void *)bad_device4 }, { "auxGetDevCapsW", (void *)bad_device4 },
    E(joyGetNumDevs), E(joyGetDevCapsA), E(joyGetDevCapsW), E(joyGetPos), E(joyGetPosEx), E(joyGetThreshold), E(joySetThreshold),
    E(joySetCapture), E(joyReleaseCapture), { "joyConfigChanged", (void *)joyConfigChanged_ },
    { "mciSendStringA", (void *)mci_unsupported }, { "mciSendStringW", (void *)mci_unsupported },
    { "mciSendCommandA", (void *)mci_unsupported }, { "mciSendCommandW", (void *)mci_unsupported },
    E(mciGetErrorStringA), E(mciGetErrorStringW),
    { NULL, NULL }
};
USER_DLL(winmm, "winmm.dll", winmm_exports);
