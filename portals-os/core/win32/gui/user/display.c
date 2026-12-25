/*
 * display.c - user32 display settings: EnumDisplayDevices(A/W),
 * EnumDisplaySettings(Ex)(A/W), ChangeDisplaySettings(Ex)(A/W) over the
 * system call NR_Display (kernel/display.c). The modes are those of the
 * kapi.h displays (core/drivers/gpu); after a change every top-level window
 * gets WM_DISPLAYCHANGE and GetSystemMetrics(SM_CXSCREEN/SM_CYSCREEN) and the
 * work area follow the new size.
 */
#include "u.h"

GUI_SYSCALL(NtDisplay, 0x10C0);
_Static_assert(NR_Display == 0x10C0, "display system call number");

/* DEVMODEW / DEVMODEA field offsets (x64; the A version has 32-byte name fields) */
#define DM_BITSPERPEL       0x00040000
#define DM_PELSWIDTH        0x00080000
#define DM_PELSHEIGHT       0x00100000
#define DM_DISPLAYFLAGS     0x00200000
#define DM_DISPLAYFREQUENCY 0x00400000
#define DM_POSITION         0x00000020
#define ENUM_CURRENT_SETTINGS  ((DWORD)-1)
#define ENUM_REGISTRY_SETTINGS ((DWORD)-2)
#define CDS_UPDATEREGISTRY 0x00000001
#define CDS_TEST           0x00000002
#define DISP_CHANGE_BADPARAM (-5)
#define DISP_CHANGE_BADFLAGS (-4)

typedef struct { int name_bytes; int size; } dm_layout;
static const dm_layout DMW = { 64, 220 }, DMA = { 32, 156 };
/* offsets after the device name */
#define O_SPEC 0
#define O_DRVVER 2
#define O_SIZE 4
#define O_EXTRA 6
#define O_FIELDS 8
#define O_POS 12
#define O_LOGPIX(l) ((l)->name_bytes * 2 + 38)
#define O_BPP(l)    ((l)->name_bytes * 2 + 40)
#define O_W(l)      ((l)->name_bytes * 2 + 44)
#define O_H(l)      ((l)->name_bytes * 2 + 48)
#define O_FLAGS(l)  ((l)->name_bytes * 2 + 52)
#define O_FREQ(l)   ((l)->name_bytes * 2 + 56)

static u32 rd32(const void *p, int off) { u32 v; memcpy(&v, (const u8 *)p + off, 4); return v; }
static void wr32(void *p, int off, u32 v) { memcpy((u8 *)p + off, &v, 4); }
static void wr16(void *p, int off, u16 v) { memcpy((u8 *)p + off, &v, 2); }

/* "\\.\DISPLAY1" -> 0; NULL -> the primary display */
static int device_index(const wchar *w, const char *a)
{
    char n[40];
    if (w) { int i = 0; for (; w[i] && i < 39; i++) n[i] = (char)w[i]; n[i] = 0; }
    else if (a) { strncpy(n, a, 39); n[39] = 0; }
    else {
        dsp_device d;
        for (int i = 0; i < 8; i++) if (SYS(NtDisplay, DSP_DEVICE, i, 0, &d) && (d.flags & 4)) return i;
        return 0;
    }
    const char *p = n + strlen(n);
    while (p > n && p[-1] >= '0' && p[-1] <= '9') p--;
    int k = 0;
    while (*p >= '0' && *p <= '9') k = k * 10 + (*p++ - '0');
    return k > 0 ? k - 1 : -1;
}

static void fill_devmode(void *dm, const dm_layout *l, const dsp_mode *m, const char *name, int unicode)
{
    memset(dm, 0, (size_t)l->size);
    if (unicode) { wchar *wn = dm; for (int i = 0; name[i] && i < 31; i++) wn[i] = (u8)name[i]; }
    else strncpy(dm, name, 31);
    u8 *b = (u8 *)dm + l->name_bytes;
    wr16(b, O_SPEC, 0x0401); wr16(b, O_DRVVER, 0x0401); wr16(b, O_SIZE, (u16)l->size); wr16(b, O_EXTRA, 0);
    wr32(b, O_FIELDS, DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY | DM_POSITION);
    wr32(dm, O_BPP(l) - 0, m->bpp);
    wr32(dm, O_W(l), m->width);
    wr32(dm, O_H(l), m->height);
    wr32(dm, O_FREQ(l), m->refresh);
    wr16(dm, O_LOGPIX(l), 96);
}

