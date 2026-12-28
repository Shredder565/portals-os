/*
 * xinput.c - XInput (xinput1_4, 1_3, 1_2, 1_1 and 9_1_0.dll) inside
 * portals.dll, on the kernel's list of game controllers (system call
 * GAMEPAD_SYS, ../gamepad_abi.h; drivers/input/gamepad*.c, drivers/usb/xpad.c
 * and hid.c). The four slots hold Xbox 360 and Xbox One pads and - unlike on
 * Windows - DualShock 4 and DualSense pads, with their buttons in the places
 * of an Xbox pad's. Vibration goes to the pad's two motors.
 */
#include "../../mmdevapi/media.h"
#include "../gamepad_abi.h"

USER_SYSCALL(XiGamepad, 0x1E60);
_Static_assert(GAMEPAD_SYS == 0x1E60, "gamepad system call number");

#define ERROR_DEVICE_NOT_CONNECTED_ 1167
#define ERROR_BAD_ARGUMENTS_ 160
#define ERROR_EMPTY_ 4306
typedef struct { u16 wButtons; u8 bLeftTrigger, bRightTrigger; s16 lx, ly, rx, ry; } XGP;
typedef struct { u32 packet; XGP g; } XSTATE;
typedef struct { u8 Type, SubType; u16 Flags; XGP Gamepad; u16 left, right; } XCAPS;      /* 20 bytes */
_Static_assert(sizeof(XSTATE) == 16 && sizeof(XCAPS) == 20, "XInput structures");

static volatile int disabled;                       /* XInputEnable(FALSE): neutral data, motors off */
static u32 last_motors[4];

