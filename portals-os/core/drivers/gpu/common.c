/*
 * common.c - what the display drivers share: EDID parsing, the mode list,
 * and the shell command "displays" (adapters, outputs, modes, statistics).
 */
#include "gpu.h"

static void add_mode(display_mode_t *out, int *n, int max, u32 w, u32 h, u32 hz, u16 flags)
{
    if (!w || !h || w > 16384 || h > 16384) return;
    for (int i = 0; i < *n; i++)
        if (out[i].width == w && out[i].height == h) {
            out[i].flags |= flags;
            if ((flags & DMODE_PREFERRED) || (out[i].refresh != 60 && hz == 60)) out[i].refresh = (u16)hz;
            return;
        }
    if (*n >= max) return;
    out[*n].width = (u16)w; out[*n].height = (u16)h; out[*n].refresh = (u16)hz; out[*n].flags = flags;
    (*n)++;
}

int gpu_edid_modes(const u8 *e, int len, display_mode_t *out, int max)
{
    static const u8 hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    if (len < 128 || memcmp(e, hdr, 8) != 0) return 0;
    u8 sum = 0;
    for (int i = 0; i < 128; i++) sum += e[i];
    if (sum) return 0;
    int n = 0;
    /* detailed timings: the first is the preferred mode (EDID 1.3+) */
    for (int k = 0; k < 4; k++) {
        const u8 *t = e + 0x36 + 18 * k;
        u32 clk = t[0] | t[1] << 8;                   /* 10 kHz units */
        if (!clk) {
            if (t[3] == 0xFA)                         /* more standard timings */
                for (int j = 0; j < 6; j++) {
                    const u8 *s = t + 5 + 2 * j;
                    if (s[0] <= 1) continue;
                    u32 w = (s[0] + 31) * 8, h, a = s[1] >> 6;
                    h = a == 0 ? w * 10 / 16 : a == 1 ? w * 3 / 4 : a == 2 ? w * 4 / 5 : w * 9 / 16;
                    add_mode(out, &n, max, w, h, (s[1] & 63) + 60, DMODE_EDID);
                }
            continue;
        }
        u32 ha = t[2] | (t[4] & 0xF0) << 4, hb = t[3] | (t[4] & 0x0F) << 8;
        u32 va = t[5] | (t[7] & 0xF0) << 4, vb = t[6] | (t[7] & 0x0F) << 8;
        if (!ha || !va) continue;
        u32 hz = (u32)((u64)clk * 10000 / ((u64)(ha + hb) * (va + vb)));
        if (hz < 20 || hz > 400) hz = 60;
        add_mode(out, &n, max, ha, va, hz, DMODE_EDID | (k == 0 ? DMODE_PREFERRED : 0));
    }
    /* established timings */
    static const struct { u8 byte, bit; u16 w, h, hz; } est[] = {
        { 0x23, 5, 640, 480, 60 }, { 0x23, 2, 640, 480, 75 }, { 0x23, 0, 800, 600, 60 }, { 0x24, 6, 800, 600, 75 },
        { 0x24, 3, 1024, 768, 60 }, { 0x24, 1, 1024, 768, 75 }, { 0x24, 0, 1280, 1024, 75 }, { 0x25, 7, 1152, 870, 75 },
    };
    for (unsigned i = 0; i < sizeof est / sizeof est[0]; i++)
        if (e[est[i].byte] & (1 << est[i].bit)) add_mode(out, &n, max, est[i].w, est[i].h, est[i].hz, DMODE_EDID);
    /* standard timings */
    for (int j = 0; j < 8; j++) {
        const u8 *s = e + 0x26 + 2 * j;
        if (s[0] <= 1) continue;
        u32 w = (s[0] + 31) * 8, h, a = s[1] >> 6;
        h = a == 0 ? (e[0x12] == 1 && e[0x13] < 3 ? w : w * 10 / 16) : a == 1 ? w * 3 / 4 : a == 2 ? w * 4 / 5 : w * 9 / 16;
        add_mode(out, &n, max, w, h, (s[1] & 63) + 60, DMODE_EDID);
    }
    return n;
}

void gpu_edid_name(const u8 *e, int len, char *name, int n)
{
    name[0] = 0;
    if (len < 128 || n < 2) return;
    for (int k = 0; k < 4; k++) {
        const u8 *t = e + 0x36 + 18 * k;
        if (t[0] || t[1] || t[3] != 0xFC) continue;
        int j = 0;
        for (; j < 13 && j < n - 1 && t[5 + j] != '\n' && t[5 + j] >= 32 && t[5 + j] < 127; j++) name[j] = (char)t[5 + j];
        while (j > 0 && name[j - 1] == ' ') j--;
        name[j] = 0;
        return;
    }
}

