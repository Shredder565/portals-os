/*
 * dinput8.c - DirectInput 8 (dinput8.dll) for keyboard, mouse and game
 * controllers, inside portals.dll.
 *
 *   DirectInput8Create / CoCreateInstance(CLSID_DirectInput8), the A and W
 *   interfaces: EnumDevices, CreateDevice, GetDeviceStatus, FindDevice.
 *   IDirectInputDevice8: SetDataFormat (any format: objects are matched by GUID,
 *   type and instance like Windows does, so the c_dfDI* formats and a program's
 *   own work), GetDeviceState, buffered data (GetDeviceData,
 *   DIPROP_BUFFERSIZE), SetEventNotification, cooperative levels, EnumObjects,
 *   GetObjectInfo, GetCapabilities, the properties programs use (range, dead zone,
 *   saturation, axis mode, buffer size, names, VID/PID, path, joystick id).
 *
 * Where the data comes from: keyboard and mouse from the kernel's record of
 * raw input (GAMEPAD_SYS PADOP_RAW), controllers from their state (PADOP_STATE).
 * A device in the foreground cooperative level gets data only while its window
 * is the foreground window, and is lost (DIERR_INPUTLOST) when that changes.
 * A thread per process (from the first Acquire on) keeps buffers and events
 * going; GetDeviceState also reads by itself, so it never lags behind.
 * Not here: force feedback effects (XInput has vibration), action maps, the
 * older dinput.dll interfaces, exclusive mode's hiding of input from others.
 */
#include "../../mmdevapi/media.h"
#include "../../xinput/gamepad_abi.h"
#include "../../rawinput/user/rawin.h"

USER_SYSCALL(DiGamepad, 0x1E60);

#define DI_OK 0
#define DI_NOEFFECT 1
#define DI_BUFFEROVERFLOW 1
#define DIERR_INVALIDPARAM   ((HRESULT)0x80070057)
#define DIERR_NOTINITIALIZED ((HRESULT)0x80070015)
#define DIERR_NOTACQUIRED    ((HRESULT)0x8007000C)
#define DIERR_INPUTLOST      ((HRESULT)0x8007001E)
#define DIERR_OTHERAPPHASPRIO ((HRESULT)0x80070005)
#define DIERR_ACQUIRED       ((HRESULT)0x800700AA)
#define DIERR_OBJECTNOTFOUND ((HRESULT)0x80070002)
#define DIERR_UNSUPPORTED    E_NOTIMPL
#define DIERR_DEVICENOTREG   REGDB_E_CLASSNOTREG
#define DIERR_NOTBUFFERED    ((HRESULT)0x80040207)
#define DIERR_UNPLUGGED      ((HRESULT)0x80040209)
#define DIERR_OLDDIRECTINPUTVERSION ((HRESULT)0x8007047E)
#define DIERR_BETADIRECTINPUTVERSION ((HRESULT)0x80070481)

#define T_REL 1
#define T_ABS 2
#define T_AXIS 3
#define T_PSH 4
#define T_BUTTON 0xC
#define T_POV 0x10
#define INST(n) ((u32)(n) << 8)