static u32 slot_state(u32 i, pad_state *s)
{
    if (i >= 4) return ERROR_BAD_ARGUMENTS_;
    return KCALL(XiGamepad, KA(PADOP_XINPUT), KA(i), s, 0ull) ? ERROR_DEVICE_NOT_CONNECTED_ : 0;
}
static int slot_info(u32 i, pad_info *inf)
{
    u64 id = i < 4 ? KCALL(XiGamepad, KA(PADOP_XSLOT), KA(i), 0ull, 0ull) : 0;
    if (!id) return 0;
    for (u64 k = 0; KCALL(XiGamepad, KA(PADOP_ENUM), k, inf, 0ull) == 0; k++) if (inf->id == (u32)(id - 1)) return 1;
    return 0;
}
static u32 get_state(u32 i, XSTATE *st, u16 mask)
{
    pad_state s;
    if (!st) return ERROR_BAD_ARGUMENTS_;
    memset(st, 0, sizeof *st);
    u32 r = slot_state(i, &s);
    if (r) return r;
    st->packet = s.packet;
    if (disabled) return 0;
    st->g = (XGP){ (u16)(s.xbtn & mask), s.lt, s.rt, s.lx, s.ly, s.rx, s.ry };
    return 0;
}
static u32 WINAPI XInputGetState(u32 i, void *state) { return get_state(i, state, 0xF3FF); }
static u32 motors(u32 i, u32 v)
{
    u64 id = KCALL(XiGamepad, KA(PADOP_XSLOT), KA(i), 0ull, 0ull);
    if (!id) return ERROR_DEVICE_NOT_CONNECTED_;
    KCALL(XiGamepad, KA(PADOP_RUMBLE), id - 1, KA(v), 0ull);
    return 0;
}
static u32 WINAPI XInputSetState(u32 i, const void *vib)
{
    if (!vib || i >= 4) return ERROR_BAD_ARGUMENTS_;
    u32 v = *(const u32 *)vib;                      /* wLeftMotorSpeed (big) | wRightMotorSpeed << 16 */
    last_motors[i] = v;
    return motors(i, disabled ? 0 : v);
}
static u32 WINAPI XInputGetCapabilities(u32 i, u32 flags, void *caps)
{
    if (!caps || flags & ~1u) return ERROR_BAD_ARGUMENTS_;
    XCAPS *c = caps;
    memset(c, 0, sizeof *c);
    pad_info inf;
    if (i >= 4) return ERROR_BAD_ARGUMENTS_;
    if (!slot_info(i, &inf)) return ERROR_DEVICE_NOT_CONNECTED_;
    c->Type = 1; c->SubType = 1;                    /* XINPUT_DEVTYPE_GAMEPAD, XINPUT_DEVSUBTYPE_GAMEPAD */
    c->Flags = (u16)((inf.motors ? 1 : 0) | (inf.kind == PAD_KIND_X360W ? 2 : 0));      /* force feedback, wireless */
    c->Gamepad = (XGP){ 0xF3FF, 255, 255, (s16)0xFFC0, (s16)0xFFC0, (s16)0xFFC0, (s16)0xFFC0 };       /* resolutions, as Windows reports them */
    if (inf.motors) c->left = c->right = 0xFF;
    return 0;
}
static u32 WINAPI XInputGetCapabilitiesEx(u32 one, u32 i, u32 flags, void *caps)
{
    (void)one;
    if (!caps) return ERROR_BAD_ARGUMENTS_;
    memset(caps, 0, 32);                            /* XINPUT_CAPABILITIES, vendor, product, version, unknown */
    u32 r = XInputGetCapabilities(i, flags, caps);
    pad_info inf;
    if (!r && slot_info(i, &inf)) { u16 *x = (u16 *)((u8 *)caps + 20); x[0] = inf.vid; x[1] = inf.pid; x[2] = inf.version; }
    return r;
}
static void WINAPI XInputEnable(BOOL on)
{
    disabled = !on;
    for (u32 i = 0; i < 4; i++) if (last_motors[i]) motors(i, on ? last_motors[i] : 0);
}
static u32 slot(u32 i) { pad_state s; return slot_state(i, &s); }
static u32 WINAPI XInputGetDSoundAudioDeviceGuids(u32 i, GUID *render, GUID *capture)
{
    if (!render || !capture) return ERROR_BAD_ARGUMENTS_;
    memset(render, 0, sizeof *render); memset(capture, 0, sizeof *capture);     /* GUID_NULL: no headset on the pad */
    return slot(i);
}
static u32 WINAPI XInputGetAudioDeviceIds(u32 i, wchar *render, u32 *nr, wchar *capture, u32 *nc)
{
    if (render && nr && *nr) render[0] = 0;
    if (capture && nc && *nc) capture[0] = 0;
    if (nr) *nr = 0;
    if (nc) *nc = 0;
    return slot(i);
}
static u32 WINAPI XInputGetBatteryInformation(u32 i, u8 type, u8 *info)
{
    if (!info) return ERROR_BAD_ARGUMENTS_;
    info[0] = info[1] = 0;                          /* BATTERY_TYPE_DISCONNECTED */
    pad_state s;
    u32 r = slot_state(i, &s);
    if (r || type) return r;                        /* type 1: a headset - none */
    pad_info inf;
    if (slot_info(i, &inf) && inf.kind == PAD_KIND_X360W) { info[0] = 0xFF; info[1] = 3; return 0; }     /* unknown type */
    info[0] = 1; info[1] = 3;                       /* wired, full */
    return 0;
}
/* Keystrokes: what changed since the last call, one at a time (VK_PAD_*). Repeats after 400 ms, then every 100. */
static struct { u16 rep; u64 due; } ks[4];
static u32 keys_of(const pad_state *s)              /* bits 0..15 buttons, 16 / 17 triggers */
{
    return (u32)(s->xbtn & 0xF3FF) | (s->lt > 30 ? 1u << 16 : 0) | (s->rt > 30 ? 1u << 17 : 0);
}
static u32 ks_prev[4];
static u32 WINAPI XInputGetKeystroke(u32 i, u32 reserved, void *key)
{
    static const u16 vk[18] = { 0x5810, 0x5811, 0x5812, 0x5813, 0x5814, 0x5815, 0x5816, 0x5817, 0x5805, 0x5804, 0, 0, 0x5800, 0x5801, 0x5802, 0x5803, 0x5806, 0x5807 };
    (void)reserved;
    if (!key || (i >= 4 && i != 0xFF)) return ERROR_BAD_ARGUMENTS_;
    memset(key, 0, 8);
    int any = 0;
    for (u32 k = i == 0xFF ? 0 : i; k < (i == 0xFF ? 4 : i + 1); k++) {
        pad_state s;
        if (slot_state(k, &s)) { ks_prev[k] = 0; ks[k].rep = 0; continue; }
        any = 1;
        u32 now = keys_of(&s), d = now ^ ks_prev[k];
        u64 t = tick_ms();
        int b = d ? __builtin_ctz(d) : -1, flags;
        if (b >= 0) {
            ks_prev[k] ^= 1u << b;
            flags = (now >> b) & 1 ? 1 : 2;         /* XINPUT_KEYSTROKE_KEYDOWN / KEYUP */
            ks[k].rep = flags == 1 ? (u16)(b + 1) : ks[k].rep == b + 1 ? 0 : ks[k].rep;
            ks[k].due = t + 400;
        } else if (ks[k].rep && t >= ks[k].due) { b = ks[k].rep - 1; flags = 5; ks[k].due = t + 100; }
        else continue;
        ((u16 *)key)[0] = vk[b]; ((u16 *)key)[2] = (u16)flags; ((u8 *)key)[6] = (u8)k;
        return 0;
    }
    return any || i == 0xFF ? ERROR_EMPTY_ : ERROR_DEVICE_NOT_CONNECTED_;
}
/* by ordinal only (100-103) in the real DLLs */
static u32 WINAPI XInputGetStateEx(u32 i, void *state) { return get_state(i, state, 0xF7FF); }      /* with the guide button */
static u32 WINAPI XInputWaitForGuideButton(u32 i, u32 flags, void *ev) { (void)flags; (void)ev; return slot(i); }
static u32 WINAPI XInputCancelGuideButtonWait(u32 i) { return slot(i); }
static u32 WINAPI XInputPowerOffController(u32 i) { return slot(i); }

