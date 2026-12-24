/*
 * xinput.c - XInput (xinput1_4, 1_3, 1_2, 1_1 and 9_1_0.dll) inside
 * portals.dll. Portals has no driver for game controllers yet, so every slot
 * answers ERROR_DEVICE_NOT_CONNECTED, which is what a program sees on a
 * Windows PC without a pad: games start and use keyboard and mouse.
 */
#include "../../mmdevapi/media.h"

#define ERROR_DEVICE_NOT_CONNECTED_ 1167
#define ERROR_BAD_ARGUMENTS_ 160
#define ERROR_EMPTY_ 4306
static u32 slot(u32 i) { return i < 4 ? ERROR_DEVICE_NOT_CONNECTED_ : ERROR_BAD_ARGUMENTS_; }

static u32 WINAPI XInputGetState(u32 i, void *state) { if (!state) return ERROR_BAD_ARGUMENTS_; memset(state, 0, 16); return slot(i); }
static u32 WINAPI XInputSetState(u32 i, const void *vib) { return vib ? slot(i) : ERROR_BAD_ARGUMENTS_; }
static u32 WINAPI XInputGetCapabilities(u32 i, u32 flags, void *caps) { if (!caps || flags & ~1u) return ERROR_BAD_ARGUMENTS_; memset(caps, 0, 20); return slot(i); }
static u32 WINAPI XInputGetCapabilitiesEx(u32 one, u32 i, u32 flags, void *caps) { (void)one; return XInputGetCapabilities(i, flags, caps); }
static void WINAPI XInputEnable(BOOL on) { (void)on; }
static u32 WINAPI XInputGetDSoundAudioDeviceGuids(u32 i, GUID *render, GUID *capture)
{
    if (!render || !capture) return ERROR_BAD_ARGUMENTS_;
    memset(render, 0, sizeof *render); memset(capture, 0, sizeof *capture);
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
static u32 WINAPI XInputGetBatteryInformation(u32 i, u8 type, u8 *info) { (void)type; if (!info) return ERROR_BAD_ARGUMENTS_; info[0] = info[1] = 0; return slot(i); }   /* BATTERY_TYPE_DISCONNECTED */
static u32 WINAPI XInputGetKeystroke(u32 i, u32 reserved, void *key)
{
    (void)reserved;
    if (!key) return ERROR_BAD_ARGUMENTS_;
    memset(key, 0, 8);
    return i == 0xFF ? ERROR_EMPTY_ : slot(i);                      /* XUSER_INDEX_ANY: no key from any pad */
}
/* by ordinal only (100-103) in the real DLLs */
static u32 WINAPI XInputGetStateEx(u32 i, void *state) { return XInputGetState(i, state); }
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

#define E(n) { #n, (void *)n }
static const export_t xinput_exports[] = {
    E(XInputCancelGuideButtonWait), E(XInputEnable), E(XInputGetAudioDeviceIds), E(XInputGetBatteryInformation), E(XInputGetCapabilities),
    E(XInputGetCapabilitiesEx), E(XInputGetDSoundAudioDeviceGuids), E(XInputGetKeystroke), E(XInputGetState), E(XInputGetStateEx),
    E(XInputPowerOffController), E(XInputSetState), E(XInputWaitForGuideButton), { NULL, NULL }
};
USER_DLL(xinput1_4, "xinput1_4.dll", xinput_exports);
USER_DLL(xinput1_3, "xinput1_3.dll", xinput_exports);
USER_DLL(xinput1_2, "xinput1_2.dll", xinput_exports);
USER_DLL(xinput1_1, "xinput1_1.dll", xinput_exports);
USER_DLL(xinput9_1_0, "xinput9_1_0.dll", xinput_exports);