static BOOL enum_settings(int dev, DWORD mode, void *dm, const dm_layout *l, int unicode)
{
    if (!dm || dev < 0) return FALSE;
    dsp_mode m;
    u64 ok;
    if (mode == ENUM_CURRENT_SETTINGS) ok = SYS(NtDisplay, DSP_CURRENT, dev, 0, &m);
    else if (mode == ENUM_REGISTRY_SETTINGS) ok = SYS(NtDisplay, DSP_REGISTRY, dev, 0, &m);
    else ok = SYS(NtDisplay, DSP_MODE, dev, mode, &m);
    if (!ok) { TEB_LAST_ERROR(teb()) = 18; return FALSE; }      /* ERROR_NO_MORE_FILES */
    dsp_device d;
    char name[40] = "";
    if (SYS(NtDisplay, DSP_DEVICE, dev, 0, &d)) for (int i = 0; d.name[i] && i < 31; i++) { name[i] = (char)d.name[i]; name[i + 1] = 0; }
    fill_devmode(dm, l, &m, name, unicode);
    return TRUE;
}

BOOL WINAPI EnumDisplaySettingsExW(const wchar *dev, DWORD mode, void *dm, DWORD flags)
{ (void)flags; return enum_settings(device_index(dev, NULL), mode, dm, &DMW, 1); }
BOOL WINAPI EnumDisplaySettingsW(const wchar *dev, DWORD mode, void *dm) { return EnumDisplaySettingsExW(dev, mode, dm, 0); }
BOOL WINAPI EnumDisplaySettingsExA(const char *dev, DWORD mode, void *dm, DWORD flags)
{ (void)flags; return enum_settings(dev ? device_index(NULL, dev) : device_index(NULL, NULL), mode, dm, &DMA, 0); }
BOOL WINAPI EnumDisplaySettingsA(const char *dev, DWORD mode, void *dm) { return EnumDisplaySettingsExA(dev, mode, dm, 0); }

static LONG change(int dev, const void *dm, const dm_layout *l, DWORD flags)
{
    if (dev < 0) return DISP_CHANGE_BADPARAM;
    u64 f = 0;
    if (flags & CDS_TEST) f |= DSPF_TEST;
    if (flags & CDS_UPDATEREGISTRY) f |= DSPF_SAVE;
    u32 w = 0, h = 0, hz = 0;
    if (!dm) f |= DSPF_DEFAULT;
    else {
        const u8 *b = (const u8 *)dm + l->name_bytes;
        u32 fields = rd32(b, O_FIELDS);
        if ((fields & DM_BITSPERPEL) && rd32(dm, O_BPP(l)) && rd32(dm, O_BPP(l)) != 32) return -2;   /* DISP_CHANGE_BADMODE */
        if (fields & DM_PELSWIDTH) w = rd32(dm, O_W(l));
        if (fields & DM_PELSHEIGHT) h = rd32(dm, O_H(l));
        if (fields & DM_DISPLAYFREQUENCY) hz = rd32(dm, O_FREQ(l));
        if (w > 0xFFFF || h > 0xFFFF || hz > 0xFFFF) return -2;
    }
    const LONG r = (LONG)(s64)SYS(NtDisplay, DSP_SET, dev, (u64)w | (u64)h << 16 | (u64)hz << 32 | f << 48, 0);
    /* Windows sends WM_DISPLAYCHANGE before this function returns; the kernel posts it. This thread's windows get it now: programs
     * tell their own changes from others' by whether it comes during the call. */
    if (!r && !(flags & CDS_TEST)) {
        static BOOL (WINAPI *peek)(MSG *, HWND, UINT, UINT, UINT);
        if (!peek) peek = (BOOL (WINAPI *)(MSG *, HWND, UINT, UINT, UINT))find_export(find_dll("user32.dll"), "PeekMessageW");
        MSG m;
        for (int i = 0; i < 256 && peek && peek(&m, NULL, 0x7E, 0x7E, PM_REMOVE); i++) DispatchMessageW(&m);
    }
    return r;
}