static const struct { u16 ord; const char *name; } ords[] = {
    { 2, "XInputGetState" }, { 3, "XInputSetState" }, { 4, "XInputGetCapabilities" }, { 5, "XInputEnable" }, { 6, "XInputGetDSoundAudioDeviceGuids" },
    { 7, "XInputGetBatteryInformation" }, { 8, "XInputGetKeystroke" }, { 100, "XInputGetStateEx" }, { 101, "XInputWaitForGuideButton" },
    { 102, "XInputCancelGuideButtonWait" }, { 103, "XInputPowerOffController" }, { 108, "XInputGetCapabilitiesEx" },
};
const char *xinput_ordinal_name(const char *dll, u16 ord);             /* asked by win32/dsound's media_ordinal_name */
const char *xinput_ordinal_name(const char *dll, u16 ord)
{
    static const char pre[] = "xinput";
    for (int i = 0; i < 6; i++) if ((dll[i] | 0x20) != pre[i]) return NULL;
    for (size_t i = 0; i < sizeof ords / sizeof ords[0]; i++) if (ords[i].ord == ord) return ords[i].name;
    return NULL;
}

/* for Settings > Controllers: the kernel's list and states as they are (gamepad_abi.h) */
static uptr WINAPI PortalsGamepad(uptr op, uptr a, void *b, uptr c) { return KCALL(XiGamepad, op, a, b, c); }

#define E(n) { #n, (void *)n }
static const export_t xinput_exports[] = {
    E(PortalsGamepad),
    E(XInputCancelGuideButtonWait), E(XInputEnable), E(XInputGetAudioDeviceIds), E(XInputGetBatteryInformation), E(XInputGetCapabilities),
    E(XInputGetCapabilitiesEx), E(XInputGetDSoundAudioDeviceGuids), E(XInputGetKeystroke), E(XInputGetState), E(XInputGetStateEx),
    E(XInputPowerOffController), E(XInputSetState), E(XInputWaitForGuideButton), { NULL, NULL }
};
USER_DLL(xinput1_4, "xinput1_4.dll", xinput_exports);
USER_DLL(xinput1_3, "xinput1_3.dll", xinput_exports);
USER_DLL(xinput1_2, "xinput1_2.dll", xinput_exports);
USER_DLL(xinput1_1, "xinput1_1.dll", xinput_exports);
USER_DLL(xinput9_1_0, "xinput9_1_0.dll", xinput_exports);