DEFINE_GUID_(CLSID_DirectInput8_, 0x25E609E4, 0xB259, 0x11CF, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
DEFINE_GUID_(IID_IDirectInput8A_, 0xBF798030, 0x483A, 0x4DA2, 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00);
DEFINE_GUID_(IID_IDirectInput8W_, 0xBF798031, 0x483A, 0x4DA2, 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00);
DEFINE_GUID_(IID_IDirectInputDevice8A_, 0x54D41080, 0xDC15, 0x4833, 0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79);
DEFINE_GUID_(IID_IDirectInputDevice8W_, 0x54D41081, 0xDC15, 0x4833, 0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79);
DEFINE_GUID_(GUID_SysMouse_, 0x6F1D2B60, 0xD5A0, 0x11CF, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
DEFINE_GUID_(GUID_SysKeyboard_, 0x6F1D2B61, 0xD5A0, 0x11CF, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
DEFINE_GUID_(GUID_Key_, 0x55728220, 0xD33C, 0x11CF, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
DEFINE_GUID_(GUID_POV_, 0xA36D02F2, 0xC9F3, 0x11CF, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
/* X Y Z Rx Ry Rz Slider Button: A36D02E0.. / F4, F5, E3, E4, F0 (the numbers of dinput.h) */
static const u32 axis_d1[7] = { 0xA36D02E0, 0xA36D02E1, 0xA36D02E2, 0xA36D02F4, 0xA36D02F5, 0xA36D02E3, 0xA36D02E4 };
static GUID axis_guid(int a) { GUID g = GUID_POV_; g.Data1 = axis_d1[a > 6 ? 6 : a]; return g; }
static GUID button_guid(void) { GUID g = GUID_POV_; g.Data1 = 0xA36D02F0; return g; }

typedef struct { u32 dwSize; GUID inst, prod; u32 type; wchar iname[260], pname[260]; GUID ff; u16 page, usage; } INSTW;      /* 1100 */
typedef struct { u32 dwSize; GUID inst, prod; u32 type; char iname[260], pname[260]; GUID ff; u16 page, usage; } INSTA;       /* 580 */
typedef struct { u32 dwSize; GUID g; u32 ofs, type, flags; wchar name[260]; u32 ffmax, ffres; u16 coll, des, page, usage; u32 dim; u16 exp, id; } OBJW;
typedef struct { u32 dwSize; GUID g; u32 ofs, type, flags; char name[260]; u32 ffmax, ffres; u16 coll, des, page, usage; u32 dim; u16 exp, id; } OBJA;
typedef struct { const GUID *g; u32 ofs, type, flags; } ODF;
typedef struct { u32 dwSize, objsize, flags, data, n; const ODF *o; } DF;
typedef struct { u32 ofs, data, time, seq; uptr app; } DOD;
typedef struct { u32 size, hsize, obj, how; } PH;
_Static_assert(sizeof(INSTW) == 1100 && sizeof(INSTA) == 580 && sizeof(OBJW) == 576 && sizeof(OBJA) == 316 && sizeof(DF) == ON64(32, 24) && sizeof(DOD) == ON64(24, 20), "DirectInput structures");

enum { K_KBD, K_MOUSE, K_PAD };
#define MAXOBJ 160
typedef struct { u32 type; int val; GUID g; u16 page, usage; s32 lo, hi, dead, sat; int ofs; uptr app; } obj;    /* val: which raw value; ofs: in the program's format, -1 none */

typedef struct dev {
    const void *vtbl;
    volatile u32 refs;
    int wide, kind;
    pad_info pad;
    obj o[MAXOBJ]; int no;
    u32 fmt_size; int fmt_abs;
    s32 last[MAXOBJ];                       /* the last value reported per object (buffered data) */
    /* raw values */
    u8 keys[256];
    s64 mx, my, mz;                         /* since Acquire */
    s64 gx, gy, gz;                         /* at the last GetDeviceState (relative mode) */
    s32 absx, absy; int have_abs;           /* the last absolute position, 0..65535 */
    u32 mbtn;
    pad_state ps;
    volatile int acquired, lost;
    HANDLE hwnd; u32 coop;
    HANDLE ev;
    DOD *buf; u32 cap, head, cnt; int over;
    u32 seq;
    struct dev *next;
} dev;
typedef struct { const void *vtbl; volatile u32 refs; int wide; } di8;

static ulock_t lk;
static dev *devs;
static u64 cursor = ~0ull;
static volatile int thread_on;
static u32 seqno;

typedef HANDLE (WINAPI *hwnd_fn)(void);
typedef int (WINAPI *metric_fn)(int);
typedef HANDLE (WINAPI *anc_fn)(HANDLE, UINT);
static int is_fg(HANDLE w)
{
    DLLFN(f, "user32.dll", "GetForegroundWindow", hwnd_fn);
    DLLFN(a, "user32.dll", "GetAncestor", anc_fn);
    HANDLE g = f ? f() : NULL;
    if (!w || !g) return 0;
    return g == w || (a && a(w, 2) == g);
}

/* ---- objects ---------------------------------------------------------------------- */
static obj *add_obj(dev *d, u32 type, int val, GUID g, u16 page, u16 usage)
{
    if (d->no >= MAXOBJ) return NULL;
    obj *o = &d->o[d->no++];
    memset(o, 0, sizeof *o);
    o->type = type; o->val = val; o->g = g; o->page = page; o->usage = usage; o->ofs = -1;
    o->hi = 65535; o->sat = 10000;
    return o;
}
static void make_objects(dev *d)
{
    d->no = 0;
    if (d->kind == K_KBD) {
        /* every scan code a PC keyboard sends (DIK codes; 0x80 | code for the E0 ones) */
        static const u8 ext[] = { 0x9C, 0x9D, 0xB5, 0xB7, 0xB8, 0xC5, 0xC7, 0xC8, 0xC9, 0xCB, 0xCD, 0xCF, 0xD0, 0xD1, 0xD2, 0xD3, 0xDB, 0xDC, 0xDD };
        for (int k = 1; k <= 0x58; k++) if (k != 0x54 && k != 0x55) add_obj(d, T_PSH | INST(k), k, GUID_Key_, 7, 0);
        for (unsigned i = 0; i < sizeof ext; i++) add_obj(d, T_PSH | INST(ext[i]), ext[i], GUID_Key_, 7, 0);
    } else if (d->kind == K_MOUSE) {
        for (int a = 0; a < 3; a++) { obj *o = add_obj(d, T_REL | INST(a), a, axis_guid(a), 1, (u16)(a < 2 ? 0x30 + a : 0x38)); o->lo = 0; o->hi = 0; }
        for (int b = 0; b < 5; b++) add_obj(d, T_PSH | INST(3 + b), 16 + b, button_guid(), 9, (u16)(1 + b));
    } else {
        static const u16 us[8] = { 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x36 };
        for (int a = 0; a < 8; a++) if ((d->pad.axis_mask >> a) & 1) add_obj(d, T_ABS | INST(a), a, axis_guid(a), 1, us[a]);
        for (int b = 0; b < d->pad.nbtn; b++) add_obj(d, T_PSH | INST(b), 16 + b, button_guid(), 9, (u16)(b + 1));
        for (int p = 0; p < d->pad.npov; p++) add_obj(d, T_POV | INST(p), 64 + p, GUID_POV_, 1, 0x39);
    }
}
static s32 cooked(const obj *o, u32 raw)                      /* 0..65535 -> the program's range, with dead zone and saturation (1/10000 of half the way) */
{
    s64 v = (s64)raw - 32768, half = v < 0 ? 32768 : 32767, a = v < 0 ? -v : v;
    s64 dz = half * o->dead / 10000, st = half * o->sat / 10000;
    if (a <= dz && o->dead) a = 0;
    else if (a >= st) a = half;
    else a = st > dz ? (a - dz) * half / (st - dz) : a;
    v = v < 0 ? -a : a;
    return (s32)(o->lo + (v + 32768) * ((s64)o->hi - o->lo) / 65535);
}
static s32 value(dev *d, const obj *o)                        /* what GetDeviceState / GetDeviceData give for it (relative axes: the running total) */
{
    if (d->kind == K_KBD) return d->keys[o->val & 255] ? 0x80 : 0;
    if (d->kind == K_MOUSE) return o->val < 3 ? (s32)(o->val == 0 ? d->mx : o->val == 1 ? d->my : d->mz) : (d->mbtn >> (o->val - 16)) & 1 ? 0x80 : 0;
    if (o->val < 8) return cooked(o, d->ps.ax[o->val]);
    if (o->val < 64) return (d->ps.buttons >> (o->val - 16)) & 1 ? 0x80 : 0;
    return d->ps.pov[(o->val - 64) & 3];
}

/* ---- data in ------------------------------------------------------------------------------ */
static void push(dev *d, const obj *o, u32 data)
{
    if (!d->cap || o->ofs < 0) return;
    if (d->cnt == d->cap) { d->over = 1; return; }
    d->buf[(d->head + d->cnt++) % d->cap] = (DOD){ (u32)o->ofs, data, (u32)tick_ms(), seqno, o->app };
}
/* the values changed: buffer what did, set the event */
static void changed(dev *d)
{
    int any = 0;
    seqno++;
    for (int i = 0; i < d->no; i++) {
        s32 v = value(d, &d->o[i]);
        if (v == d->last[i]) continue;
        any = 1;
        if (d->kind == K_MOUSE && d->o[i].val < 3 && !d->fmt_abs) push(d, &d->o[i], (u32)(v - d->last[i])); else push(d, &d->o[i], (u32)v);
        d->last[i] = v;
    }
    if (any && d->ev) m_set(d->ev);
}
static int usable(dev *d)                                     /* lk held: still allowed to have data? */
{
    if (!d->acquired) return 0;
    if ((d->coop & 4) && !is_fg(d->hwnd)) { d->acquired = 0; d->lost = 1; if (d->ev) m_set(d->ev); return 0; }
    return 1;
}
static void feed(dev *d, const raw_rec *r)
{
    if (r->type == RAW_KEY && d->kind == K_KBD) {
        int k = r->sc == 0xE046 ? 0xC5 : (r->sc & 0x7F) | (r->sc >> 8 == 0xE0 ? 0x80 : 0);
        d->keys[k] = r->down != 0;
        changed(d);
    } else if (r->type == RAW_MOUSE && d->kind == K_MOUSE) {
        if (r->absolute && !r->wheel && !r->hwheel) {        /* a tablet or a virtual machine's pointer: the way it went, in pixels */
            DLLFN(m, "user32.dll", "GetSystemMetrics", metric_fn);
            if (d->have_abs) {
                int w = m ? m(0) : 1024, h = m ? m(1) : 768;
                d->mx += (s64)r->dx * w / 65536 - (s64)d->absx * w / 65536;
                d->my += (s64)r->dy * h / 65536 - (s64)d->absy * h / 65536;
            }
            d->absx = r->dx; d->absy = r->dy; d->have_abs = 1;
        } else if (!r->absolute) { d->mx += r->dx; d->my += r->dy; }
        d->mz += r->wheel;
        d->mbtn = r->buttons;
        changed(d);
    }
}
static void drain(void)                                       /* lk held */
{
    raw_rec r;
    for (int n = 0; n < 512 && KCALL(DiGamepad, KA(PADOP_RAW), &cursor, &r, 0ull) == 1; n++)
        for (dev *d = devs; d; d = d->next) if (d->kind != K_PAD && usable(d)) feed(d, &r);
}
static int pad_read(dev *d)                                   /* lk held; 0 = unplugged */
{
    pad_state s;
    if (KCALL(DiGamepad, KA(PADOP_STATE), KA(d->pad.id), &s, 0ull)) return 0;
    if (s.packet != d->ps.packet) { d->ps = s; changed(d); }
    return 1;
}

static u32 WINAPI pump(void *arg)
{
    (void)arg;
    for (;;) {
        int any = 0, pads = 0;
        ulock(&lk);
        for (dev *d = devs; d; d = d->next) {
            if (!usable(d)) continue;
            any = 1;
            if (d->kind == K_PAD && (d->cap || d->ev)) { pads = 1; if (!pad_read(d)) { d->acquired = 0; d->lost = 1; if (d->ev) m_set(d->ev); } }
        }
        u64 c = cursor;
        uunlock(&lk);
        raw_rec r;
        if (!any) { m_sleep(50); if (!devs) break; continue; }
        if (KCALL(DiGamepad, KA(PADOP_RAW), &c, &r, pads ? 4ull : 200ull) == 1) { ulock(&lk); drain(); uunlock(&lk); }
    }
    thread_on = 0;
    return 0;
}

/* ---- IDirectInputDevice8 ------------------------------------------------------------------------- */
static HRESULT WINAPI d_qi(dev *d, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, d->wide ? &IID_IDirectInputDevice8W_ : &IID_IDirectInputDevice8A_)) { m_inc(&d->refs); *out = d; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI d_addref(dev *d) { return m_inc(&d->refs); }
static u32 WINAPI d_release(dev *d)
{
    u32 r = m_dec(&d->refs);
    if (r) return r;
    ulock(&lk);
    for (dev **pp = &devs; *pp; pp = &(*pp)->next) if (*pp == d) { *pp = d->next; break; }
    uunlock(&lk);
    proc_free(d->buf);
    proc_free(d);
    return 0;
}
static u32 dev_type(const dev *d)
{
    return d->kind == K_KBD ? 0x13 | 4 << 8 : d->kind == K_MOUSE ? 0x12 | 1 << 8 : d->pad.usage == 4 ? 0x10000 | 0x14 | 2 << 8 : 0x10000 | 0x15 | 2 << 8;
}
static HRESULT WINAPI d_caps(dev *d, u32 *c)                  /* DIDEVCAPS: size flags type axes buttons povs + force feedback */
{
    if (!c || (c[0] != 44 && c[0] != 24)) return DIERR_INVALIDPARAM;
    u32 n = c[0];
    memset(c + 1, 0, n - 4);
    c[1] = 1 | (d->kind != K_PAD ? 4 : 0);                    /* DIDC_ATTACHED, DIDC_EMULATED */
    pad_info i;
    if (d->kind == K_PAD && !rawin_pad_info(d->pad.id, &i)) c[1] = 0;
    c[2] = dev_type(d);
    for (int k = 0; k < d->no; k++) { u32 t = d->o[k].type; if (t & T_AXIS) c[3]++; else if (t & T_BUTTON) c[4]++; else c[5]++; }
    return DI_OK;
}
static void obj_name(const dev *d, const obj *o, char *n, int size)
{
    static const char *ax[8] = { "X Axis", "Y Axis", "Z Axis", "X Rotation", "Y Rotation", "Z Rotation", "Slider", "Slider" };
    if (d->kind == K_KBD) fmt_snprintf(n, (size_t)size, "Key %02X", o->val);
    else if (o->type & T_AXIS) fmt_snprintf(n, (size_t)size, "%s", d->kind == K_MOUSE ? (o->val == 2 ? "Wheel" : o->val ? "Y-axis" : "X-axis") : ax[o->val & 7]);
    else if (o->type & T_BUTTON) fmt_snprintf(n, (size_t)size, "Button %d", o->val - 16);
    else fmt_snprintf(n, (size_t)size, "Hat Switch%s", o->val > 64 ? " 2" : "");
}
static u32 native_ofs(const dev *d, const obj *o)
{
    if (d->kind == K_KBD) return (u32)o->val;
    if (d->kind == K_MOUSE) return o->val < 3 ? (u32)o->val * 4 : 12 + (u32)(o->val - 16);
    return o->val < 8 ? (u32)o->val * 4 : o->val < 64 ? 48 + (u32)(o->val - 16) : 32 + (u32)(o->val - 64) * 4;       /* as DIJOYSTATE */
}
static void fill_obj(const dev *d, const obj *o, OBJW *w)
{
    char n[40];
    memset(w, 0, sizeof *w);
    w->dwSize = sizeof *w; w->g = o->g; w->ofs = native_ofs(d, o); w->type = o->type;
    if (o->type & T_AXIS) w->flags = 0x100;                   /* DIDOI_ASPECTPOSITION */
    obj_name(d, o, n, sizeof n);
    a2w_(n, w->name, 260);
    w->page = o->page; w->usage = o->usage;
}
static void obj_to_a(const OBJW *w, OBJA *a)
{
    memset(a, 0, sizeof *a);
    a->dwSize = sizeof *a; a->g = w->g; a->ofs = w->ofs; a->type = w->type; a->flags = w->flags;
    w2a_(w->name, a->name, 260);
    a->page = w->page; a->usage = w->usage;
}
typedef BOOL (WINAPI *enum_cb)(const void *, void *);
static HRESULT WINAPI d_enumobj(dev *d, enum_cb cb, void *ctx, u32 flags)
{
    if (!cb) return DIERR_INVALIDPARAM;
    for (int i = 0; i < d->no; i++) {
        if (flags && !(d->o[i].type & flags & 0xFF)) continue;
        OBJW w; OBJA a;
        fill_obj(d, &d->o[i], &w);
        if (!d->wide) obj_to_a(&w, &a);
        if (!cb(d->wide ? (void *)&w : (void *)&a, ctx)) break;
    }
    return DI_OK;
}
static obj *find_obj(dev *d, u32 id, u32 how)                 /* DIPH_BYOFFSET 1, BYID 2, BYUSAGE 3 */
{
    for (int i = 0; i < d->no; i++) {
        obj *o = &d->o[i];
        if (how == 1 && (d->fmt_size ? o->ofs == (int)id : native_ofs(d, o) == id)) return o;
        if (how == 2 && (o->type & id & 0xFF) && (o->type >> 8) == ((id >> 8) & 0xFFFF)) return o;
        if (how == 3 && ((u32)o->usage | (u32)o->page << 16) == id) return o;
    }
    return NULL;
}
static HRESULT WINAPI d_objinfo(dev *d, void *out, u32 id, u32 how)
{
    if (!out) return E_POINTER;
    obj *o = find_obj(d, id, how);
    if (!o) return DIERR_OBJECTNOTFOUND;
    OBJW w;
    fill_obj(d, o, &w);
    u32 n = *(u32 *)out;
    if (d->wide) { if (n > sizeof w || n < 4) return DIERR_INVALIDPARAM; w.dwSize = n; memcpy(out, &w, n); }
    else { OBJA a; if (n > sizeof a || n < 4) return DIERR_INVALIDPARAM; obj_to_a(&w, &a); a.dwSize = n; memcpy(out, &a, n); }
    return DI_OK;
}
static void fill_inst(const dev *d, INSTW *w)
{
    memset(w, 0, sizeof *w);
    w->dwSize = sizeof *w;
    w->type = dev_type(d);
    const char *n = d->kind == K_KBD ? "Keyboard" : d->kind == K_MOUSE ? "Mouse" : d->pad.name;
    if (d->kind == K_KBD) w->inst = w->prod = GUID_SysKeyboard_;
    else if (d->kind == K_MOUSE) w->inst = w->prod = GUID_SysMouse_;
    else {
        w->prod = (GUID){ (u32)d->pad.vid | (u32)d->pad.pid << 16, 0, 0, { 0, 0, 'P', 'I', 'D', 'V', 'I', 'D' } };
        w->inst = (GUID){ 0x9A5E0000u + d->pad.id, 0x5052, 0x11EF, { 0x80, 0x01, 'P', 'O', 'R', 'T', 'A', 'L' } };
        w->page = 1; w->usage = (u16)d->pad.usage;
    }
    a2w_(n, w->iname, 260); a2w_(n, w->pname, 260);
}
static void inst_to_a(const INSTW *w, INSTA *a)
{
    memset(a, 0, sizeof *a);
    a->dwSize = sizeof *a; a->inst = w->inst; a->prod = w->prod; a->type = w->type; a->page = w->page; a->usage = w->usage;
    w2a_(w->iname, a->iname, 260); w2a_(w->pname, a->pname, 260);
}
static HRESULT WINAPI d_info(dev *d, void *out)
{
    if (!out) return E_POINTER;
    INSTW w;
    fill_inst(d, &w);
    u32 n = *(u32 *)out;
    if (d->wide) { if (n < 4 || n > sizeof w) return DIERR_INVALIDPARAM; w.dwSize = n; memcpy(out, &w, n); }
    else { INSTA a; if (n < 4 || n > sizeof a) return DIERR_INVALIDPARAM; inst_to_a(&w, &a); a.dwSize = n; memcpy(out, &a, n); }
    return DI_OK;
}

#define PROP(p) ((uptr)(p))                                    /* DIPROP_*: small numbers in place of a GUID pointer */
static HRESULT prop_objs(dev *d, const PH *h, int *first, int *last)
{
    *first = 0; *last = d->no - 1;
    if (h->how == 0) return h->obj ? DIERR_INVALIDPARAM : DI_OK;
    obj *o = find_obj(d, h->obj, h->how);
    if (!o) return DIERR_OBJECTNOTFOUND;
    *first = *last = (int)(o - d->o);
    return DI_OK;
}
static HRESULT WINAPI d_getprop(dev *d, const GUID *p, PH *h)
{
    if (!h || h->hsize != sizeof *h || PROP(p) > 0xFFFF) return !h || h->hsize != sizeof *h ? DIERR_INVALIDPARAM : DIERR_UNSUPPORTED;
    u32 *v = (u32 *)(h + 1);
    int a, b;
    char path[160];
    switch (PROP(p)) {
    case 1: v[0] = d->cap; return DI_OK;
    case 2: v[0] = d->fmt_abs || d->kind == K_PAD ? 0 : 1; return DI_OK;
    case 3: v[0] = d->kind == K_MOUSE && h->obj == 8 ? 120 : 1; return DI_OK;                             /* granularity */
    case 4: case 5: case 6: {
        HRESULT r = prop_objs(d, h, &a, &b);
        if (r) return r;
        if (h->how == 0) for (; a <= b && !(d->o[a].type & T_AXIS); a++) ;
        if (a > b || !(d->o[a].type & T_AXIS)) return DIERR_UNSUPPORTED;
        if (PROP(p) == 4) {
            if (h->size < 24) return DIERR_INVALIDPARAM;
            if (d->kind == K_MOUSE) { v[0] = 0x80000000u; v[1] = 0x7FFFFFFF; } else { v[0] = (u32)d->o[a].lo; v[1] = (u32)d->o[a].hi; }
        } else v[0] = (u32)(PROP(p) == 5 ? d->o[a].dead : d->o[a].sat);
        return DI_OK;
    }
    case 7: v[0] = 10000; return DI_OK;                                                                   /* FFGAIN */
    case 9: v[0] = 1; return DI_OK;
    case 12:                                                                                              /* GUIDANDPATH */
        if (d->kind != K_PAD) return DIERR_UNSUPPORTED;
        if (h->size < 552) return DIERR_INVALIDPARAM;
        *(GUID *)v = (GUID){ 0x4d1e55b2, 0xf16f, 0x11cf, { 0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 } };
        rawin_pad_path(&d->pad, path, sizeof path);
        a2w_(path, (wchar *)(v + 4), 260);
        return DI_OK;
    case 13: case 14:                                                                                     /* INSTANCENAME, PRODUCTNAME */
        if (h->size < 536) return DIERR_INVALIDPARAM;
        a2w_(d->kind == K_KBD ? "Keyboard" : d->kind == K_MOUSE ? "Mouse" : d->pad.name, (wchar *)v, 260);
        return DI_OK;
    case 15: {                                                                                            /* JOYSTICKID */
        if (d->kind != K_PAD) return DIERR_UNSUPPORTED;
        pad_info i;
        v[0] = 0;
        for (u64 k = 0; KCALL(DiGamepad, KA(PADOP_ENUM), k, &i, 0ull) == 0; k++) if (i.id == d->pad.id) v[0] = (u32)k;
        return DI_OK;
    }
    case 24: if (d->kind != K_PAD) return DIERR_UNSUPPORTED; v[0] = (u32)d->pad.vid | (u32)d->pad.pid << 16; return DI_OK;
    }
    return DIERR_UNSUPPORTED;
}
static HRESULT WINAPI d_setprop(dev *d, const GUID *p, const PH *h)
{
    if (!h || h->hsize != sizeof *h || h->size < sizeof *h + 4) return DIERR_INVALIDPARAM;
    if (PROP(p) > 0xFFFF) return DIERR_UNSUPPORTED;
    const u32 *v = (const u32 *)(h + 1);
    int a, b;
    HRESULT r = DI_OK;
    ulock(&lk);
    switch (PROP(p)) {
    case 1:
        if (d->acquired) { r = DIERR_ACQUIRED; break; }
        { u32 n = v[0] > 65536 ? 65536 : v[0]; DOD *q = n ? proc_alloc(n * sizeof *q) : NULL;
          if (n && !q) { r = E_OUTOFMEMORY; break; }
          proc_free(d->buf); d->buf = q; d->cap = n; d->cnt = d->head = 0; d->over = 0; }
        break;
    case 2: if (d->acquired) r = DIERR_ACQUIRED; else d->fmt_abs = v[0] == 0; break;
    case 4: case 5: case 6: case 23:
        if ((r = prop_objs(d, h, &a, &b))) break;
        if (d->kind == K_MOUSE) { r = DIERR_UNSUPPORTED; break; }
        if (PROP(p) == 4 && (h->size < 24 || (s32)v[0] > (s32)v[1])) { r = DIERR_INVALIDPARAM; break; }
        if (PROP(p) != 4 && v[0] > 10000) { r = DIERR_INVALIDPARAM; break; }
        for (; a <= b; a++) if (d->o[a].type & T_AXIS) {
            if (PROP(p) == 4) { d->o[a].lo = (s32)v[0]; d->o[a].hi = (s32)v[1]; }
            else if (PROP(p) == 5) d->o[a].dead = (s32)v[0]; else if (PROP(p) == 6) d->o[a].sat = (s32)v[0];
            d->last[a] = value(d, &d->o[a]);
        }
        break;
    case 7: case 9: r = d->kind == K_PAD ? DI_OK : DIERR_UNSUPPORTED; break;
    case 22: if ((r = prop_objs(d, h, &a, &b))) break; for (; a <= b; a++) d->o[a].app = *(const u64 *)v; break;      /* APPDATA */
    default: r = DIERR_UNSUPPORTED;
    }
    uunlock(&lk);
    return r;
}

static HRESULT WINAPI d_setformat(dev *d, const DF *f)
{
    if (!f || f->dwSize != sizeof *f || f->objsize != sizeof(ODF) || (f->n && !f->o)) return DIERR_INVALIDPARAM;
    if (d->acquired) return DIERR_ACQUIRED;
    int map[MAXOBJ];
    for (int i = 0; i < MAXOBJ; i++) map[i] = -1;
    for (u32 k = 0; k < f->n; k++) {
        const ODF *w = &f->o[k];
        u32 size = w->type & (T_AXIS | T_POV) ? 4 : 1, inst = (w->type >> 8) & 0xFFFF;
        int hit = -1;
        if (!(w->flags & 0xF00) || (w->flags & 0xF00) == 0x100)        /* positions only: no velocity, acceleration, force */
            for (int i = 0; i < d->no && hit < 0; i++) {
                const obj *o = &d->o[i];
                if (map[i] >= 0 || !(o->type & w->type & 0xFF) || (inst != 0xFFFF && inst != (o->type >> 8)) || (w->g && !guid_eq(w->g, &o->g))) continue;
                hit = i;
            }
        if (hit < 0) { if (w->type & 0x80000000u || (w->flags & 0xF00)) continue; return DIERR_INVALIDPARAM; }
        if (w->ofs + size > f->data) return DIERR_INVALIDPARAM;
        map[hit] = (int)w->ofs;
    }
    ulock(&lk);
    for (int i = 0; i < d->no; i++) d->o[i].ofs = map[i];
    d->fmt_size = f->data;
    if (d->kind != K_PAD) d->fmt_abs = f->flags == 1;                   /* DIDF_ABSAXIS */
    /* hats the format has but the device does not read as "middle" */
    uunlock(&lk);
    return DI_OK;
}
/* the offsets of missing hats: the two formats everybody uses have four at 32..47 */
static void missing_hats(const dev *d, u8 *out)
{
    if (d->kind != K_PAD || (d->fmt_size != 80 && d->fmt_size != 272)) return;
    for (int p = d->pad.npov; p < 4; p++) *(s32 *)(out + 32 + 4 * p) = -1;
}

static HRESULT WINAPI d_acquire(dev *d)
{
    if (!d->fmt_size) return DIERR_INVALIDPARAM;
    HRESULT r = DI_OK;
    ulock(&lk);
    if (d->acquired) r = DI_NOEFFECT;
    else if ((d->coop & 4) && !is_fg(d->hwnd)) r = DIERR_OTHERAPPHASPRIO;
    else {
        memset(d->keys, 0, sizeof d->keys);
        d->mx = d->my = d->mz = d->gx = d->gy = d->gz = 0; d->mbtn = 0; d->have_abs = 0;
        d->lost = 0; d->cnt = 0; d->over = 0;
        if (d->kind == K_PAD) { d->ps.packet = ~0u; if (KCALL(DiGamepad, KA(PADOP_STATE), KA(d->pad.id), &d->ps, 0ull)) r = DIERR_UNPLUGGED; }
        else {
            int others = 0;
            for (dev *x = devs; x; x = x->next) if (x->acquired && x->kind != K_PAD) others = 1;
            if (others) drain(); else { raw_rec q; cursor = ~0ull; KCALL(DiGamepad, KA(PADOP_RAW), &cursor, &q, 0ull); }     /* from now on */
        }
        for (int i = 0; i < d->no; i++) d->last[i] = value(d, &d->o[i]);
        if (r == DI_OK) d->acquired = 1;
    }
    int go = r == DI_OK && !thread_on;
    if (go) thread_on = 1;
    uunlock(&lk);
    if (go) { HANDLE t = m_thread(pump, NULL, 2); if (t) m_close(t); else thread_on = 0; }
    return r;
}
static HRESULT WINAPI d_unacquire(dev *d)
{
    ulock(&lk);
    int was = d->acquired;
    d->acquired = 0; d->lost = 0;
    uunlock(&lk);
    return was ? DI_OK : DI_NOEFFECT;
}
static HRESULT not_ours(dev *d)                               /* lk held */
{
    if (d->lost) { d->lost = 0; return DIERR_INPUTLOST; }
    return DIERR_NOTACQUIRED;
}
static HRESULT WINAPI d_state(dev *d, u32 n, u8 *out)
{
    if (!out || n != d->fmt_size || !n) return DIERR_INVALIDPARAM;
    HRESULT r = DI_OK;
    ulock(&lk);
    if (!usable(d)) r = not_ours(d);
    else if (d->kind == K_PAD) { if (!pad_read(d)) { d->acquired = 0; r = DIERR_INPUTLOST; } }
    else drain();
    if (r == DI_OK && !usable(d)) r = not_ours(d);
    if (r == DI_OK) {
        memset(out, 0, n);
        missing_hats(d, out);
        for (int i = 0; i < d->no; i++) {
            const obj *o = &d->o[i];
            if (o->ofs < 0) continue;
            s32 v = value(d, o);
            if (d->kind == K_MOUSE && o->val < 3 && !d->fmt_abs) v = (s32)(o->val == 0 ? d->mx - d->gx : o->val == 1 ? d->my - d->gy : d->mz - d->gz);
            if (o->type & T_BUTTON) out[o->ofs] = (u8)v; else memcpy(out + o->ofs, &v, 4);
        }
        d->gx = d->mx; d->gy = d->my; d->gz = d->mz;
    }
    uunlock(&lk);
    return r;
}
static HRESULT WINAPI d_data(dev *d, u32 size, u8 *out, u32 *n, u32 flags)
{
    if (!n || (size != sizeof(DOD) && size != 16)) return DIERR_INVALIDPARAM;
    HRESULT r = DI_OK;
    ulock(&lk);
    if (!d->cap) r = DIERR_NOTBUFFERED;
    else if (!usable(d)) r = not_ours(d);
    else {
        if (d->kind == K_PAD) pad_read(d); else drain();
        u32 k = *n < d->cnt ? *n : d->cnt;
        for (u32 i = 0; out && i < k; i++) memcpy(out + (u64)i * size, &d->buf[(d->head + i) % d->cap], size);
        *n = k;
        if (d->over) r = DI_BUFFEROVERFLOW;
        if (!(flags & 1)) { d->head = (d->head + k) % d->cap; d->cnt -= k; d->over = 0; }       /* DIGDD_PEEK */
    }
    uunlock(&lk);
    return r;
}
static HRESULT WINAPI d_setevent(dev *d, HANDLE ev) { if (d->acquired) return DIERR_ACQUIRED; d->ev = ev; return DI_OK; }
static HRESULT WINAPI d_coop(dev *d, HANDLE w, u32 f)
{
    int ex = f & 3, fg = f & 12;
    if (ex == 0 || ex == 3 || fg == 0 || fg == 12) return DIERR_INVALIDPARAM;
    if (!w && f != (2 | 8)) return (HRESULT)0x80070006;          /* E_HANDLE */
    if (d->acquired) return DIERR_ACQUIRED;
    if (d->kind == K_KBD && ex == 1 && fg == 8) return DIERR_UNSUPPORTED;
    d->hwnd = w; d->coop = f;
    return DI_OK;
}
static HRESULT WINAPI d_poll(dev *d) { if (!d->acquired) { ulock(&lk); HRESULT r = not_ours(d); uunlock(&lk); return r; } return d->kind == K_PAD ? DI_OK : DI_NOEFFECT; }
COM_STUBS(d_ok2, DI_OK)
COM_STUBS(d_unsup, DIERR_UNSUPPORTED)
static HRESULT WINAPI d_noeff(dev *d, const GUID *g, void *e, void **out, void *outer) { (void)d; (void)g; (void)e; (void)outer; if (out) *out = NULL; return DIERR_UNSUPPORTED; }
static const void *const d_vtbl[] = {
    d_qi, d_addref, d_release, d_caps, d_enumobj, d_getprop, d_setprop, d_acquire, d_unacquire, d_state, d_data, d_setformat, d_setevent,
    d_coop, d_objinfo, d_info, d_ok2_3, d_ok2_4, d_noeff, d_ok2_4 /* EnumEffects: none */, d_unsup_3, d_unsup_2, d_unsup_2, d_ok2_4, d_unsup_2, d_poll, d_unsup_5,
    d_unsup_5, d_unsup_5, d_unsup_4, d_unsup_4, d_unsup_2,
};

/* ---- IDirectInput8 ------------------------------------------------------------------------------------ */
static HRESULT WINAPI i_qi(di8 *o, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, o->wide ? &IID_IDirectInput8W_ : &IID_IDirectInput8A_)) { m_inc(&o->refs); *out = o; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI i_addref(di8 *o) { return m_inc(&o->refs); }
static u32 WINAPI i_release(di8 *o) { u32 r = m_dec(&o->refs); if (!r) proc_free(o); return r; }
static int same_inst(const GUID *g, const pad_info *i)
{
    dev *t = proc_alloc(sizeof *t);
    INSTW w;
    if (!t) return 0;
    memset(t, 0, sizeof *t);
    t->kind = K_PAD; t->pad = *i;
    fill_inst(t, &w);
    proc_free(t);
    return guid_eq(g, &w.inst) || guid_eq(g, &w.prod);
}
static int find_pad(const GUID *g, pad_info *i)
{
    for (u64 k = 0; KCALL(DiGamepad, KA(PADOP_ENUM), k, i, 0ull) == 0; k++) if (same_inst(g, i)) return 1;
    return 0;
}
static HRESULT WINAPI i_create(di8 *o, const GUID *g, void **out, IUnknown *outer)
{
    if (!out || !g) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    pad_info pi;
    memset(&pi, 0, sizeof pi);
    int kind = guid_eq(g, &GUID_SysKeyboard_) ? K_KBD : guid_eq(g, &GUID_SysMouse_) ? K_MOUSE : K_PAD;
    if (kind == K_PAD && !find_pad(g, &pi)) return DIERR_DEVICENOTREG;
    dev *d = proc_alloc(sizeof *d);
    if (!d) return E_OUTOFMEMORY;
    memset(d, 0, sizeof *d);
    d->vtbl = d_vtbl; d->refs = 1; d->wide = o->wide; d->kind = kind; d->pad = pi; d->coop = 2 | 8;
    make_objects(d);
    ulock(&lk);
    d->next = devs; devs = d;
    uunlock(&lk);
    *out = d;
    return DI_OK;
}
static HRESULT WINAPI i_enum(di8 *o, u32 cls, enum_cb cb, void *ctx, u32 flags)
{
    if (!cb) return DIERR_INVALIDPARAM;
    if (flags & 0x100) return DI_OK;                          /* DIEDFL_FORCEFEEDBACK: none has effects here */
    dev *t = proc_alloc(sizeof *t);
    if (!t) return E_OUTOFMEMORY;
    memset(t, 0, sizeof *t);
    int more = 1;
    for (int k = 0; more; k++) {
        t->kind = k == 0 ? K_MOUSE : k == 1 ? K_KBD : K_PAD;
        if (k >= 2 && KCALL(DiGamepad, KA(PADOP_ENUM), KA((k - 2)), &t->pad, 0ull)) break;
        u32 ty = dev_type(t) & 0xFF;
        if (!(cls <= 1 || (cls == 2 && k == 0) || (cls == 3 && k == 1) || (cls == 4 && k >= 2) || cls == ty)) continue;
        INSTW w; INSTA a;
        fill_inst(t, &w);
        if (!o->wide) inst_to_a(&w, &a);
        more = cb(o->wide ? (void *)&w : (void *)&a, ctx);
    }
    proc_free(t);
    return DI_OK;
}
static HRESULT WINAPI i_status(di8 *o, const GUID *g)
{
    (void)o;
    pad_info i;
    if (!g) return E_POINTER;
    return guid_eq(g, &GUID_SysKeyboard_) || guid_eq(g, &GUID_SysMouse_) || find_pad(g, &i) ? DI_OK : 1 /* DI_NOTATTACHED */;
}
static HRESULT WINAPI i_find(di8 *o, const GUID *cls, const void *name, GUID *out) { (void)o; (void)cls; (void)name; if (out) memset(out, 0, sizeof *out); return DIERR_DEVICENOTREG; }
static const void *const i_vtbl[] = { i_qi, i_addref, i_release, i_create, i_enum, i_status, d_ok2_3, d_ok2_3, i_find, d_unsup_6, d_unsup_5 };

static HRESULT make(int wide, void **out)
{
    di8 *o = proc_alloc(sizeof *o);
    if (!o) return E_OUTOFMEMORY;
    o->vtbl = i_vtbl; o->refs = 1; o->wide = wide;
    *out = o;
    return DI_OK;
}
static HRESULT WINAPI DirectInput8Create(HANDLE inst, u32 ver, const IID *iid, void **out, IUnknown *outer)
{
    if (!out || !iid) return E_POINTER;
    *out = NULL;
    if (!inst) return DIERR_INVALIDPARAM;
    if (ver < 0x800) return ver ? DIERR_OLDDIRECTINPUTVERSION : DIERR_NOTINITIALIZED;
    if (ver > 0x800) return DIERR_BETADIRECTINPUTVERSION;
    if (outer) return CLASS_E_NOAGGREGATION;
    int w = guid_eq(iid, &IID_IDirectInput8W_);
    if (!w && !guid_eq(iid, &IID_IDirectInput8A_) && !guid_eq(iid, &IID_IUnknown_)) return E_NOINTERFACE;
    return make(w, out);
}

static HRESULT WINAPI cf_qi(IClassFactory *f, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IClassFactory_)) { *out = f; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI cf_ref(IClassFactory *f) { (void)f; return 2; }
static HRESULT WINAPI cf_create(IClassFactory *f, IUnknown *outer, const IID *iid, void **out)
{
    (void)f;
    if (!out) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    int w = guid_eq(iid, &IID_IDirectInput8W_);
    return w || guid_eq(iid, &IID_IDirectInput8A_) || guid_eq(iid, &IID_IUnknown_) ? make(w, out) : E_NOINTERFACE;
}
static HRESULT WINAPI cf_lock(IClassFactory *f, BOOL l) { (void)f; (void)l; return S_OK; }
static const void *const cf_vtbl[] = { cf_qi, cf_ref, cf_ref, cf_create, cf_lock };
static struct { const void *vtbl; } factory = { cf_vtbl };
static HRESULT dinput_class(const CLSID *clsid, const IID *iid, void **out)
{
    if (!guid_eq(clsid, &CLSID_DirectInput8_)) return CLASS_E_CLASSNOTAVAILABLE;
    return cf_qi((IClassFactory *)&factory, iid, out);
}
BUILTIN_CLASS_PROVIDER(dinput_class);
static HRESULT WINAPI DllGetClassObject(const CLSID *c, const IID *i, void **o) { if (!c || !i || !o) return E_POINTER; return dinput_class(c, i, o); }
static HRESULT WINAPI DllCanUnloadNow(void) { return S_FALSE; }

#define E(n) { #n, (void *)n }
static const export_t dinput_exports[] = { E(DirectInput8Create), E(DllCanUnloadNow), E(DllGetClassObject), { NULL, NULL } };
USER_DLL(dinput8, "dinput8.dll", dinput_exports);
