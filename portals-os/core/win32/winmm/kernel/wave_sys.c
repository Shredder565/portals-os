/*
 * wave_sys.c - the kernel half of winmm.dll (and of kernel32 Beep / user32
 * MessageBeep): system calls 0x1C00..0x1C0C (../wave_abi.h) over the kernel
 * mixer (core/drivers/audio/mixer.c).
 *
 * A stream is a kobj_ext in the process handle table: CloseHandle (or the
 * end of the process) closes it. A blocking WRITE/READ/WAIT holds a
 * reference, so a stream is never freed under a waiting thread; winmm
 * kicks (SNDCTL_KICK) the waiter before it closes the handle. User memory
 * is only touched with copy_from_user / copy_to_user, through a 4 KB
 * kernel buffer.
 */
#include "core.h"
#include "../../../drivers/audio/audio.h"
#include "wave_abi.h"

#define MMSYSERR_ERROR       1
#define MMSYSERR_INVALHANDLE 5
#define MMSYSERR_NODRIVER    6
#define MMSYSERR_NOMEM       7
#define MMSYSERR_INVALPARAM  11
#define WAVERR_BADFORMAT     32
#define BOUNCE               4096

typedef struct snd_obj { kobj_ext x; audio_stream_t *s; int dir; u32 block; } snd_obj;

static void snd_destroy(kobj_ext *x)
{
    snd_obj *o = (snd_obj *)x;
    kevent_t *ev = audio_stream_set_event(o->s, NULL);
    if (ev) kobj_unref((kobj *)ev);
    audio_stream_close(o->s);
    kfree(o);
}

static snd_obj *snd_get(u64 h)
{
    kobj *k = handle_get(current_process(), h, OBJ_EXT);
    if (!k) return NULL;
    if (((kobj_ext *)k)->destroy != snd_destroy) { kobj_unref(k); return NULL; }
    return (snd_obj *)k;
}
static void snd_put(snd_obj *o) { kobj_unref(&o->x.h); }

static u64 k_openon(u64 dir, u64 ufmt, u64 ms, u64 uh, u64 dev, u64 a6)
{
    (void)a6;
    snd_fmt sf;
    if (copy_from_user(&sf, (void *)ufmt, sizeof sf)) return MMSYSERR_INVALPARAM;
    audio_fmt_t f = { sf.rate, sf.channels, sf.bits, sf.is_float, sf.block };
    if (!dsp_fmt_ok(&f)) return WAVERR_BADFORMAT;
    snd_obj *o = kzalloc(sizeof *o);
    if (!o) return MMSYSERR_NOMEM;
    o->s = audio_stream_open_on((u32)dev, dir ? AUDIO_IN : AUDIO_OUT, &f, (u32)ms);
    if (!o->s) { kfree(o); return MMSYSERR_NODRIVER; }
    o->dir = (int)dir;
    o->block = f.block;
    obj_init(&o->x.h, OBJ_EXT);
    o->x.h.signaled = 1;
    o->x.destroy = snd_destroy;
    u64 h = handle_add(current_process(), &o->x.h);
    kobj_unref(&o->x.h);                                    /* the handle holds it (or it is gone) */
    if (!h) return MMSYSERR_NOMEM;
    if (copy_to_user((void *)uh, &h, 8)) { handle_close(current_process(), h); return MMSYSERR_INVALPARAM; }
    return 0;
}

static u64 k_open(u64 dir, u64 ufmt, u64 ms, u64 uh, u64 a5, u64 a6) { (void)a5; return k_openon(dir, ufmt, ms, uh, 0, a6); }

