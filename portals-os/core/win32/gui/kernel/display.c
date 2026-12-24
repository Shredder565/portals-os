/*
 * display.c - display settings for user32 (ChangeDisplaySettingsEx,
 * EnumDisplaySettings, EnumDisplayDevices: system call NR_Display) and the
 * shell commands "mode" and "gfxbench". The displays themselves are the
 * kapi.h displays (core/drivers/gpu); wm.c changes the desktop's mode.
 */
#include "gui.h"

static display_mode_t saved_mode;           /* "registry" settings (CDS_UPDATEREGISTRY) */
/* ... kept in the registry like Windows' DefaultSettings.XResolution / YResolution, so the
 * desktop comes back in that mode after a restart (display_load_saved, called by gui_desktop). */
int cm_kget(const char *path, const char *value, u32 *type, void *buf, u32 *size);
int cm_kset(const char *path, const char *value, u32 type, const void *data, u32 size);
#define VIDEO_KEY "MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Video\\Portals\\0000"
static volatile int save_pending;

void display_load_saved(void)
{
    u32 w = 0, h = 0, sz = 4, type = 0;
    if (cm_kget(VIDEO_KEY, "DefaultSettings.XResolution", &type, &w, &sz) || type != 4) return;
    sz = 4;
    if (cm_kget(VIDEO_KEY, "DefaultSettings.YResolution", &type, &h, &sz) || type != 4) return;
    if (w < 640 || h < 480 || w > 8192 || h > 8192) return;
    W32_LOCK();
    saved_mode.width = (u16)w; saved_mode.height = (u16)h; saved_mode.refresh = 0;
    if (!g_user_mode_set && !g_gui_active) {
        display_t *d = display_primary();
        display_mode_t m[GPU_MODES_MAX];
        int n = d && d->get_modes ? d->get_modes(d, m, GPU_MODES_MAX) : 0, ok = 0;
        for (int k = 0; k < n; k++) if (m[k].width == w && m[k].height == h) ok = 1;
        if (ok && d && (d->caps & DCAP_MODESET)) { g_desktop_w = (int)w; g_desktop_h = (int)h; kg_log("[gui] display: saved mode %ux%u (registry)\n", w, h); }
    }
    W32_UNLOCK();
}
static void save_mode_now(void)
{
    u32 w = saved_mode.width, h = saved_mode.height;
    cm_kset(VIDEO_KEY, "DefaultSettings.XResolution", 4, &w, 4);
    cm_kset(VIDEO_KEY, "DefaultSettings.YResolution", 4, &h, 4);
    kg_log("[gui] display: mode %ux%u saved in the registry\n", w, h);
}

static display_t *dev(int i) { return display_get(i); }
static int primary_index(void)
{
    for (int i = 0; i < display_count(); i++) if (display_get(i) == display_primary()) return i;
    return 0;
}

static int list_modes(display_t *d, display_mode_t *m)
{
    int n = d && d->get_modes ? d->get_modes(d, m, GPU_MODES_MAX) : 0;
    if (!n && d && d->mode.width) { m[0] = d->mode; n = 1; }
    return n;
}

/* DISP_CHANGE_*: 0 successful, -1 failed, -2 bad mode, -5 bad parameter */
static int change(int i, u32 w, u32 h, u32 hz, u32 flags)
{
    display_t *d = dev(i);
    if (!d) return -5;
    display_mode_t m[GPU_MODES_MAX];
    int n = list_modes(d, m), found = 0;
    if (flags & DSPF_DEFAULT) {
        if (saved_mode.width) { w = saved_mode.width; h = saved_mode.height; hz = 0; }
        else for (int k = 0; k < n; k++) if (m[k].flags & DMODE_PREFERRED) { w = m[k].width; h = m[k].height; hz = 0; break; }
    }
    if (!w) w = d->mode.width;
    if (!h) h = d->mode.height;
    for (int k = 0; k < n; k++) if (m[k].width == w && m[k].height == h && (!hz || hz == 1 || m[k].refresh == hz)) found = 1;
    if (!found) return -2;
    if (flags & DSPF_TEST) return 0;
    if (d != display_primary()) return -1;          /* one screen for the desktop so far */
    int r = wm_set_display_mode((int)w, (int)h, (int)(hz == 1 ? 0 : hz));
    if (r == 0) {
        g_user_mode_set = 1;
        if (flags & DSPF_SAVE) { saved_mode.width = (u16)w; saved_mode.height = (u16)h; saved_mode.refresh = (u16)hz; save_pending = 1; }
    }
    return r;
}

static void fill_mode(dsp_mode *o, const display_mode_t *m)
{
    o->width = m->width; o->height = m->height; o->refresh = m->refresh ? m->refresh : 60; o->bpp = 32; o->flags = m->flags;
}