LONG WINAPI ChangeDisplaySettingsExW(const wchar *dev, const void *dm, HWND hwnd, DWORD flags, void *lparam)
{ (void)hwnd; (void)lparam; return change(device_index(dev, NULL), dm, &DMW, flags); }
LONG WINAPI ChangeDisplaySettingsExA(const char *dev, const void *dm, HWND hwnd, DWORD flags, void *lparam)
{ (void)hwnd; (void)lparam; return change(dev ? device_index(NULL, dev) : device_index(NULL, NULL), dm, &DMA, flags); }
LONG WINAPI ChangeDisplaySettingsW(const void *dm, DWORD flags) { return ChangeDisplaySettingsExW(NULL, dm, NULL, flags, NULL); }
LONG WINAPI ChangeDisplaySettingsA(const void *dm, DWORD flags) { return ChangeDisplaySettingsExA(NULL, dm, NULL, flags, NULL); }

/* DISPLAY_DEVICEW: cb, DeviceName[32], DeviceString[128], StateFlags, DeviceID[128], DeviceKey[128];
 * DISPLAY_DEVICEA: the same with CHAR. Adapters only (lpDevice NULL); monitors: one per adapter. */
static BOOL enum_devices(const char *parent, DWORD i, void *dd, int unicode)
{
    if (!dd) return FALSE;
    u32 cb = rd32(dd, 0);
    int cs = unicode ? 2 : 1;
    if (cb < (u32)(4 + 32 * cs + 128 * cs + 4)) return FALSE;
    dsp_device d;
    char name[40], desc[130], id[140];
    if (parent) {                                     /* the monitor of adapter "\\.\DISPLAYn" */
        int k = device_index(NULL, parent);
        if (i != 0 || k < 0 || !SYS(NtDisplay, DSP_DEVICE, k, 0, &d)) return FALSE;
        fmt_snprintf(name, sizeof name, "%s\\Monitor0", parent);
        strcpy(desc, "Generic PnP Monitor");
        strcpy(id, "MONITOR\\Default_Monitor");
        d.flags = 3;                                  /* ACTIVE | ATTACHED */
    } else {
        if (!SYS(NtDisplay, DSP_DEVICE, i, 0, &d)) return FALSE;
        int k = 0;
        for (; d.name[k] && k < 39; k++) name[k] = (char)d.name[k];
        name[k] = 0;
        for (k = 0; d.desc[k] && k < 127; k++) desc[k] = (char)d.desc[k];
        desc[k] = 0;
        char drv[64];
        for (k = 0; d.id[k] && k < 63; k++) drv[k] = (char)d.id[k];
        drv[k] = 0;
        fmt_snprintf(id, sizeof id, "PORTALS\\%s", drv);
    }
    u8 *b = (u8 *)dd + 4;
    memset(b, 0, cb - 4);
    if (unicode) {
        wchar *n = (wchar *)b, *s = n + 32;
        for (int k = 0; name[k] && k < 31; k++) n[k] = (u8)name[k];
        for (int k = 0; desc[k] && k < 127; k++) s[k] = (u8)desc[k];
        wr32(b, 64 + 256, d.flags);
        if (cb >= 4 + 64 + 256 + 4 + 256) { wchar *di = (wchar *)(b + 64 + 256 + 4); for (int k = 0; id[k] && k < 127; k++) di[k] = (u8)id[k]; }
    } else {
        strncpy((char *)b, name, 31);
        strncpy((char *)b + 32, desc, 127);
        wr32(b, 32 + 128, d.flags);
        if (cb >= 4 + 32 + 128 + 4 + 128) strncpy((char *)b + 32 + 128 + 4, id, 127);
    }
    return TRUE;
}

BOOL WINAPI EnumDisplayDevicesW(const wchar *dev, DWORD i, void *dd, DWORD flags)
{
    (void)flags;
    char p[40];
    if (dev) { int k = 0; for (; dev[k] && k < 39; k++) p[k] = (char)dev[k]; p[k] = 0; }
    return enum_devices(dev ? p : NULL, i, dd, 1);
}
BOOL WINAPI EnumDisplayDevicesA(const char *dev, DWORD i, void *dd, DWORD flags) { (void)flags; return enum_devices(dev, i, dd, 0); }