static u64 k_write(u64 h, u64 ubuf, u64 len, u64 timeout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    snd_obj *o = snd_get(h);
    if (!o) return (u64)-1;
    u8 *b = kmalloc(BOUNCE);
    u64 done = 0, deadline = tick_ms() + timeout;
    if (b) {
        len -= len % o->block;
        while (done < len) {
            u64 k = len - done;
            if (k > BOUNCE - BOUNCE % o->block) k = BOUNCE - BOUNCE % o->block;
            if (copy_from_user(b, (const u8 *)ubuf + done, k)) break;
            u64 now = tick_ms(), t = timeout >= 0xFFFFFFFFull ? KWAIT_INFINITE : now >= deadline ? 0 : deadline - now;
            s64 r = audio_stream_write(o->s, b, k, t);
            if (r <= 0) break;
            done += (u64)r;
            if ((u64)r < k) break;
        }
        kfree(b);
    }
    snd_put(o);
    return done;
}

static u64 k_read(u64 h, u64 ubuf, u64 len, u64 timeout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    snd_obj *o = snd_get(h);
    if (!o) return (u64)-1;
    u8 *b = kmalloc(BOUNCE);
    u64 done = 0;
    if (b) {
        len -= len % o->block;
        while (done < len) {
            u64 k = len - done;
            if (k > BOUNCE - BOUNCE % o->block) k = BOUNCE - BOUNCE % o->block;
            s64 r = audio_stream_read(o->s, b, k, done ? 0 : timeout >= 0xFFFFFFFFull ? KWAIT_INFINITE : timeout);
            if (r <= 0) break;
            if (copy_to_user((u8 *)ubuf + done, b, (u64)r)) break;
            done += (u64)r;
            if ((u64)r < k) break;
        }
        kfree(b);
    }
    snd_put(o);
    return done;
}

static u64 k_pos(u64 h, u64 up, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    snd_obj *o = snd_get(h);
    if (!o) return MMSYSERR_INVALHANDLE;
    audio_pos_t p;
    audio_stream_pos(o->s, &p);
    snd_put(o);
    snd_pos sp = { p.written, p.consumed, p.played, p.queued, p.underruns, p.buffer };
    return copy_to_user((void *)up, &sp, sizeof sp) ? MMSYSERR_INVALPARAM : 0;
}

static u64 k_wait(u64 h, u64 target, u64 timeout, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    snd_obj *o = snd_get(h);
    if (!o) return MMSYSERR_INVALHANDLE;
    int r = audio_stream_wait(o->s, target, timeout >= 0xFFFFFFFFull ? KWAIT_INFINITE : timeout);
    snd_put(o);
    return (u64)r;
}

static u64 k_ctl(u64 h, u64 op, u64 arg, u64 uout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    snd_obj *o = snd_get(h);
    if (!o) return MMSYSERR_INVALHANDLE;
    u32 v = 0;
    switch (op) {
    case SNDCTL_RESET:  audio_stream_reset(o->s); break;
    case SNDCTL_PAUSE:  audio_stream_pause(o->s, 1); break;
    case SNDCTL_RESUME: audio_stream_pause(o->s, 0); break;
    case SNDCTL_KICK:   audio_stream_kick(o->s); break;
    case SNDCTL_SETVOL: audio_stream_volume(o->s, (u32)arg, 1, &v); break;
    case SNDCTL_GETVOL: audio_stream_volume(o->s, 0, 0, &v); break;
    case SNDCTL_LOST:   v = (u32)audio_stream_lost(o->s); break;
    case SNDCTL_START:  audio_stream_start(o->s, 1); break;
    case SNDCTL_STOP:   audio_stream_start(o->s, 0); break;
    case SNDCTL_SETEVENT: {
        kobj *ev = NULL;
        if (arg && !(ev = handle_get(current_process(), arg, OBJ_EVENT))) { snd_put(o); return MMSYSERR_INVALHANDLE; }
        kevent_t *old = audio_stream_set_event(o->s, (kevent_t *)ev);    /* the stream keeps the reference */
        if (old) kobj_unref((kobj *)old);
        break;
    }
    case SNDCTL_SETRATE: if (audio_stream_set_rate(o->s, (u32)arg)) { snd_put(o); return MMSYSERR_INVALPARAM; } break;
    default: snd_put(o); return MMSYSERR_INVALPARAM;
    }
    snd_put(o);
    if (uout && copy_to_user((void *)uout, &v, 4)) return MMSYSERR_INVALPARAM;
    return 0;
}