static u64 k_Display(int op, int i, u64 arg, void *out)
{
    u64 r = 0;
    if (op == DSP_SET) {
        W32_LOCK();
        r = (u64)(s64)change(i, (u32)(arg & 0xFFFF), (u32)(arg >> 16 & 0xFFFF), (u32)(arg >> 32 & 0xFFFF), (u32)(arg >> 48));
        int save = save_pending;
        save_pending = 0;
        W32_UNLOCK();
        if (save) save_mode_now();                    /* the registry takes a sleeping lock: not under w32_lock */
        return r;
    }
    if (op == DSP_DEVICE) {
        display_t *d = dev(i);
        if (!d) return 0;
        dsp_device o;
        memset(&o, 0, sizeof o);
        char t[64];
        fmt_snprintf(t, sizeof t, "\\\\.\\DISPLAY%d", i + 1);
        a2w(t, o.name, 32);
        a2w(d->desc ? d->desc : d->name, o.desc, 128);
        a2w(d->name, o.id, 64);
        o.flags = (d->mode.width ? 1 : 0) | (d == display_primary() ? 4 : 0);   /* ATTACHED_TO_DESKTOP, PRIMARY_DEVICE */
        if (copy_to_user(out, &o, sizeof o)) return 0;
        return 1;
    }
    display_t *d = dev(i);
    if (!d) return 0;
    dsp_mode o;
    memset(&o, 0, sizeof o);
    if (op == DSP_MODE) {
        display_mode_t m[GPU_MODES_MAX];
        W32_LOCK();
        int n = list_modes(d, m);
        W32_UNLOCK();
        if ((int)arg < 0 || (int)arg >= n) return 0;
        fill_mode(&o, &m[arg]);
    } else if (op == DSP_CURRENT || op == DSP_REGISTRY) {
        display_mode_t cur = d->mode;
        if (op == DSP_REGISTRY && saved_mode.width) cur = saved_mode;
        fill_mode(&o, &cur);
    } else return 0;
    if (copy_to_user(out, &o, sizeof o)) return 0;
    return 1;
}

/* ---- shell: "mode", "gfxbench" ---------------------------------------------- */
#ifdef KAPI_SHELL_COMMANDS
static int num(const char **p)
{
    int v = 0;
    while (**p >= '0' && **p <= '9') v = v * 10 + (*(*p)++ - '0');
    return v;
}

static void mode_cmd(const char *args)
{
    while (*args == ' ') args++;
    display_t *d = display_primary();
    if (!d) { kprintf("mode: no display\n"); return; }
    if (!*args) {
        display_mode_t m[GPU_MODES_MAX];
        W32_LOCK();
        int n = list_modes(d, m);
        W32_UNLOCK();
        kprintf("%s (%s): %ux%u@%u now%s\n", d->name, d->desc ? d->desc : "", d->mode.width, d->mode.height, d->mode.refresh,
                g_gui_active ? "" : " (console; the desktop uses its own mode)");
        for (int i = 0; i < n; i++)
            kprintf("  %ux%u@%u%s%s%s\n", m[i].width, m[i].height, m[i].refresh, (m[i].flags & DMODE_CURRENT) ? " current" : "",
                    (m[i].flags & DMODE_PREFERRED) ? " preferred" : "", (m[i].flags & DMODE_EDID) ? " (EDID)" : "");
        kprintf("usage: mode WIDTHxHEIGHT[@HZ] | mode cursor hw|sw\n");
        return;
    }
    if (!strncmp(args, "cursor", 6)) {
        const char *p = args + 6;
        while (*p == ' ') p++;
        W32_LOCK();
        g_cursor_mode = !strncmp(p, "sw", 2) || !strncmp(p, "soft", 4);
        W32_UNLOCK();
        wm_kick();
        kprintf("mode: %s cursor%s\n", g_cursor_mode ? "software" : "hardware (when the display has one)",
                g_gui_active ? " from the next desktop start" : "");
        return;
    }
    const char *p = args;
    int w = num(&p), h = 0, hz = 0;
    if (*p == 'x' || *p == 'X') { p++; h = num(&p); }
    if (*p == '@') { p++; hz = num(&p); }
    if (!w || !h) { kprintf("mode: say WIDTHxHEIGHT, e.g. mode 1280x800\n"); return; }
    W32_LOCK();
    int active = g_gui_active;
    int r = change(primary_index(), (u32)w, (u32)h, (u32)hz, 0);
    W32_UNLOCK();
    if (r == 0) kprintf("mode: %dx%d%s\n", w, h, active ? "" : " (the desktop will start in this mode)");
    else kprintf("mode: %dx%d %s\n", w, h, r == -2 ? "is not a mode of this display (\"mode\" lists them)" : "failed");
}

static void bench_cmd(const char *args)
{
    const char *p = args;
    while (*p == ' ') p++;
    int n = num(&p);
    W32_LOCK();
    wm_bench(n ? n : 30);
    W32_UNLOCK();
}
#endif

static int display_settings_init(void)
{
    ksyscall_register(NR_Display, (ksyscall_fn)(void *)k_Display);
#ifdef KAPI_SHELL_COMMANDS
    kapi_shell_command("mode", "screen resolution: mode, mode 1920x1080, mode cursor hw|sw", mode_cmd);
    kapi_shell_command("gfxbench", "desktop drawing speed: gfxbench [frames]", bench_cmd);
#endif
    return 0;
}
static driver_t display_settings_driver = { "win32k-display", display_settings_init, NULL };
KAPI_DRIVER(display_settings_driver);