int gpu_build_modes(const display_mode_t *edid, int nedid, u32 max_w, u32 max_h, u64 vram,
                    u32 preferred, const display_mode_t *cur, display_mode_t *out, int max)
{
    static const u16 std[][2] = {
        { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1152, 864 }, { 1280, 720 }, { 1280, 800 }, { 1280, 1024 },
        { 1366, 768 }, { 1440, 900 }, { 1600, 900 }, { 1600, 1200 }, { 1680, 1050 }, { 1920, 1080 }, { 1920, 1200 },
        { 2560, 1440 }, { 2560, 1600 },
    };
    display_mode_t all[GPU_MAX_MODES * 2];
    int n = 0;
    int has_pref = 0;
    for (int i = 0; i < nedid; i++) {
        add_mode(all, &n, GPU_MAX_MODES * 2, edid[i].width, edid[i].height, edid[i].refresh, edid[i].flags);
        if (edid[i].flags & DMODE_PREFERRED) has_pref = 1;
    }
    if (!has_pref && preferred) add_mode(all, &n, GPU_MAX_MODES * 2, preferred >> 16, preferred & 0xFFFF, 60, DMODE_PREFERRED);
    for (unsigned i = 0; i < sizeof std / sizeof std[0]; i++) add_mode(all, &n, GPU_MAX_MODES * 2, std[i][0], std[i][1], 60, 0);
    if (cur && cur->width) add_mode(all, &n, GPU_MAX_MODES * 2, cur->width, cur->height, cur->refresh ? cur->refresh : 60, DMODE_CURRENT);
    int m = 0;
    for (int i = 0; i < n && m < max; i++) {
        display_mode_t x = all[i];
        int is_cur = cur && cur->width == x.width && cur->height == x.height;
        if (!is_cur && (x.width < 640 || x.height < 480 || x.width > max_w || x.height > max_h)) continue;
        if (!is_cur && vram && (u64)x.width * x.height * 4 > vram) continue;
        if (is_cur) x.flags |= DMODE_CURRENT;
        out[m++] = x;
    }
    for (int i = 1; i < m; i++)                       /* sort by width, then height */
        for (int j = i; j > 0 && (out[j].width < out[j - 1].width ||
                                  (out[j].width == out[j - 1].width && out[j].height < out[j - 1].height)); j--) {
            display_mode_t t = out[j]; out[j] = out[j - 1]; out[j - 1] = t;
        }
    return m;
}

int gpu_mode_listed(const display_mode_t *m, int n, u32 w, u32 h, u32 refresh)
{
    for (int i = 0; i < n; i++)
        if (m[i].width == w && m[i].height == h && (!refresh || refresh == 1 || m[i].refresh == refresh)) return 1;
    return 0;
}

void gpu_log_modes(display_t *d)
{
    display_mode_t m[GPU_MAX_MODES];
    int n = d->get_modes ? d->get_modes(d, m, GPU_MAX_MODES) : 0;
    char buf[640];
    int k = fmt_snprintf(buf, sizeof buf, "[gpu] %s modes:", d->name);
    const char *pref = "";
    char pb[24] = "";
    for (int i = 0; i < n && k < (int)sizeof buf - 24; i++) {
        k += fmt_snprintf(buf + k, sizeof buf - k, " %ux%u", m[i].width, m[i].height);
        if ((m[i].flags & DMODE_PREFERRED) && !pb[0]) { fmt_snprintf(pb, sizeof pb, "%ux%u@%u", m[i].width, m[i].height, m[i].refresh); pref = pb; }
    }
    kprintf("%s; preferred %s\n", buf, pref[0] ? pref : "none");
}

/* ---- the shell command "displays" ------------------------------------------- */
#ifdef KAPI_SHELL_COMMANDS
static void displays_cmd(const char *args)
{
    (void)args;
    int n = display_count();
    if (!n) { kprintf("no display\n"); return; }
    for (int i = 0; i < n; i++) {
        display_t *d = display_get(i);
        if (!d) continue;
        kprintf("%s%s: %s\n", d->name, d == display_primary() ? " (primary)" : "", d->desc ? d->desc : "");
        kprintf("  mode %ux%u@%u, framebuffer %ux%u stride %u at %llx, %s; output %s\n", d->mode.width, d->mode.height,
                d->mode.refresh, d->fb.width, d->fb.height, d->fb.stride, d->fb.phys,
                (d->fb.rshift == 16 && d->fb.bshift == 0) ? "XRGB8888" : "other format", d->connected ? "connected" : "not connected");
        kprintf("  features:%s%s%s%s%s%s%s; largest %ux%u, VRAM %llu KB\n", (d->caps & DCAP_MODESET) ? " modeset" : " fixed-mode",
                (d->caps & DCAP_PRESENT) ? " damage-flush" : " direct-scanout", (d->caps & DCAP_CURSOR) ? " hw-cursor" : "",
                (d->caps & DCAP_VSYNC) ? " vsync" : "", (d->caps & DCAP_HOTPLUG) ? " hotplug" : "", (d->caps & DCAP_EDID) ? " EDID" : "",
                (d->caps & DCAP_FB_RAM) ? " fb-in-RAM" : "", d->max_width, d->max_height, d->vram_size >> 10);
        if (d->read_edid) {
            u8 e[256];
            int el = d->read_edid(d, e, sizeof e);
            char nm[16];
            gpu_edid_name(e, el, nm, sizeof nm);
            if (el >= 128) kprintf("  EDID: %d bytes, monitor \"%s\", version %u.%u\n", el, nm, e[0x12], e[0x13]);
        }
        kprintf("  %llu frames presented, %llu Kpixels sent\n", d->frames, d->present_pixels / 1000);
        gpu_log_modes(d);
    }
}

static int gpu_common_init(void)
{
    kapi_shell_command("displays", "list display adapters, outputs and modes", displays_cmd);
    return 0;
}
static driver_t gpu_common_driver = { "gpu", gpu_common_init, NULL };
KAPI_DRIVER(gpu_common_driver);
#endif