static u64 k_info(u64 up, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    audio_info_t i;
    audio_get_info(&i);
    snd_info si;
    memset(&si, 0, sizeof si);
    si.present = (u32)i.present; si.capture = (u32)i.capture; si.rate = i.rate; si.rates = i.rates;
    memcpy(si.desc, i.desc, sizeof si.desc);
    return copy_to_user((void *)up, &si, sizeof si) ? MMSYSERR_INVALPARAM : 0;
}

static u64 k_devs(u64 index, u64 up, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    audio_devinfo_t i;
    if (index > 1000 || audio_dev_info((int)index, &i)) return 1;
    snd_dev d;
    memset(&d, 0, sizeof d);
    d.id = i.id; d.dirs = (u32)i.dirs; d.deflt = (u32)i.deflt; d.rate = i.rate; d.form[0] = i.form[0]; d.form[1] = i.form[1];
    memcpy(d.key, i.key, sizeof d.key - 1); memcpy(d.desc, i.desc, sizeof d.desc - 1);
    return copy_to_user((void *)up, &d, sizeof d) ? MMSYSERR_INVALPARAM : 0;
}
static u64 k_setdef(u64 dir, u64 id, u64 a3, u64 a4, u64 a5, u64 a6) { (void)a3; (void)a4; (void)a5; (void)a6; return audio_set_default(dir != 0, (u32)id) ? 1 : 0; }
static u64 k_gen(u64 seen, u64 ms, u64 a3, u64 a4, u64 a5, u64 a6) { (void)a3; (void)a4; (void)a5; (void)a6; return audio_generation((u32)seen, ms > 60000 ? 60000 : ms); }

static u64 k_beep(u64 freq, u64 ms, u64 flags, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    if (flags & SNDBEEP_MSGBEEP) {          /* MessageBeep: a short tone per kind of message */
        switch ((u32)freq) {
        case 0x10: freq = 440;  ms = 300; break;    /* MB_ICONHAND (error) */
        case 0x20: freq = 660;  ms = 150; break;    /* MB_ICONQUESTION */
        case 0x30: freq = 880;  ms = 200; break;    /* MB_ICONEXCLAMATION */
        case 0x40: freq = 1000; ms = 150; break;    /* MB_ICONASTERISK (information) */
        case 0xFFFFFFFF: freq = 750; ms = 100; break;   /* "simple beep" */
        default:   freq = 800;  ms = 120; break;    /* MB_OK */
        }
    }
    return audio_tone((u32)freq, (u32)ms, !(flags & SNDBEEP_ASYNC)) == 0 ? 0 : 1;
}

static u64 k_master(u64 set, u64 vol, u64 mute, u64 uout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    u32 out[2]; int m;
    audio_master((int)set, (u32)vol, (int)mute, &out[0], &m);
    out[1] = (u32)m;
    if (uout && copy_to_user((void *)uout, out, sizeof out)) return MMSYSERR_INVALPARAM;
    return 0;
}

static int wave_sys_init(void)
{
    static const struct { u32 nr; ksyscall_fn fn; } t[] = {
        { SNDSYS_OPEN, k_open }, { SNDSYS_WRITE, k_write }, { SNDSYS_READ, k_read }, { SNDSYS_POS, k_pos },
        { SNDSYS_WAIT, k_wait }, { SNDSYS_CTL, k_ctl }, { SNDSYS_INFO, k_info }, { SNDSYS_BEEP, k_beep },
        { SNDSYS_MASTER, k_master }, { SNDSYS_DEVS, k_devs }, { SNDSYS_SETDEF, k_setdef }, { SNDSYS_GEN, k_gen }, { SNDSYS_OPENON, k_openon },
    };
    for (u64 i = 0; i < sizeof t / sizeof t[0]; i++)
        if (ksyscall_register(t[i].nr, t[i].fn)) klog("winmm", "system call %x is taken\n", t[i].nr);
    return 0;
}
static driver_t wave_sys_driver = { "winmm", wave_sys_init, NULL };
KAPI_DRIVER(wave_sys_driver);
