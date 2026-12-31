/*
 * settings.exe - Portals Settings on Portals Core.
 *
 * Two panes like Windows 11's Settings. Pages:
 *   System            Display (resolutions from EnumDisplaySettings, changed with
 *                     ChangeDisplaySettings and kept in the registry after "Keep
 *                     changes"), Sound (the audio endpoint's master volume and
 *                     mute: IAudioEndpointVolume in apps/common/sound.c; the devices, and which
 *                     one is the default), Power
 *                     (battery, what closing the lid does, sleep / restart / shut down), Controllers
 *                     (game controllers with their buttons and axes live, a vibration test)
 *   Network & internet  adapters and their addresses (iphlpapi), DHCP renew; the
 *                     firewall: on/off, inbound rules (firewallapi.dll)
 *   Personalisation   wallpaper (the Portals picture, one colour, or a BMP/JPEG
 *                     file), accent colour, dark or light brown
 *   Apps              the installed programs (Uninstall keys of HKLM and HKCU) with Remove,
 *                     the program that opens each file type (HKCR; changes go to
 *                     HKCU\Software\Classes)
 *   Accounts          users, add a user, passwords (NetUser*)
 *   Time & language   clock, time zone, 12/24-hour clock, date format
 *   About             Portals Core version, processor, memory, display
 *
 * What it changes lives in the registry (HKCU\Software\Portals\..., the time
 * zone and display mode in HKLM through their Win32 calls); every top-level
 * window is told with WM_SETTINGCHANGE and the shell redraws at once.
 */
#include "ui.h"
#include <commdlg.h>
#include <lm.h>
#include <iphlpapi.h>
#include <powrprof.h>
#include <intrin.h>
#include <shellapi.h>
#include <shlobj.h>
#include "../../win32/xinput/gamepad_abi.h"
#include "../../win32/winmm/wave_abi.h"

enum { P_SYSTEM, P_NETWORK, P_PERSONAL, P_APPS, P_ACCOUNTS, P_TIME, P_ABOUT, P_COUNT };
static const WCHAR *page_name[P_COUNT] = { L"System", L"Network & internet", L"Personalisation", L"Apps", L"Accounts", L"Time & language", L"About" };
static const char *page_id[P_COUNT] = { "system", "network", "personalisation", "apps", "accounts", "time", "about" };
static const WCHAR *page_sub[P_COUNT] = { L"Display, sound, power", L"Adapters, firewall", L"Background, colours", L"Default programs", L"Users, passwords",
                                          L"Time zone, clock, region", L"This computer" };
static const int page_icon[P_COUNT] = { IC_DISPLAY, IC_NETWORK, IC_PALETTE, IC_APPGRID, IC_ACCOUNTS, IC_CLOCK, IC_INFO };
/* System has four parts, shown one at a time */
enum { T_DISPLAY, T_SOUND, T_POWER, T_PADS, T_COUNT };
static const WCHAR *tab_name[T_COUNT] = { L"Display", L"Sound", L"Power", L"Controllers" };
static const char *tab_id[T_COUNT] = { "display", "sound", "power", "controllers" };
static const int tab_icon[T_COUNT] = { IC_DISPLAY, IC_SOUND, IC_POWER, IC_PLUG };
static int sys_tab;

enum { H_NAV = 1, H_MODE, H_KEEP, H_REVERT, H_VOL, H_MUTE, H_BEEP, H_RENEW, H_WALLMODE, H_WALLCOL, H_BROWSE, H_ACCENT, H_DARK, H_TZ, H_LID,
       H_SLEEP, H_RESTART, H_SHUTDOWN, H_PW, H_PWSAVE, H_PWCANCEL, H_ADDUSER, H_TIMEADJ, H_TAB, H_FWON, H_FWDEL, H_FWNEW, H_FWADD, H_FWCANCEL, H_FWACT,
       H_FWPROTO, H_CLOCK24, H_DATEFMT, H_APPSET, H_APPRESET, H_RUMBLE, H_SNDOUT, H_SNDIN,
       H_SYNC, H_SYNCNOW, H_RTC, H_LIST, H_REGION, H_KBUSE, H_KBDEL, H_KBADD, H_UNINST };
typedef struct { RECT r; int id, arg; char name[48]; } Hit;
static Hit hits[260];
static int nhits, hot = -1, page = P_SYSTEM, scroll, content_h, drag_id;
static HINSTANCE hInst;
static HWND hMain, hPw1, hPw2, hUserName, hFwName, hFwPort;
static Canvas cv;
static int CW, CH;
#define NAV_W 250
static char *u8(const WCHAR *w) { static char b[2][300]; static int k; k ^= 1; WideCharToMultiByte(CP_UTF8, 0, w, -1, b[k], 300, NULL, NULL); b[k][299] = 0; return b[k]; }

/* ---- small drawing helpers ------------------------------------------------------ */
static void hit(int x, int y, int w, int h, int id, int arg, const char *name)
{
    if (nhits >= 260) return;
    SetRect(&hits[nhits].r, x, y, x + w, y + h);
    hits[nhits].id = id; hits[nhits].arg = arg;
    lstrcpynA(hits[nhits].name, name, 48);
    nhits++;
}
static int is_hot(void) { return hot == nhits - 1; }
static void card(int x, int y, int w, int h)
{
    cv_round(&cv, (float)x, (float)y, (float)w, (float)h, 8, T.panel, 255);
    cv_round_line(&cv, (float)x, (float)y, (float)w, (float)h, 8, 1, T.border, 255);
}
static void button(int x, int y, int w, const WCHAR *label, int id, int arg, const char *name, int primary)
{
    hit(x, y, w, 32, id, arg, name);
    u32 bg = primary ? (is_hot() ? T.accent_hi : T.accent) : (is_hot() ? T.press : T.hover);
    cv_round(&cv, (float)x, (float)y, (float)w, 32, 5, bg, 255);
    if (!primary) cv_round_line(&cv, (float)x, (float)y, (float)w, 32, 5, 1, T.border, 255);
    cv_text_in(&cv, ui_font(13, primary), x, y + 7, w, 20, label, primary ? T.accent_text : T.text, DT_CENTER | DT_SINGLELINE);
}
static void radio(int x, int y, int on)
{
    cv_circle(&cv, x + 9.0f, y + 9.0f, 9, on ? T.accent : T.dim, 255);
    cv_circle(&cv, x + 9.0f, y + 9.0f, on ? 4.0f : 7.5f, on ? T.accent_text : T.panel, 255);
}
static void toggle(int x, int y, int on, int id, const char *name)
{
    hit(x, y, 44, 22, id, 0, name);
    cv_round(&cv, (float)x, (float)y, 44, 22, 11, on ? T.accent : T.border, 255);
    cv_circle(&cv, on ? x + 33.0f : x + 11.0f, y + 11.0f, 7, on ? T.accent_text : T.text, 255);
}
static void heading(int x, int *y, const WCHAR *t) { cv_text(&cv, ui_font(14, 1), x, *y, t, T.text); *y += 30; }
static void kv(int x, int y, int w, const WCHAR *k, const WCHAR *v)
{
    cv_text(&cv, ui_font(13, 0), x, y, k, T.dim);
    cv_text_in(&cv, ui_font(13, 0), x + 190, y, w - 190, 20, v, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
}
static void notify_all(void) { ui_broadcast_setting(L"Portals"); }
/* something only an administrator may change was refused: offer Settings again, elevated (the consent prompt asks) */
static int elevate_offer(const WCHAR *what, const char *page_arg)
{
    WCHAR m[300], me[MAX_PATH], arg[40];
    if (IsUserAnAdmin()) return 0;
    wsprintfW(m, L"%s needs an administrator.\n\nOpen Settings again as administrator?", what);
    if (MessageBoxW(hMain, m, L"Settings", MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
    GetModuleFileNameW(NULL, me, MAX_PATH);
    MultiByteToWideChar(CP_UTF8, 0, page_arg, -1, arg, 40);
    ui_log("[settings] restarting elevated (%s)\n", page_arg);
    if ((INT_PTR)ShellExecuteW(hMain, L"runas", me, arg, NULL, SW_SHOWNORMAL) <= 32) return 0;
    DestroyWindow(hMain);
    return 1;
}

/* ==== Display ====================================================================== */
typedef struct { int w, h; } Mode;
static Mode modes[48];
static int nmodes, cur_w, cur_h, pending, pend_w, pend_h, old_w, old_h, pend_left;
static void display_scan(void)
{
    DEVMODEW dm;
    nmodes = 0;
    ZeroMemory(&dm, sizeof dm);
    dm.dmSize = sizeof dm;
    for (DWORD i = 0; EnumDisplaySettingsW(NULL, i, &dm); i++) {
        int dup = 0;
        for (int k = 0; k < nmodes; k++) if (modes[k].w == (int)dm.dmPelsWidth && modes[k].h == (int)dm.dmPelsHeight) dup = 1;
        if (!dup && nmodes < 48 && dm.dmPelsWidth >= 800 && dm.dmPelsHeight >= 600) { modes[nmodes].w = (int)dm.dmPelsWidth; modes[nmodes].h = (int)dm.dmPelsHeight; nmodes++; }
    }
    for (int i = 1; i < nmodes; i++)
        for (int j = i; j > 0 && (modes[j].w > modes[j - 1].w || (modes[j].w == modes[j - 1].w && modes[j].h > modes[j - 1].h)); j--) { Mode t = modes[j]; modes[j] = modes[j - 1]; modes[j - 1] = t; }
    cur_w = GetSystemMetrics(SM_CXSCREEN); cur_h = GetSystemMetrics(SM_CYSCREEN);
}
static int set_mode(int w, int h, int save)
{
    DEVMODEW dm;
    ZeroMemory(&dm, sizeof dm);
    dm.dmSize = sizeof dm; dm.dmPelsWidth = (DWORD)w; dm.dmPelsHeight = (DWORD)h; dm.dmBitsPerPel = 32;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
    LONG r = ChangeDisplaySettingsW(&dm, save ? CDS_UPDATEREGISTRY : 0);
    ui_log("[settings] display mode %dx%d%s: %s\n", w, h, save ? " (saved)" : "", r == DISP_CHANGE_SUCCESSFUL ? "ok" : "refused");
    return r == DISP_CHANGE_SUCCESSFUL;
}
static void draw_display(int x, int *py, int w)
{
    int y = *py;
    if (pending) {
        card(x, y, w, 64);
        cv_round(&cv, (float)x, (float)y, 4, 64, 2, T.accent, 255);
        WCHAR t[120];
        wsprintfW(t, L"Keep these display settings?  Reverting in %d seconds.", pend_left);
        cv_text(&cv, ui_font(13, 1), x + 20, y + 22, t, T.text);
        button(x + w - 232, y + 16, 110, L"Keep changes", H_KEEP, 0, "keep", 1);
        button(x + w - 114, y + 16, 96, L"Revert", H_REVERT, 0, "revert", 0);
        y += 80;
    }
    heading(x, &y, L"Display resolution");
    int rows = nmodes, ch = rows * 40 + 12;
    card(x, y, w, ch);
    for (int i = 0; i < nmodes; i++) {
        int ry = y + 6 + i * 40;
        char nm[48];
        wsprintfA(nm, "mode %dx%d", modes[i].w, modes[i].h);
        hit(x + 6, ry, w - 12, 38, H_MODE, i, nm);
        int on = modes[i].w == cur_w && modes[i].h == cur_h;
        if (is_hot() || on) cv_round(&cv, (float)(x + 6), (float)ry, (float)(w - 12), 38, 5, on ? T.sel : T.hover, 255);
        radio(x + 20, ry + 10, on);
        WCHAR t[64];
        wsprintfW(t, L"%d \x00D7 %d", modes[i].w, modes[i].h);
        cv_text(&cv, ui_font(13, 0), x + 52, ry + 10, t, T.text);
        const WCHAR *note = modes[i].w * 10 == modes[i].h * 16 ? L"16:10" : modes[i].w * 9 == modes[i].h * 16 ? L"16:9" : modes[i].w * 3 == modes[i].h * 4 ? L"4:3" : modes[i].w * 4 == modes[i].h * 5 ? L"5:4" : L"";
        cv_text_in(&cv, ui_font(12, 0), x + w - 140, ry + 11, 120, 18, on ? L"Current" : note, on ? T.accent : T.dim, DT_RIGHT | DT_SINGLELINE);
    }
    y += ch + 24;
    heading(x, &y, L"Display adapter");
    card(x, y, w, 96);
    DISPLAY_DEVICEW dd;
    ZeroMemory(&dd, sizeof dd);
    dd.cb = sizeof dd;
    WCHAR t[160];
    if (EnumDisplayDevicesW(NULL, 0, &dd, 0)) kv(x + 20, y + 16, w - 40, L"Adapter", dd.DeviceString); else kv(x + 20, y + 16, w - 40, L"Adapter", L"Display");
    wsprintfW(t, L"%d \x00D7 %d, 32-bit colour", cur_w, cur_h);
    kv(x + 20, y + 40, w - 40, L"Desktop mode", t);
    kv(x + 20, y + 64, w - 40, L"Scale", L"100%");
    y += 96 + 24;
    *py = y;
}

/* ==== Sound ======================================================================== */
static int vol_x0, vol_x1;
static snd_dev snds[12];
static int nsnd;
static unsigned int snd_sum;                                  /* of what is shown: a change draws the page again */
typedef int (WINAPI *snd_fn)(int, snd_dev *);
typedef int (WINAPI *sndset_fn)(int, unsigned int);
static FARPROC snd_proc(const char *n) { HMODULE m = LoadLibraryW(L"mmdevapi.dll"); return m ? GetProcAddress(m, n) : NULL; }
static void snd_title(const snd_dev *d, int in, WCHAR *o, int cch)
{
    static const WCHAR *out_n[6] = { L"Speakers", L"Speakers", L"Line out", L"Headphones", L"Speakers", L"Headset" }, *in_n[6] = { L"Microphone", L"Microphone", L"Line in", L"Microphone", L"Microphone", L"Headset microphone" };
    WCHAR n[48], t[120];
    int f = d->form[in] >= 0 && d->form[in] < 6 ? d->form[in] : 0;
    MultiByteToWideChar(CP_UTF8, 0, d->desc, -1, n, 48);
    n[47] = 0;
    wsprintfW(t, L"%s (%s)", in ? in_n[f] : out_n[f], n);
    lstrcpynW(o, t, cch);
}
static int snd_scan(void)                                     /* 1: something changed */
{
    static snd_fn f;
    if (!f) f = (snd_fn)(void *)snd_proc("PortalsSoundDevice");
    unsigned int sum = 0;
    nsnd = 0;
    while (f && nsnd < 12 && f(nsnd, &snds[nsnd])) { sum = sum * 31 + snds[nsnd].id * 4 + snds[nsnd].deflt + 1; nsnd++; }
    int ch = sum != snd_sum;
    snd_sum = sum;
    return ch;
}
static void snd_log(void)
{
    WCHAR t[80];
    for (int i = 0; i < nsnd; i++)
        for (int in = 0; in < 2; in++)
            if ((snds[i].dirs >> in) & 1) { snd_title(&snds[i], in, t, 80); ui_log("[settings] sound device %s %d %s%s\n", in ? "in" : "out", i, u8(t), (snds[i].deflt >> in) & 1 ? " default" : ""); }
}
/* the devices of one direction with a dot at the default one */
static void snd_list(int x, int *py, int w, int in)
{
    int y = *py, n = 0;
    WCHAR t[80];
    for (int i = 0; i < nsnd; i++) n += (snds[i].dirs >> in) & 1;
    card(x, y, w, (n ? n : 1) * 40 + 12);
    if (!n) cv_text(&cv, ui_font(13, 0), x + 20, y + 16, in ? L"No microphone was found." : L"No audio device was found.", T.dim);
    for (int i = 0, k = 0; i < nsnd; i++) {
        if (!((snds[i].dirs >> in) & 1)) continue;
        int ry = y + 6 + k++ * 40, on = (snds[i].deflt >> in) & 1;
        char nm[32];
        wsprintfA(nm, "%s %d", in ? "input" : "output", i);
        hit(x + 6, ry, w - 12, 38, in ? H_SNDIN : H_SNDOUT, (int)snds[i].id, nm);
        if (is_hot() || on) cv_round(&cv, (float)(x + 6), (float)ry, (float)(w - 12), 38, 5, on ? T.sel : T.hover, 255);
        radio(x + 20, ry + 10, on);
        snd_title(&snds[i], in, t, 80);
        cv_text_in(&cv, ui_font(13, 0), x + 52, ry + 10, w - 200, 20, t, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
        cv_text_in(&cv, ui_font(12, 0), x + w - 140, ry + 11, 120, 18, on ? L"Default" : snds[i].key[0] ? L"USB" : L"Built in", on ? T.accent : T.dim, DT_RIGHT | DT_SINGLELINE);
    }
    *py = y + (n ? n : 1) * 40 + 12 + 24;
}
static void draw_sound(int x, int *py, int w)
{
    int y = *py, v, m;
    ui_sound_get(&v, &m);
    heading(x, &y, L"Output");
    card(x, y, w, 132);
    snd_scan();
    WCHAR dev[80] = L"Speakers";
    for (int i = 0; i < nsnd; i++) if (snds[i].deflt & 1) snd_title(&snds[i], 0, dev, 80);
    ui_icon(&cv, IC_SOUND, (float)(x + 20), (float)(y + 18), 22, T.text, NULL);
    cv_text(&cv, ui_font(13, 1), x + 54, y + 14, dev, T.text);
    cv_text(&cv, ui_font(12, 0), x + 54, y + 33, ui_sound_device() ? L"Default output device (audio endpoint)" : L"No audio device found: the setting is kept for later", T.dim);
    cv_fill(&cv, x + 1, y + 64, w - 2, 1, T.border);
    cv_text(&cv, ui_font(13, 0), x + 20, y + 88, L"Volume", T.text);
    vol_x0 = x + 120; vol_x1 = x + w - 190;
    hit(vol_x0 - 10, y + 78, vol_x1 - vol_x0 + 20, 36, H_VOL, 0, "volume");
    cv_round(&cv, (float)vol_x0, (float)(y + 94), (float)(vol_x1 - vol_x0), 4, 2, T.border, 255);
    cv_round(&cv, (float)vol_x0, (float)(y + 94), (float)((vol_x1 - vol_x0) * v / 100), 4, 2, m ? T.dim : T.accent, 255);
    cv_circle(&cv, (float)(vol_x0 + (vol_x1 - vol_x0) * v / 100), (float)(y + 96), 9, m ? T.dim : T.accent, 255);
    cv_circle(&cv, (float)(vol_x0 + (vol_x1 - vol_x0) * v / 100), (float)(y + 96), 4, T.panel, 255);
    WCHAR t[16];
    wsprintfW(t, L"%d", v);
    cv_text_in(&cv, ui_font(13, 0), vol_x1 + 12, y + 88, 30, 20, t, T.text, DT_RIGHT | DT_SINGLELINE);
    cv_text(&cv, ui_font(13, 0), x + w - 124, y + 88, L"Mute", T.dim);
    toggle(x + w - 64, y + 86, m, H_MUTE, "mute");
    y += 132 + 16;
    card(x, y, w, 64);
    cv_text(&cv, ui_font(13, 0), x + 20, y + 22, L"Play a test sound", T.text);
    button(x + w - 116, y + 16, 96, L"Test", H_BEEP, 0, "test", 0);
    y += 64 + 24;
    heading(x, &y, L"Where sound is played");
    snd_list(x, &y, w, 0);
    heading(x, &y, L"Where sound is recorded");
    snd_list(x, &y, w, 1);
    *py = y;
}

/* ==== Network ====================================================================== */
static void draw_network(int x, int *py, int w)
{
    int y = *py;
    heading(x, &y, L"Network adapters");
    static IP_ADAPTER_INFO info[8];
    ULONG size = sizeof info;
    typedef DWORD (WINAPI *gai_fn)(IP_ADAPTER_INFO *, ULONG *);
    typedef DWORD (WINAPI *gnp_fn)(FIXED_INFO *, ULONG *);
    HMODULE ip = LoadLibraryW(L"iphlpapi.dll");
    gai_fn gai = ip ? (gai_fn)(void *)GetProcAddress(ip, "GetAdaptersInfo") : NULL;
    gnp_fn gnp = ip ? (gnp_fn)(void *)GetProcAddress(ip, "GetNetworkParams") : NULL;
    static FIXED_INFO fi;
    ULONG fsz = sizeof fi;
    WCHAR dns[40] = L"", t[200];
    if (gnp && gnp(&fi, &fsz) == 0) MultiByteToWideChar(CP_UTF8, 0, fi.DnsServerList.IpAddress.String, -1, dns, 40);
    int n = 0;
    if (gai && gai(info, &size) == 0) {
        for (IP_ADAPTER_INFO *a = info; a; a = a->Next, n++) {
            card(x, y, w, 214);
            int up = lstrcmpA(a->IpAddressList.IpAddress.String, "0.0.0.0") != 0;
            ui_icon(&cv, up ? IC_NETWORK : IC_NONET, (float)(x + 20), (float)(y + 18), 22, T.text, NULL);
            MultiByteToWideChar(CP_UTF8, 0, a->Description, -1, t, 200);
            cv_text(&cv, ui_font(13, 1), x + 54, y + 14, t, T.text);
            cv_text(&cv, ui_font(12, 0), x + 54, y + 33, up ? L"Connected" : L"No address yet", up ? T.accent : T.dim);
            char nm[40];
            wsprintfA(nm, "renew %u", (unsigned)a->Index);
            if (a->DhcpEnabled) button(x + w - 176, y + 16, 156, L"Renew DHCP lease", H_RENEW, (int)a->Index, nm, 0);
            cv_fill(&cv, x + 1, y + 64, w - 2, 1, T.border);
            MultiByteToWideChar(CP_UTF8, 0, a->IpAddressList.IpAddress.String, -1, t, 40); kv(x + 20, y + 78, w - 40, L"IPv4 address", t);
            MultiByteToWideChar(CP_UTF8, 0, a->IpAddressList.IpMask.String, -1, t, 40); kv(x + 20, y + 100, w - 40, L"Subnet mask", t);
            MultiByteToWideChar(CP_UTF8, 0, a->GatewayList.IpAddress.String, -1, t, 40); kv(x + 20, y + 122, w - 40, L"Default gateway", t);
            kv(x + 20, y + 144, w - 40, L"DNS server", dns[0] ? dns : L"-");
            wsprintfW(t, L"%02X-%02X-%02X-%02X-%02X-%02X", a->Address[0], a->Address[1], a->Address[2], a->Address[3], a->Address[4], a->Address[5]);
            kv(x + 20, y + 166, w - 40, L"Physical address (MAC)", t);
            kv(x + 20, y + 188, w - 40, L"Address assignment", a->DhcpEnabled ? L"Automatic (DHCP)" : L"Manual");
            y += 214 + 16;
        }
    }
    if (!n) {
        card(x, y, w, 72);
        ui_icon(&cv, IC_NONET, (float)(x + 20), (float)(y + 24), 22, T.dim, NULL);
        cv_text(&cv, ui_font(13, 0), x + 54, y + 26, L"No network adapter was found.", T.dim);
        y += 72 + 16;
    }
    *py = y + 8;
}

/* ---- the firewall (firewallapi.dll: the kernel's packet filter, rules in the registry) ---- */
typedef struct { char name[32]; unsigned char action, proto; unsigned short port_lo, port_hi; char app[32]; } fw_rule;
typedef struct { unsigned int enabled, loaded, nrules, nlog; unsigned long long blocked; } fw_state_hdr;
typedef int (WINAPI *fw_state_t)(void *, int);
typedef int (WINAPI *fw_set_t)(const char *, const char *, const char *, const char *, const char *);
typedef int (WINAPI *fw_del_t)(const char *);
typedef int (WINAPI *fw_enable_t)(int);
static fw_state_t fw_state;
static fw_set_t fw_set;
static fw_del_t fw_del;
static fw_enable_t fw_enable;
static BYTE fw_buf[16384];
static fw_state_hdr fw_hdr;
static fw_rule *fw_rules;
static int fw_have, fw_adding, fw_act = 1, fw_proto = 6;      /* the rule being added: 1 allow / 2 block; 6 tcp / 17 udp / 0 any */
static WCHAR fw_msg[160];
static void fw_read(void)
{
    if (!fw_state) {
        HMODULE m = LoadLibraryW(L"firewallapi.dll");
        fw_state = m ? (fw_state_t)(void *)GetProcAddress(m, "PortalsFwState") : NULL;
        fw_set = m ? (fw_set_t)(void *)GetProcAddress(m, "PortalsFwSetRule") : NULL;
        fw_del = m ? (fw_del_t)(void *)GetProcAddress(m, "PortalsFwDeleteRule") : NULL;
        fw_enable = m ? (fw_enable_t)(void *)GetProcAddress(m, "PortalsFwEnable") : NULL;
    }
    fw_have = 0;
    if (!fw_state || !fw_set || !fw_del || !fw_enable) return;
    int n = fw_state(fw_buf, sizeof fw_buf);
    if (n < (int)sizeof fw_hdr) return;
    memcpy(&fw_hdr, fw_buf, sizeof fw_hdr);
    fw_rules = (fw_rule *)(fw_buf + sizeof fw_hdr);
    if (fw_hdr.nrules > 100) fw_hdr.nrules = 100;
    fw_have = 1;
}
static void fw_fields(int show, int x, int y)
{
    if (!hFwName) {
        hFwName = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_BORDER | ES_AUTOHSCROLL, 0, 0, 10, 10, hMain, (HMENU)211, hInst, NULL);
        hFwPort = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_BORDER | ES_AUTOHSCROLL, 0, 0, 10, 10, hMain, (HMENU)212, hInst, NULL);
        SendMessageW(hFwName, WM_SETFONT, (WPARAM)ui_font(13, 0), 0); SendMessageW(hFwPort, WM_SETFONT, (WPARAM)ui_font(13, 0), 0);
        SendMessageW(hFwName, EM_LIMITTEXT, 30, 0); SendMessageW(hFwPort, EM_LIMITTEXT, 11, 0);
    }
    if (show) { MoveWindow(hFwName, x, y, 200, 24, TRUE); MoveWindow(hFwPort, x, y + 34, 120, 24, TRUE); }
    ShowWindow(hFwName, show ? SW_SHOW : SW_HIDE); ShowWindow(hFwPort, show ? SW_SHOW : SW_HIDE);
}
static void pill(int x, int y, int w, const WCHAR *label, int on, int id, int arg, const char *name)
{
    hit(x, y, w, 28, id, arg, name);
    cv_round(&cv, (float)x, (float)y, (float)w, 28, 14, on ? T.accent : is_hot() ? T.press : T.hover, 255);
    if (!on) cv_round_line(&cv, (float)x, (float)y, (float)w, 28, 14, 1, T.border, 255);
    cv_text_in(&cv, ui_font(12, on), x, y, w, 28, label, on ? T.accent_text : T.text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
static void draw_firewall(int x, int *py, int w)
{
    int y = *py, form_y = -1;
    WCHAR t[200];
    fw_read();
    heading(x, &y, L"Firewall");
    if (!fw_have) {
        card(x, y, w, 64);
        ui_icon(&cv, IC_SHIELD, (float)(x + 20), (float)(y + 20), 22, T.dim, NULL);
        cv_text(&cv, ui_font(13, 0), x + 54, y + 22, L"The firewall is not available on this system.", T.dim);
        *py = y + 64 + 24;
        if (hFwName) fw_fields(0, 0, 0);
        return;
    }
    card(x, y, w, 70);
    ui_icon(&cv, IC_SHIELD, (float)(x + 20), (float)(y + 22), 24, fw_hdr.enabled ? T.accent : T.dim, NULL);
    cv_text(&cv, ui_font(13, 1), x + 58, y + 15, fw_hdr.enabled ? L"The firewall is on" : L"The firewall is off", T.text);
    wsprintfW(t, fw_hdr.enabled ? L"Incoming connections are blocked unless a rule allows them  \x00B7  %u blocked since start" : L"Every incoming connection is let in  \x00B7  %u blocked since start", (unsigned)fw_hdr.blocked);
    cv_text_in(&cv, ui_font(12, 0), x + 58, y + 36, w - 58 - 80, 18, t, T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
    toggle(x + w - 64, y + 24, (int)fw_hdr.enabled, H_FWON, "firewall toggle");
    y += 70 + 12;
    int n = (int)fw_hdr.nrules, ch = 40 + (n ? n : 1) * 36 + 10;
    card(x, y, w, ch);
    cv_text(&cv, ui_font(12, 0), x + 20, y + 13, L"Inbound rule", T.dim);
    cv_text(&cv, ui_font(12, 0), x + 250, y + 13, L"Action", T.dim);
    cv_text(&cv, ui_font(12, 0), x + 340, y + 13, L"Protocol", T.dim);
    cv_text(&cv, ui_font(12, 0), x + 430, y + 13, L"Port", T.dim);
    cv_text(&cv, ui_font(12, 0), x + 530, y + 13, L"Program", T.dim);
    cv_fill(&cv, x + 1, y + 38, w - 2, 1, T.border);
    for (int i = 0; i < n; i++) {
        fw_rule *r = &fw_rules[i];
        int ry = y + 42 + i * 36;
        WCHAR nm[40], ap[40];
        char hn[48];
        MultiByteToWideChar(CP_UTF8, 0, r->name, -1, nm, 40);
        MultiByteToWideChar(CP_UTF8, 0, r->app[0] ? r->app : "any", -1, ap, 40);
        cv_text_in(&cv, ui_font(13, 0), x + 20, ry + 8, 220, 20, nm, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
        cv_text(&cv, ui_font(13, 0), x + 250, ry + 8, r->action == 2 ? L"Block" : L"Allow", r->action == 2 ? 0xD05040 : T.text);
        cv_text(&cv, ui_font(13, 0), x + 340, ry + 8, r->proto == 6 ? L"TCP" : r->proto == 17 ? L"UDP" : L"Any", T.dim);
        if (r->port_lo == 0 && r->port_hi == 65535) lstrcpyW(t, L"Any"); else if (r->port_lo == r->port_hi) wsprintfW(t, L"%u", r->port_lo); else wsprintfW(t, L"%u-%u", r->port_lo, r->port_hi);
        cv_text(&cv, ui_font(13, 0), x + 430, ry + 8, t, T.dim);
        cv_text_in(&cv, ui_font(13, 0), x + 530, ry + 8, w - 530 - 60, 20, ap, T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
        lstrcpynA(hn, "fwdel ", 48); lstrcpynA(hn + 6, r->name, 40);
        hit(x + w - 48, ry + 3, 30, 30, H_FWDEL, i, hn);
        if (is_hot()) cv_round(&cv, (float)(x + w - 48), (float)(ry + 3), 30, 30, 5, T.press, 255);
        ui_icon(&cv, IC_DELETE, (float)(x + w - 42), (float)(ry + 9), 18, T.dim, NULL);
    }
    if (!n) cv_text(&cv, ui_font(13, 0), x + 20, y + 50, L"No rules: every unsolicited incoming connection is blocked.", T.dim);
    y += ch + 12;
    if (fw_adding) {
        card(x, y, w, 170);
        cv_text(&cv, ui_font(13, 0), x + 20, y + 22, L"Rule name", T.dim);
        cv_text(&cv, ui_font(13, 0), x + 20, y + 56, L"Port (or any)", T.dim);
        form_y = y + 18;
        cv_text(&cv, ui_font(13, 0), x + 20, y + 92, L"Action", T.dim);
        pill(x + 150, y + 86, 70, L"Allow", fw_act == 1, H_FWACT, 1, "fw allow");
        pill(x + 226, y + 86, 70, L"Block", fw_act == 2, H_FWACT, 2, "fw block");
        cv_text(&cv, ui_font(13, 0), x + 330, y + 92, L"Protocol", T.dim);
        pill(x + 400, y + 86, 56, L"TCP", fw_proto == 6, H_FWPROTO, 6, "fw tcp");
        pill(x + 462, y + 86, 56, L"UDP", fw_proto == 17, H_FWPROTO, 17, "fw udp");
        pill(x + 524, y + 86, 56, L"Any", fw_proto == 0, H_FWPROTO, 0, "fw any");
        button(x + w - 222, y + 124, 96, L"Add", H_FWADD, 0, "fw add", 1);
        button(x + w - 116, y + 124, 96, L"Cancel", H_FWCANCEL, 0, "fw cancel", 0);
        y += 170 + 12;
    } else {
        card(x, y, w, 64);
        cv_text(&cv, ui_font(13, 0), x + 20, y + 22, L"Let a program or a port through the firewall, or block it", T.text);
        button(x + w - 136, y + 16, 116, L"Add a rule", H_FWNEW, 0, "fw new", 0);
        y += 64 + 12;
    }
    if (fw_msg[0]) { cv_text(&cv, ui_font(13, 0), x + 4, y + 4, fw_msg, T.accent); y += 30; }
    fw_fields(form_y >= 0, x + 150, form_y);
    *py = y + 12;
}

/* ==== Apps: the program that opens each file type ==================================== */
typedef struct { WCHAR ext[16], progid[64], desc[64], cmd[300], prog[64]; int user; } Assoc;
static Assoc assoc[64];
static int nassoc;
static void assoc_fill(Assoc *a)
{
    WCHAR key[160];
    a->progid[0] = a->desc[0] = a->cmd[0] = a->prog[0] = 0; a->user = 0;
    reg_get_sz(HKEY_CLASSES_ROOT, a->ext, NULL, a->progid, 64);
    if (a->progid[0]) {
        reg_get_sz(HKEY_CLASSES_ROOT, a->progid, NULL, a->desc, 64);
        wsprintfW(key, L"%s\\shell\\open\\command", a->progid);
        reg_get_sz(HKEY_CLASSES_ROOT, key, NULL, a->cmd, 300);
        WCHAR uk[200], tmp[300];
        wsprintfW(uk, L"Software\\Classes\\%s\\shell\\open\\command", a->progid);
        a->user = reg_get_sz(HKEY_CURRENT_USER, uk, NULL, tmp, 300) && tmp[0];
    }
    if (!a->desc[0]) { WCHAR up[16]; lstrcpyW(up, a->ext + 1); CharUpperW(up); wsprintfW(a->desc, L"%s file", up); }
    /* the program's name out of the command: "C:\..\notepad.exe" "%1" -> Notepad */
    if (a->cmd[0]) {
        WCHAR exe[300];
        const WCHAR *c = a->cmd;
        int k = 0;
        if (*c == L'"') { c++; while (*c && *c != L'"' && k < 299) exe[k++] = *c++; }
        else while (*c && *c != L' ' && k < 299) exe[k++] = *c++;
        exe[k] = 0;
        ui_app_title(exe, a->prog, 64);
    }
}
static void assoc_scan(void)
{
    static const WCHAR *common[] = { L".txt", L".log", L".ini", L".md", L".csv", L".bmp", L".jpg", L".png", L".wav", L".mp3", L".avi", L".htm" };
    nassoc = 0;
    for (unsigned i = 0; i < sizeof common / sizeof common[0]; i++) { lstrcpyW(assoc[nassoc].ext, common[i]); nassoc++; }
    WCHAR sub[64];
    for (DWORD i = 0; nassoc < 64; i++) {
        DWORD n = 64;
        if (RegEnumKeyExW(HKEY_CLASSES_ROOT, i, sub, &n, NULL, NULL, NULL, NULL)) break;
        if (sub[0] != L'.' || lstrlenW(sub) > 12 || !lstrcmpiW(sub, L".exe") || !lstrcmpiW(sub, L".lnk")) continue;
        int dup = 0;
        for (int k = 0; k < nassoc; k++) if (!lstrcmpiW(assoc[k].ext, sub)) dup = 1;
        if (!dup) { lstrcpyW(assoc[nassoc].ext, sub); CharLowerW(assoc[nassoc].ext); nassoc++; }
    }
    for (int i = 0; i < nassoc; i++) assoc_fill(&assoc[i]);
    for (int i = 0; i < nassoc && i < 3; i++) ui_log("[settings] apps: %s opens with %s\n", u8(assoc[i].ext), assoc[i].cmd[0] ? u8(assoc[i].cmd) : "(nothing)");
}
static void refresh_log(void);
/* what setup programs registered: ...\CurrentVersion\Uninstall, for the computer (HKLM) and for the user (HKCU) */
#define UNINST L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall"
#define UNINST32 L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall"      /* and what 32-bit setup programs did */
typedef struct { WCHAR key[100], name[100], ver[40], pub[80], cmd[400]; DWORD kb; int user, fixed; } App;
static App apps[100];
static int napps;
static HANDLE uninst;                                      /* the uninstaller that runs */
static int app_cmp(const void *a, const void *b) { return lstrcmpiW(((const App *)a)->name, ((const App *)b)->name); }
static int installed_scan(void)                              /* 1: the list is another one than before */
{
    static App old[100];
    const int was = napps;
    memcpy(old, apps, sizeof old);
    napps = 0;
    for (int w = 0; w < 3; w++) {
        const int u = w == 1;
        const WCHAR *const uninst_key = w == 2 ? UNINST32 : UNINST;
        HKEY root = u ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE, k;
        if (RegOpenKeyExW(root, uninst_key, 0, KEY_READ, &k)) continue;
        for (DWORD i = 0; napps < 100; i++) {
            App *a = &apps[napps];
            WCHAR path[240], parent[8] = L"";
            DWORD n = 100, v = 0;
            const LONG e = RegEnumKeyExW(k, i, a->key, &n, NULL, NULL, NULL, NULL);
            if (e == ERROR_MORE_DATA) continue;
            if (e) break;
            a->name[0] = a->ver[0] = a->pub[0] = a->cmd[0] = 0; a->kb = 0; a->user = u;
            wsprintfW(path, L"%s\\%s", uninst_key, a->key);
            reg_get_sz(root, path, L"DisplayName", a->name, 100);
            reg_get_sz(root, path, L"ParentKeyName", parent, 8);
            if (!a->name[0] || parent[0] || (reg_get_dw(root, path, L"SystemComponent", &v) && v)) continue;      /* updates and hidden parts: not in the list, as on Windows */
            reg_get_sz(root, path, L"DisplayVersion", a->ver, 40); reg_get_sz(root, path, L"Publisher", a->pub, 80); reg_get_sz(root, path, L"UninstallString", a->cmd, 400);
            reg_get_dw(root, path, L"EstimatedSize", &a->kb);
            v = 0; a->fixed = !a->cmd[0] || (reg_get_dw(root, path, L"NoRemove", &v) && v);
            napps++;
        }
        RegCloseKey(k);
    }
    qsort(apps, (size_t)napps, sizeof apps[0], app_cmp);
    int same = was == napps;
    for (int i = 0; same && i < napps; i++) if (lstrcmpW(old[i].key, apps[i].key) || lstrcmpW(old[i].ver, apps[i].ver)) same = 0;
    if (!same) for (int i = 0; i < napps && i < 20; i++) ui_log("[settings] installed: %s, version %s, %s\n", u8(apps[i].name), u8(apps[i].ver), apps[i].user ? "for this user" : "for everyone");
    return !same;
}
static void app_remove(const App *a)
{
    WCHAR m[260], cmd[400], file[400];
    const WCHAR *args = L"";
    wsprintfW(m, L"Remove %s from this computer?", a->name);
    if (uninst || MessageBoxW(hMain, m, L"Settings", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    ExpandEnvironmentStringsW(a->cmd, cmd, 400);
    /* the program and its arguments: in quotes, or the shortest beginning that is a file (names with spaces), as CreateProcess does */
    if (cmd[0] == L'"') { WCHAR *q = wcschr(cmd + 1, L'"'); lstrcpynW(file, cmd + 1, q ? (int)(q - cmd) : 400); args = q ? q + 1 : L""; }
    else {
        WCHAR *q = cmd;
        for (;;) {
            q = wcschr(q, L' ');
            if (!q) { lstrcpyW(file, cmd); args = L""; if (GetFileAttributesW(file) == INVALID_FILE_ATTRIBUTES) { q = wcschr(cmd, L' '); if (q) { lstrcpynW(file, cmd, (int)(q - cmd) + 1); args = q + 1; } } break; }
            lstrcpynW(file, cmd, (int)(q - cmd) + 1);
            const DWORD at = GetFileAttributesW(file);
            if (at != INVALID_FILE_ATTRIBUTES && !(at & FILE_ATTRIBUTE_DIRECTORY)) { args = q + 1; break; }
            q++;
        }
    }
    while (*args == L' ') args++;
    ui_log("[settings] removing %s: %s\n", u8(a->name), u8(a->cmd));
    SHELLEXECUTEINFOW x = { .cbSize = sizeof x, .fMask = SEE_MASK_NOCLOSEPROCESS, .hwnd = hMain, .lpFile = file, .lpParameters = args, .nShow = SW_SHOWNORMAL };
    if (!ShellExecuteExW(&x)) { ui_log("[settings] the uninstaller did not start: %u\n", (unsigned)GetLastError()); return; }     /* (the shell said why) */
    uninst = x.hProcess;
}
static void installed_tick(void)
{
    if (uninst && WaitForSingleObject(uninst, 0) == WAIT_OBJECT_0) { DWORD c = 0; GetExitCodeProcess(uninst, &c); CloseHandle(uninst); uninst = NULL; ui_log("[settings] the uninstaller ended: %u\n", (unsigned)c); }
    if (installed_scan()) refresh_log();
}
static void draw_installed(int x, int *py, int w)
{
    int y = *py;
    heading(x, &y, L"Installed apps");
    if (!napps) { card(x, y, w, 48); cv_text(&cv, ui_font(13, 0), x + 20, y + 15, L"No programs were installed with a setup program.", T.dim); *py = y + 48 + 24; return; }
    card(x, y, w, napps * 52 + 12);
    for (int i = 0; i < napps; i++) {
        const App *a = &apps[i];
        const int ry = y + 6 + i * 52;
        WCHAR t[200], sz[40] = L"";
        char nm[48];
        if (a->kb >= 1024) wsprintfW(sz, L"%u.%u MB", (unsigned)(a->kb / 1024), (unsigned)(a->kb % 1024 * 10 / 1024)); else if (a->kb) wsprintfW(sz, L"%u KB", (unsigned)a->kb);
        wsprintfW(t, L"%s%s%s%s%s", a->ver, a->ver[0] && a->pub[0] ? L"  |  " : L"", a->pub, a->user ? L"  |  " : L"", a->user ? L"only for you" : L"");
        ui_icon(&cv, IC_APP, (float)(x + 18), (float)(ry + 13), 26, T.text, a->name);
        cv_text_in(&cv, ui_font(13, 1), x + 60, ry + 8, w - 60 - 230, 20, a->name, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
        cv_text_in(&cv, ui_font(12, 0), x + 60, ry + 28, w - 60 - 230, 18, t, T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
        cv_text_in(&cv, ui_font(12, 0), x + w - 220, ry + 17, 96, 18, sz, T.dim, DT_SINGLELINE | DT_RIGHT);
        wsprintfA(nm, "remove %.40s", u8(a->name));
        if (!a->fixed) button(x + w - 112, ry + 10, 92, L"Remove", H_UNINST, i, nm, 0);
    }
    *py = y + napps * 52 + 12 + 24;
}
static void draw_apps(int x, int *py, int w)
{
    draw_installed(x, py, w);
    int y = *py;
    heading(x, &y, L"Default programs by file type");
    cv_text_in(&cv, ui_font(13, 0), x, y - 4, w, 20, L"The program that opens a file when you double-click it. Your choices are kept for your account.", T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
    y += 28;
    card(x, y, w, nassoc * 44 + 12);
    for (int i = 0; i < nassoc; i++) {
        Assoc *a = &assoc[i];
        int ry = y + 6 + i * 44;
        char nm[40];
        wsprintfA(nm, "assoc %s", u8(a->ext));
        ui_icon(&cv, ui_icon_for_file(a->ext, 0), (float)(x + 18), (float)(ry + 10), 22, T.text, NULL);
        cv_text(&cv, ui_font(13, 1), x + 54, ry + 5, a->ext, T.text);
        cv_text_in(&cv, ui_font(12, 0), x + 54, ry + 23, 200, 16, a->desc, T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
        if (a->cmd[0]) {
            ui_icon(&cv, ui_icon_for_exe(a->prog[0] ? a->prog : L"app"), (float)(x + 270), (float)(ry + 10), 22, T.text, a->prog);
            cv_text_in(&cv, ui_font(13, 0), x + 302, ry + 12, w - 302 - 130, 20, a->prog, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
            if (a->user) cv_text_in(&cv, ui_font(11, 0), x + 302, ry + 28, 200, 14, L"your choice", T.accent, DT_SINGLELINE);
        } else cv_text(&cv, ui_font(13, 0), x + 270, ry + 12, L"No program set", T.dim);
        button(x + w - 112, ry + 6, 92, a->cmd[0] ? L"Change" : L"Choose", H_APPSET, i, nm, 0);
    }
    y += nassoc * 44 + 12 + 16;
    card(x, y, w, 64);
    cv_text(&cv, ui_font(13, 0), x + 20, y + 22, L"Go back to the programs Portals sets up for every file type", T.text);
    button(x + w - 116, y + 16, 96, L"Reset", H_APPRESET, 0, "assoc reset", 0);
    y += 64 + 24;
    *py = y;
}

/* ==== Personalisation ================================================================ */
static const u32 accents[8] = { 0xE8731A, 0xD9A021, 0xC4522B, 0xB03A5B, 0x8A5FBF, 0x4F8A4B, 0x2F8F8F, 0x5B7FA6 };
static const u32 wallcols[8] = { 0x3A2418, 0x1E150F, 0x5A3720, 0x7A3E12, 0x2E3B2A, 0x23323A, 0x3A2A3F, 0x101010 };
static void swatches(int x, int y, const u32 *cols, u32 current, int id)
{
    for (int i = 0; i < 8; i++) {
        char nm[32];
        wsprintfA(nm, "%s %06X", id == H_ACCENT ? "accent" : "wallcolour", cols[i]);
        hit(x + i * 46, y, 38, 38, id, i, nm);
        cv_round(&cv, (float)(x + i * 46), (float)y, 38, 38, 6, cols[i], 255);
        if (is_hot()) cv_round_line(&cv, (float)(x + i * 46), (float)y, 38, 38, 6, 2, T.text, 160);
        if (cols[i] == current) { cv_round_line(&cv, (float)(x + i * 46 - 3), (float)(y - 3), 44, 44, 8, 2, T.text, 255); ui_icon(&cv, IC_CHECK, (float)(x + i * 46 + 10), (float)(y + 10), 18, 0xFFFFFF, NULL); }
    }
}
static void draw_personal(int x, int *py, int w)
{
    int y = *py;
    DWORD mode = 0, col = 0x3A2418;
    WCHAR img[300] = L"";
    reg_get_dw(HKEY_CURRENT_USER, THEME_KEY, L"WallpaperMode", &mode);
    reg_get_dw(HKEY_CURRENT_USER, THEME_KEY, L"WallpaperColor", &col);
    reg_get_sz(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"Wallpaper", img, 300);
    heading(x, &y, L"Background");
    card(x, y, w, 236);
    static const WCHAR *wm[3] = { L"Portals picture", L"Solid colour", L"Picture (BMP or JPEG file)" };
    static const char *wn[3] = { "wallpaper portals", "wallpaper colour", "wallpaper picture" };
    for (int i = 0; i < 3; i++) {
        int ry = y + 8 + i * 38;
        hit(x + 6, ry, 300, 36, H_WALLMODE, i, wn[i]);
        if (is_hot()) cv_round(&cv, (float)(x + 6), (float)ry, 300, 36, 5, T.hover, 255);
        radio(x + 20, ry + 9, (int)mode == i);
        cv_text(&cv, ui_font(13, 0), x + 52, ry + 9, wm[i], T.text);
    }
    cv_fill(&cv, x + 1, y + 128, w - 2, 1, T.border);
    cv_text(&cv, ui_font(13, 0), x + 20, y + 148, L"Colour", T.dim);
    swatches(x + 120, y + 138, wallcols, col & 0xFFFFFF, H_WALLCOL);
    cv_text(&cv, ui_font(13, 0), x + 20, y + 198, L"Picture", T.dim);
    cv_text_in(&cv, ui_font(13, 0), x + 120, y + 198, w - 120 - 130, 20, img[0] ? img : L"(none chosen)", img[0] ? T.text : T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
    button(x + w - 116, y + 190, 96, L"Browse...", H_BROWSE, 0, "browse", 0);
    y += 236 + 24;
    heading(x, &y, L"Accent colour");
    card(x, y, w, 70);
    swatches(x + 20, y + 16, accents, T.accent, H_ACCENT);
    y += 70 + 24;
    heading(x, &y, L"Mode");
    card(x, y, w, 132);
    for (int i = 0; i < 2; i++) {
        int bx = x + 20 + i * 190;
        hit(bx, y + 16, 170, 100, H_DARK, !i, i ? "mode light" : "mode dark");
        int on = T.dark == !i;
        u32 bg = i ? 0xF6F1EC : 0x1E150F, pn = i ? 0xFFFFFF : 0x30221A, tx = i ? 0x231A13 : 0xF3E6D6;
        cv_round(&cv, (float)bx, (float)(y + 16), 170, 100, 8, bg, 255);
        cv_round_line(&cv, (float)bx, (float)(y + 16), 170, 100, 8, on ? 2.0f : 1.0f, on ? T.accent : T.border, 255);
        cv_round(&cv, (float)(bx + 14), (float)(y + 30), 60, 44, 4, pn, 255);
        cv_round(&cv, (float)(bx + 84), (float)(y + 30), 72, 8, 4, T.accent, 255);
        cv_round(&cv, (float)(bx + 84), (float)(y + 46), 52, 6, 3, mix(bg, tx, 110), 255);
        cv_round(&cv, (float)(bx + 84), (float)(y + 60), 62, 6, 3, mix(bg, tx, 110), 255);
        cv_text(&cv, ui_font(13, on), bx + 14, y + 88, i ? L"Light brown" : L"Dark brown", tx);
    }
    y += 132 + 24;
    *py = y;
}

/* ==== Time =========================================================================== */
typedef struct { DWORD klid, hkl; char name[40]; DWORD rtl; } KbInfo;       /* win32/nls/kbd.h */
typedef struct { DWORD enabled, state; LONGLONG last, off; ULONGLONG count; char server[64]; } NtpInfo;     /* win32/nls/tz.h */
static int (WINAPI *tz_get)(int, const char **, const char **, const char **);
static ULONGLONG (WINAPI *clock_op)(UINT, ULONGLONG);
static BOOL (WINAPI *set_region)(const WCHAR *);
static BOOL (WINAPI *kb_known)(UINT, KbInfo *);
static DWORD (WINAPI *kb_set)(const DWORD *, UINT);
static void time_fns(void)
{
    if (tz_get) return;
    HMODULE k = GetModuleHandleW(L"kernel32.dll"), u = GetModuleHandleW(L"user32.dll");
    tz_get = (void *)GetProcAddress(k, "PortalsTimeZone"); clock_op = (void *)GetProcAddress(k, "PortalsClock"); set_region = (void *)GetProcAddress(k, "PortalsSetUserLocale");
    kb_known = (void *)GetProcAddress(u, "PortalsKeyboardKnown"); kb_set = (void *)GetProcAddress(u, "PortalsKeyboardSet");
}
/* the zones shown at once; "More time zones" shows all of them */
static const char *const zones[] = { "Pacific Standard Time", "Eastern Standard Time", "E. South America Standard Time", "GMT Standard Time", "W. Europe Standard Time", "FLE Standard Time",
    "Turkey Standard Time", "India Standard Time", "China Standard Time", "Tokyo Standard Time", "AUS Eastern Standard Time", "New Zealand Standard Time" };
#define NZONES ((int)(sizeof zones / sizeof zones[0]))
static int list_open;                                      /* 1 all time zones, 2 all regions, 3 all keyboard layouts */
static int zone_by_key(const char *key) { const char *k; int n = tz_get ? tz_get(-1, NULL, NULL, NULL) : 0; for (int i = 0; i < n; i++) { tz_get(i, &k, NULL, NULL); if (!lstrcmpA(k, key)) return i; } return -1; }
static int region_n;
static struct { WCHAR name[12], label[80]; } regions[64];
static BOOL CALLBACK region_cb(LPWSTR n, DWORD f, LPARAM p)
{
    (void)p;
    if (!*n || (f & LOCALE_NEUTRALDATA) || region_n >= 64) return TRUE;
    lstrcpynW(regions[region_n].name, n, 12);
    GetLocaleInfoEx(n, LOCALE_SENGLISHDISPLAYNAME, regions[region_n].label, 80);
    region_n++;
    return TRUE;
}
static DWORD my_kb[8];                                     /* the user's layouts, the one in use first */
static int n_my_kb;
static KbInfo kb_all[64];
static int n_kb_all;
static void kb_read(void)
{
    HKL l[8];
    int n = GetKeyboardLayoutList(8, l);
    if (!n_kb_all) while (n_kb_all < 64 && kb_known && kb_known((UINT)n_kb_all, &kb_all[n_kb_all])) n_kb_all++;
    n_my_kb = 0;
    for (int i = 0; i < n; i++) for (int k = 0; k < n_kb_all; k++) if (kb_all[k].hkl == (DWORD)(ULONG_PTR)l[i]) { my_kb[n_my_kb++] = kb_all[k].klid; break; }
}
static const char *kb_label(DWORD klid) { for (int i = 0; i < n_kb_all; i++) if (kb_all[i].klid == klid) return kb_all[i].name; return "?"; }
static void row(int x, int y, int w, const char *label, int on, int id, int arg, const char *name)
{
    WCHAR t[90];
    MultiByteToWideChar(CP_UTF8, 0, label, -1, t, 90);
    hit(x + 6, y, w - 12, 34, id, arg, name);
    if (is_hot() || on) cv_round(&cv, (float)(x + 6), (float)y, (float)(w - 12), 34, 5, on ? T.sel : T.hover, 255);
    radio(x + 20, y + 8, on);
    cv_text(&cv, ui_font(13, 0), x + 52, y + 8, t, T.text);
}
static void draw_time(int x, int *py, int w)
{
    int y = *py;
    SYSTEMTIME st;
    DYNAMIC_TIME_ZONE_INFORMATION tz;
    time_fns();
    GetLocalTime(&st);
    GetDynamicTimeZoneInformation(&tz);
    static const WCHAR *mon[12] = { L"January", L"February", L"March", L"April", L"May", L"June", L"July", L"August", L"September", L"October", L"November", L"December" };
    static const WCHAR *dn[7] = { L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday" };
    WCHAR t[80];
    card(x, y, w, 108);
    ui_fmt_clock(&st, t, 1);
    cv_text(&cv, ui_font(40, 0), x + 24, y + 14, t, T.text);
    wsprintfW(t, L"%s, %d %s %d", dn[st.wDayOfWeek % 7], st.wDay, mon[(st.wMonth + 11) % 12], st.wYear);
    cv_text(&cv, ui_font(13, 0), x + 26, y + 72, t, T.dim);
    button(x + w - 250, y + 38, 54, L"-1 h", H_TIMEADJ, -60, "time -60", 0);
    button(x + w - 192, y + 38, 54, L"+1 h", H_TIMEADJ, 60, "time +60", 0);
    button(x + w - 134, y + 38, 54, L"-1 min", H_TIMEADJ, -1, "time -1", 0);
    button(x + w - 76, y + 38, 54, L"+1 min", H_TIMEADJ, 1, "time +1", 0);
    y += 108 + 12;
    card(x, y, w, 132);
    if (clock_op) {
        NtpInfo ni;
        ZeroMemory(&ni, sizeof ni);
        clock_op(3, (ULONGLONG)(ULONG_PTR)&ni);
        static const WCHAR *const st_name[] = { L"Off", L"No network", L"Waiting for the time server", L"Synchronised", L"The time server did not answer" };
        cv_text(&cv, ui_font(13, 0), x + 20, y + 14, L"Set the time automatically", T.text);
        MultiByteToWideChar(CP_UTF8, 0, ni.server, -1, t, 60);
        WCHAR line[160];
        wsprintfW(line, L"%s (%s)", st_name[ni.state < 5 ? ni.state : 0], t);
        cv_text(&cv, ui_font(12, 0), x + 20, y + 33, line, T.dim);
        if (ni.enabled) button(x + w - 176, y + 14, 96, L"Now", H_SYNCNOW, 0, "sync now", 0);
        toggle(x + w - 64, y + 20, (int)ni.enabled, H_SYNC, "time sync");
        cv_fill(&cv, x + 1, y + 66, w - 2, 1, T.border);
        int local = clock_op(2, 0) == 1;
        cv_text(&cv, ui_font(13, 0), x + 20, y + 80, L"The computer's own clock keeps local time", T.text);
        cv_text(&cv, ui_font(12, 0), x + 20, y + 99, L"On if Windows is installed on this computer too", T.dim);
        toggle(x + w - 64, y + 88, local, H_RTC, "rtc local");
    }
    y += 132 + 24;
    heading(x, &y, L"Time zone");
    {
        char key[128];
        WideCharToMultiByte(CP_UTF8, 0, tz.TimeZoneKeyName, -1, key, sizeof key, NULL, NULL);
        int cur = zone_by_key(key), n = tz_get ? tz_get(-1, NULL, NULL, NULL) : 0, shown[200], k = 0;
        if (list_open == 1) for (int i = 0; i < n && k < 200; i++) shown[k++] = i;
        else {
            int in = 0;
            for (int i = 0; i < NZONES; i++) { shown[k] = zone_by_key(zones[i]); in |= shown[k] == cur; if (shown[k] >= 0) k++; }
            if (!in && cur >= 0) { for (int i = k++; i > 0; i--) shown[i] = shown[i - 1]; shown[0] = cur; }
        }
        card(x, y, w, k * 36 + 12 + 40);
        for (int i = 0; i < k; i++) {
            const char *zk, *zl;
            char nm[48];
            DYNAMIC_TIME_ZONE_INFORMATION zi;
            tz_get(shown[i], &zk, &zl, NULL);
            int ry = y + 6 + i * 36, bias = EnumDynamicTimeZoneInformation((DWORD)shown[i], &zi) ? 0 : -(int)zi.Bias;
            if (list_open == 1 || i >= NZONES) lstrcpynA(nm, zk, 48); else wsprintfA(nm, "zone %d", bias);
            row(x, ry, w, zl, shown[i] == cur, H_TZ, shown[i], nm);
        }
        y += k * 36 + 6;
        button(x + 20, y + 2, 170, list_open == 1 ? L"Fewer time zones" : L"More time zones", H_LIST, 1, "all zones", 0);
        y += 46 + 24;
    }
    heading(x, &y, L"Clock and date format");
    card(x, y, w, 118);
    cv_text(&cv, ui_font(13, 0), x + 20, y + 22, L"24-hour clock", T.text);
    cv_text(&cv, ui_font(12, 0), x + 20, y + 41, T.clock24 ? L"14:05 instead of 2:05 PM" : L"2:05 PM instead of 14:05", T.dim);
    toggle(x + w - 64, y + 24, T.clock24, H_CLOCK24, "clock24");
    cv_fill(&cv, x + 1, y + 68, w - 2, 1, T.border);
    cv_text(&cv, ui_font(13, 0), x + 20, y + 84, L"Short date", T.text);
    {
        static const WCHAR *dl[3] = { L"2026-12-31", L"31/12/2026", L"12/31/2026" };
        static const char *dnm[3] = { "date iso", "date dmy", "date mdy" };
        for (int i = 0; i < 3; i++) pill(x + w - 20 - (3 - i) * 116 + 6, y + 78, 110, dl[i], T.datefmt == i, H_DATEFMT, i, dnm[i]);
    }
    y += 118 + 24;
    heading(x, &y, L"Region");
    {
        WCHAR me[LOCALE_NAME_MAX_LENGTH] = L"";
        GetUserDefaultLocaleName(me, LOCALE_NAME_MAX_LENGTH);
        if (!region_n) EnumSystemLocalesEx(region_cb, LOCALE_ALL, 0, NULL);
        int k = 0, n = list_open == 2 ? region_n : 1;
        card(x, y, w, n * 36 + 12 + 40);
        for (int i = 0; i < region_n; i++) {
            int on = !lstrcmpW(regions[i].name, me);
            char nm[48], lb[90];
            if (!on && list_open != 2) continue;
            WideCharToMultiByte(CP_UTF8, 0, regions[i].name, -1, nm, 12, NULL, NULL);
            WideCharToMultiByte(CP_UTF8, 0, regions[i].label, -1, lb, 90, NULL, NULL);
            char hn[24];
            wsprintfA(hn, "region %s", nm);
            row(x, y + 6 + 36 * k++, w, lb, on, H_REGION, i, hn);
        }
        y += n * 36 + 6;
        button(x + 20, y + 2, 170, list_open == 2 ? L"Fewer regions" : L"Other regions", H_LIST, 2, "all regions", 0);
        cv_text(&cv, ui_font(12, 0), x + 206, y + 9, L"Dates, numbers, sorting, and the language of programs that have it", T.dim);
        y += 46 + 24;
    }
    heading(x, &y, L"Keyboard");
    {
        kb_read();
        card(x, y, w, n_my_kb * 36 + 12 + 40);
        for (int i = 0; i < n_my_kb; i++) {
            char nm[48];
            int ry = y + 6 + i * 36;
            wsprintfA(nm, "keyboard %08X", (unsigned)my_kb[i]);
            row(x, ry, w, kb_label(my_kb[i]), i == 0, H_KBUSE, i, nm);
            if (n_my_kb > 1) { wsprintfA(nm, "remove %08X", (unsigned)my_kb[i]); hit(x + w - 48, ry + 2, 30, 30, H_KBDEL, i, nm); cv_text(&cv, ui_font(15, 0), x + w - 39, ry + 6, L"\u00D7", is_hot() ? T.text : T.dim); }
        }
        y += n_my_kb * 36 + 6;
        button(x + 20, y + 2, 170, list_open == 3 ? L"Close" : L"Add a keyboard", H_LIST, 3, "add keyboard", 0);
        cv_text(&cv, ui_font(12, 0), x + 206, y + 9, L"Windows key + Space or Alt + Shift: the next one", T.dim);
        y += 46 + 12;
        if (list_open == 3) {
            card(x, y, w, n_kb_all * 36 + 12);
            for (int i = 0; i < n_kb_all; i++) {
                char nm[48];
                int have = 0;
                for (int k = 0; k < n_my_kb; k++) have |= my_kb[k] == kb_all[i].klid;
                wsprintfA(nm, "add %08X", (unsigned)kb_all[i].klid);
                row(x, y + 6 + i * 36, w, kb_all[i].name, have, H_KBADD, i, nm);
            }
            y += n_kb_all * 36 + 12;
        }
        y += 12;
    }
    kv(x + 20, y, w - 40, L"Text encoding", L"Unicode (UTF-8 is the system code page)");
    y += 24 + 24;
    *py = y;
}

/* ==== Power ========================================================================== */
typedef int (WINAPI *lid_fn)(int);
static int lid_action(int set)
{
    static lid_fn f;
    if (!f) f = (lid_fn)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "PortalsLidAction");
    return f ? f(set) : 1;
}
static void draw_power(int x, int *py, int w)
{
    int y = *py;
    SYSTEM_POWER_STATUS ps;
    WCHAR t[120];
    heading(x, &y, L"Battery");
    card(x, y, w, 70);
    if (GetSystemPowerStatus(&ps) && !(ps.BatteryFlag & 128) && ps.BatteryFlag != 255) {
        ui_icon(&cv, IC_BATTERY, (float)(x + 20), (float)(y + 22), 26, T.text, NULL);
        if (ps.BatteryLifePercent <= 100) wsprintfW(t, L"%d%%  %s", ps.BatteryLifePercent, (ps.BatteryFlag & 8) ? L"charging" : ps.ACLineStatus == 1 ? L"plugged in" : L"on battery");
        else lstrcpyW(t, L"Battery present");
        cv_text(&cv, ui_font(15, 1), x + 60, y + 24, t, T.text);
    } else {
        ui_icon(&cv, IC_PLUG, (float)(x + 20), (float)(y + 22), 26, T.dim, NULL);
        cv_text(&cv, ui_font(13, 0), x + 60, y + 26, L"This computer has no battery: it runs on mains power.", T.dim);
    }
    y += 70 + 24;
    heading(x, &y, L"When I close the lid");
    card(x, y, w, 88);
    int la = lid_action(-1);
    static const WCHAR *ll[2] = { L"Do nothing", L"Turn off the display" };
    for (int i = 0; i < 2; i++) {
        int ry = y + 6 + i * 38;
        hit(x + 6, ry, w - 12, 36, H_LID, i, i ? "lid off" : "lid nothing");
        if (is_hot() || la == i) cv_round(&cv, (float)(x + 6), (float)ry, (float)(w - 12), 36, 5, la == i ? T.sel : T.hover, 255);
        radio(x + 20, ry + 9, la == i);
        cv_text(&cv, ui_font(13, 0), x + 52, ry + 9, ll[i], T.text);
    }
    y += 88 + 24;
    heading(x, &y, L"Power");
    card(x, y, w, 66);
    button(x + 20, y + 17, 110, L"Sleep", H_SLEEP, 0, "sleep", 0);
    button(x + 140, y + 17, 110, L"Restart", H_RESTART, 0, "restart", 0);
    button(x + 260, y + 17, 110, L"Shut down", H_SHUTDOWN, 0, "shutdown", 0);
    y += 66 + 24;
    *py = y;
}

/* ==== Controllers ====================================================================== */
typedef unsigned long long (WINAPI *pad_fn)(unsigned long long op, unsigned long long a, void *b, unsigned long long c);
static pad_info pad_i[8];
static pad_state pad_s[8];
static int npads, rumbling = -1;
static DWORD rumble_end;
static unsigned long long pad_call(int op, unsigned long long a, void *b)
{
    static pad_fn f;
    if (!f) { HMODULE m = LoadLibraryW(L"xinput1_4.dll"); f = m ? (pad_fn)(void *)GetProcAddress(m, "PortalsGamepad") : NULL; }
    return f ? f((unsigned long long)op, a, b, 0) : (unsigned long long)-1;
}
static int pads_scan(void)                                    /* 1: something changed */
{
    pad_info i; pad_state s;
    int n = 0, ch = 0;
    ZeroMemory(&i, sizeof i); ZeroMemory(&s, sizeof s);
    for (; n < 8 && pad_call(PADOP_ENUM, (unsigned)n, &i) == 0; n++) {
        if (pad_call(PADOP_STATE, i.id, &s)) break;
        if (n >= npads || i.id != pad_i[n].id || s.packet != pad_s[n].packet) ch |= n >= npads || i.id != pad_i[n].id ? 3 : 1;
        pad_i[n] = i; pad_s[n] = s;
    }
    if (n != npads) ch |= 3;
    npads = n;
    return ch;
}
static void redraw(void);
static void refresh_log(void);
static void pads_tick(void)
{
    int ch = pads_scan();
    if (rumbling >= 0 && (int)(GetTickCount() - rumble_end) >= 0) { pad_call(PADOP_RUMBLE, (unsigned)rumbling, NULL); rumbling = -1; ch |= 1; }
    if (ch & 2) refresh_log(); else if (ch) redraw();
}
static void pads_rumble(int id)
{
    rumbling = id; rumble_end = GetTickCount() + 700;
    pad_call(PADOP_RUMBLE, (unsigned)id, (void *)(ULONG_PTR)0xA000C000u);
    ui_log("[settings] vibration test on controller %d\n", id);
}
static void stick(int x, int y, unsigned short ax, unsigned short ay, const WCHAR *name, int down)
{
    cv_ring(&cv, x + 45.0f, y + 45.0f, 44, 2, T.border, 255);
    cv_fill(&cv, x + 45, y + 8, 1, 74, T.border); cv_fill(&cv, x + 8, y + 45, 74, 1, T.border);
    cv_circle(&cv, x + 45 + (ax - 32768) * 34 / 32768.0f, y + 45 + (ay - 32768) * 34 / 32768.0f, 9, down ? T.accent_hi : T.accent, 255);
    cv_text_in(&cv, ui_font(12, 0), x - 20, y + 96, 130, 18, name, T.dim, DT_CENTER | DT_SINGLELINE);
}
static void draw_pads(int x, int *py, int w)
{
    static const WCHAR *axn[8] = { L"X axis", L"Y axis", L"Z axis", L"X rotation", L"Y rotation", L"Z rotation", L"Slider", L"Slider 2" };
    static const WCHAR *xbn[10] = { L"A", L"B", L"X", L"Y", L"LB", L"RB", L"Back", L"Start", L"L3", L"R3" };
    int y = *py;
    WCHAR t[160];
    heading(x, &y, L"Game controllers");
    if (!npads) {
        card(x, y, w, 72);
        ui_icon(&cv, IC_PLUG, (float)(x + 20), (float)(y + 24), 22, T.dim, NULL);
        cv_text(&cv, ui_font(13, 0), x + 54, y + 26, L"No game controller is connected. Plug one in: it appears here by itself.", T.dim);
        y += 72 + 16;
    }
    for (int k = 0; k < npads; k++) {
        const pad_info *i = &pad_i[k];
        const pad_state *s = &pad_s[k];
        int xb = i->kind == PAD_KIND_X360 || i->kind == PAD_KIND_X360W || i->kind == PAD_KIND_XONE, sony = i->kind == PAD_KIND_DS4 || i->kind == PAD_KIND_DS5;
        int rows = 0;
        for (int a = 0; a < 8; a++) rows += (i->axis_mask >> a) & 1;
        int h = 72 + (rows * 24 > 140 ? rows * 24 : 140) + 20 + ((i->nbtn + 12) / 13) * 34 + 10;
        card(x, y, w, h);
        ui_icon(&cv, IC_PLUG, (float)(x + 20), (float)(y + 18), 22, T.text, NULL);
        MultiByteToWideChar(CP_UTF8, 0, i->name, -1, t, 100);
        cv_text(&cv, ui_font(14, 1), x + 54, y + 13, t, T.text);
        if (i->xslot >= 0) wsprintfW(t, L"USB %04X:%04X  \x00B7  player %d for games that use XInput", i->vid, i->pid, i->xslot + 1);
        else wsprintfW(t, L"USB %04X:%04X  \x00B7  for games that use DirectInput", i->vid, i->pid);
        cv_text(&cv, ui_font(12, 0), x + 54, y + 34, t, T.dim);
        char nm[40];
        wsprintfA(nm, "vibration %u", i->id);
        if (i->motors) button(x + w - 146, y + 16, 126, rumbling == (int)i->id ? L"Vibrating" : L"Test vibration", H_RUMBLE, (int)i->id, nm, 0);
        cv_fill(&cv, x + 1, y + 64, w - 2, 1, T.border);
        int ty = y + 78, left = x + 24;
        int rx = xb ? PAD_AX_RX : PAD_AX_Z, ry = xb ? PAD_AX_RY : PAD_AX_RZ;
        if ((i->axis_mask & 3) == 3) { stick(left, ty, s->ax[0], s->ax[1], i->usage == 4 ? L"Stick" : L"Left stick", xb ? (s->buttons >> 8) & 1 : sony ? (s->buttons >> 10) & 1 : 0); left += 116; }
        if (i->usage != 4 && ((i->axis_mask >> rx) & 1) && ((i->axis_mask >> ry) & 1)) { stick(left, ty, s->ax[rx], s->ax[ry], L"Right stick", xb ? (s->buttons >> 9) & 1 : sony ? (s->buttons >> 11) & 1 : 0); left += 116; }
        if (i->npov) {                                        /* the hat: eight dots around a middle one */
            static const signed char dx[8] = { 0, 1, 1, 1, 0, -1, -1, -1 }, dy[8] = { -1, -1, 0, 1, 1, 1, 0, -1 };
            cv_circle(&cv, left + 45.0f, ty + 45.0f, 5, s->pov[0] < 0 ? T.accent : T.border, 255);
            for (int d = 0; d < 8; d++) cv_circle(&cv, left + 45 + dx[d] * (d & 1 ? 22.0f : 30.0f), ty + 45 + dy[d] * (d & 1 ? 22.0f : 30.0f), d & 1 ? 5.0f : 7.0f, s->pov[0] == d * 4500 ? T.accent : T.border, 255);
            cv_text_in(&cv, ui_font(12, 0), left - 20, ty + 96, 130, 18, i->usage == 4 ? L"Hat" : L"Directional pad", T.dim, DT_CENTER | DT_SINGLELINE);
            left += 116;
        }
        int bx = left + 96, bw = x + w - 70 - bx, ay = ty;
        if (bw > 40) for (int a = 0; a < 8; a++) {
            if (!((i->axis_mask >> a) & 1)) continue;
            cv_text(&cv, ui_font(12, 0), left + 14, ay, xb && a == PAD_AX_Z ? L"Triggers" : sony && a == PAD_AX_RX ? L"L2" : sony && a == PAD_AX_RY ? L"R2" : axn[a], T.dim);
            cv_round(&cv, (float)bx, (float)(ay + 5), (float)bw, 8, 4, T.border, 255);
            cv_round(&cv, (float)bx, (float)(ay + 5), (float)(8 + (bw - 8) * s->ax[a] / 65535), 8, 4, T.accent, 255);
            wsprintfW(t, L"%d%%", s->ax[a] * 100 / 65535);
            cv_text_in(&cv, ui_font(12, 0), bx + bw + 6, ay, 44, 18, t, T.dim, DT_RIGHT | DT_SINGLELINE);
            ay += 24;
        }
        ty += (rows * 24 > 140 ? rows * 24 : 140) + 6;
        for (int b = 0; b < i->nbtn && b < 32; b++) {
            int cx = x + 24 + (b % 13) * 52, cy = ty + (b / 13) * 34, on = (s->buttons >> b) & 1;
            cv_round(&cv, (float)cx, (float)cy, 46, 26, 13, on ? T.accent : T.hover, 255);
            cv_round_line(&cv, (float)cx, (float)cy, 46, 26, 13, 1, on ? T.accent_hi : T.border, 255);
            if (xb && b < 10) lstrcpyW(t, xbn[b]); else wsprintfW(t, L"%d", b + 1);
            cv_text_in(&cv, ui_font(12, on), cx, cy, 46, 26, t, on ? T.accent_text : T.text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        y += h + 16;
    }
    *py = y + 8;
}

/* ==== Accounts ======================================================================== */
typedef struct { WCHAR name[64]; int admin, disabled; } User;
static User users[16];
static int nusers, pw_user = -1, add_user;
static WCHAR acct_msg[160];
static void users_scan(void)
{
    USER_INFO_1 *ui = NULL;
    DWORD rd = 0, tot = 0;
    nusers = 0;
    if (NetUserEnum(NULL, 1, 0, (LPBYTE *)&ui, MAX_PREFERRED_LENGTH, &rd, &tot, NULL) == 0 && ui) {
        for (DWORD i = 0; i < rd && nusers < 16; i++) {
            lstrcpynW(users[nusers].name, ui[i].usri1_name, 64);
            users[nusers].admin = ui[i].usri1_priv == USER_PRIV_ADMIN; users[nusers].disabled = (ui[i].usri1_flags & UF_ACCOUNTDISABLE) != 0;
            nusers++;
        }
        NetApiBufferFree(ui);
    }
}
static void pw_fields(int show, int x, int y, int with_name)
{
    if (!hPw1) {
        hPw1 = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_BORDER | ES_PASSWORD | ES_AUTOHSCROLL, 0, 0, 10, 10, hMain, (HMENU)201, hInst, NULL);
        hPw2 = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_BORDER | ES_PASSWORD | ES_AUTOHSCROLL, 0, 0, 10, 10, hMain, (HMENU)202, hInst, NULL);
        hUserName = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_BORDER | ES_AUTOHSCROLL, 0, 0, 10, 10, hMain, (HMENU)203, hInst, NULL);
        SendMessageW(hPw1, WM_SETFONT, (WPARAM)ui_font(13, 0), 0); SendMessageW(hPw2, WM_SETFONT, (WPARAM)ui_font(13, 0), 0); SendMessageW(hUserName, WM_SETFONT, (WPARAM)ui_font(13, 0), 0);
    }
    if (show) {
        if (with_name) MoveWindow(hUserName, x, y - 34, 220, 24, TRUE);
        MoveWindow(hPw1, x, y, 220, 24, TRUE); MoveWindow(hPw2, x, y + 34, 220, 24, TRUE);
    }
    ShowWindow(hUserName, show && with_name ? SW_SHOW : SW_HIDE);
    ShowWindow(hPw1, show ? SW_SHOW : SW_HIDE); ShowWindow(hPw2, show ? SW_SHOW : SW_HIDE);
}
static void draw_accounts(int x, int *py, int w)
{
    int y = *py, form_y = -1, form_name = 0;
    WCHAR me[64] = L"";
    DWORD n = 64;
    GetUserNameW(me, &n);
    heading(x, &y, L"Users of this computer");
    for (int i = 0; i < nusers; i++) {
        int open = pw_user == i, h = open ? 176 : 72;
        card(x, y, w, h);
        cv_circle(&cv, x + 42.0f, y + 36.0f, 20, T.accent, 255);
        WCHAR ini[2] = { users[i].name[0], 0 };
        CharUpperW(ini);
        cv_text_in(&cv, ui_font(17, 1), x + 22, y + 24, 40, 24, ini, T.accent_text, DT_CENTER | DT_SINGLELINE);
        cv_text(&cv, ui_font(14, 1), x + 78, y + 17, users[i].name, T.text);
        WCHAR t[100];
        wsprintfW(t, L"%s%s%s", users[i].admin ? L"Administrator" : L"Standard user", !lstrcmpiW(users[i].name, me) ? L"  \x00B7  signed in" : L"", users[i].disabled ? L"  \x00B7  disabled" : L"");
        cv_text(&cv, ui_font(12, 0), x + 78, y + 39, t, T.dim);
        char nm[80];
        wsprintfA(nm, "password %s", u8(users[i].name));
        if (!open) button(x + w - 176, y + 20, 156, L"Change password", H_PW, i, nm, 0);
        else {
            cv_fill(&cv, x + 1, y + 72, w - 2, 1, T.border);
            cv_text(&cv, ui_font(13, 0), x + 20, y + 90, L"New password", T.dim);
            cv_text(&cv, ui_font(13, 0), x + 20, y + 124, L"Confirm password", T.dim);
            form_y = y + 86;
            button(x + w - 222, y + 124, 96, L"Save", H_PWSAVE, i, "password save", 1);
            button(x + w - 116, y + 124, 96, L"Cancel", H_PWCANCEL, 0, "password cancel", 0);
        }
        y += h + 12;
    }
    y += 12;
    heading(x, &y, L"Add a user");
    if (add_user) {
        card(x, y, w, 150);
        cv_text(&cv, ui_font(13, 0), x + 20, y + 22, L"User name", T.dim);
        cv_text(&cv, ui_font(13, 0), x + 20, y + 56, L"Password", T.dim);
        cv_text(&cv, ui_font(13, 0), x + 20, y + 90, L"Confirm password", T.dim);
        form_y = y + 52; form_name = 1;
        button(x + w - 222, y + 100, 96, L"Add", H_PWSAVE, -1, "user add", 1);
        button(x + w - 116, y + 100, 96, L"Cancel", H_PWCANCEL, 0, "user cancel", 0);
        y += 150 + 12;
    } else {
        card(x, y, w, 64);
        cv_text(&cv, ui_font(13, 0), x + 20, y + 22, L"Another person who uses this computer (a standard user)", T.text);
        button(x + w - 136, y + 16, 116, L"Add account", H_ADDUSER, 0, "user new", 0);
        y += 64 + 12;
    }
    if (acct_msg[0]) { cv_text(&cv, ui_font(13, 0), x + 4, y + 4, acct_msg, T.accent); y += 30; }
    pw_fields(form_y >= 0, x + 190, form_y, form_name);
    *py = y + 12;
}

/* ==== About =========================================================================== */
static void draw_about(int x, int *py, int w)
{
    int y = *py;
    WCHAR t[200], v[100];
    card(x, y, w, 96);
    ui_icon(&cv, IC_START, (float)(x + 24), (float)(y + 20), 56, 0, NULL);
    DWORD n = 100;
    if (!GetComputerNameW(v, &n)) lstrcpyW(v, L"PORTALS");
    cv_text(&cv, ui_font(20, 1), x + 100, y + 22, v, T.text);
    cv_text(&cv, ui_font(13, 0), x + 100, y + 54, L"Portals Core computer", T.dim);
    y += 96 + 24;
    heading(x, &y, L"Portals");
    card(x, y, w, 128);
    WCHAR pv[40] = L"", build[40] = L"", disp[40] = L"";
    const WCHAR *cvk = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    reg_get_sz(HKEY_LOCAL_MACHINE, cvk, L"PortalsVersion", pv, 40);
    reg_get_sz(HKEY_LOCAL_MACHINE, cvk, L"CurrentBuild", build, 40);
    reg_get_sz(HKEY_LOCAL_MACHINE, cvk, L"DisplayVersion", disp, 40);
    wsprintfW(t, L"Portals Core %s", pv[0] ? pv : L"");
    kv(x + 20, y + 16, w - 40, L"Edition", t);
    kv(x + 20, y + 40, w - 40, L"Kernel", L"Portals Core (own kernel, 64-bit, UEFI)");
    wsprintfW(t, L"Windows 11 %s (10.0.%s) for programs", disp, build);
    kv(x + 20, y + 64, w - 40, L"Windows compatibility", t);
    ULONGLONG up = GetTickCount64() / 1000;
    wsprintfW(t, L"%u h %02u min %02u s", (unsigned)(up / 3600), (unsigned)(up / 60 % 60), (unsigned)(up % 60));
    kv(x + 20, y + 88, w - 40, L"Running for", t);
    y += 128 + 24;
    heading(x, &y, L"Device");
    card(x, y, w, 128);
    int r[4];
    char brand[52] = "";
    __cpuid(r, 0x80000000);
    if ((unsigned)r[0] >= 0x80000004u) { for (int i = 0; i < 3; i++) { __cpuid(r, (int)(0x80000002u + (unsigned)i)); memcpy(brand + i * 16, r, 16); } brand[48] = 0; }
    const char *b = brand;
    while (*b == ' ') b++;
    MultiByteToWideChar(CP_UTF8, 0, *b ? b : "x86-64 processor", -1, t, 200);
    kv(x + 20, y + 16, w - 40, L"Processor", t);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    wsprintfW(t, L"%u logical processor%s", (unsigned)si.dwNumberOfProcessors, si.dwNumberOfProcessors == 1 ? L"" : L"s");
    kv(x + 20, y + 40, w - 40, L"Cores", t);
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    WCHAR a1[40], a2[40];
    ui_fmt_size(ms.ullTotalPhys, a1); ui_fmt_size(ms.ullAvailPhys, a2);
    wsprintfW(t, L"%s (%s free)", a1, a2);
    kv(x + 20, y + 64, w - 40, L"Installed memory", t);
    DISPLAY_DEVICEW dd;
    ZeroMemory(&dd, sizeof dd);
    dd.cb = sizeof dd;
    wsprintfW(t, L"%s, %d \x00D7 %d", EnumDisplayDevicesW(NULL, 0, &dd, 0) ? dd.DeviceString : L"Display", GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    kv(x + 20, y + 88, w - 40, L"Display", t);
    y += 128 + 24;
    /* what is plugged in, as the USB driver sees it (drivers/usb/usb.c, usb_publish): "where|name|what" */
    const WCHAR *uk = L"HARDWARE\\DEVICEMAP\\PORTALS USB";
    DWORD cnt = 0, cb = sizeof cnt;
    if (!RegGetValueW(HKEY_LOCAL_MACHINE, uk, L"Count", RRF_RT_REG_DWORD, NULL, &cnt, &cb) && cnt) {
        if (cnt > 40) cnt = 40;
        heading(x, &y, L"USB devices");
        card(x, y, w, (int)cnt * 44 + 16);
        for (DWORD i = 0; i < cnt; i++) {
            WCHAR nm[12], line[270] = L"", *name, *what;
            wsprintfW(nm, L"%u", (unsigned)i);
            reg_get_sz(HKEY_LOCAL_MACHINE, uk, nm, line, 270);
            for (name = line; *name && *name != '|'; name++) ;
            if (*name) *name++ = 0;
            for (what = name; *what && *what != '|'; what++) ;
            if (*what) *what++ = 0;
            kv(x + 20, y + 12 + (int)i * 44, w - 40, line, name);
            kv(x + 20, y + 30 + (int)i * 44, w - 40, L"", what);
        }
        y += (int)cnt * 44 + 16 + 24;
    }
    *py = y;
}

/* ==== the window ======================================================================= */
static void log_hits(void)
{
    POINT o = { 0, 0 };
    ClientToScreen(hMain, &o);
    ui_log("[settings] page %s\n", page == P_SYSTEM ? tab_id[sys_tab] : page_id[page]);
    for (int i = 0; i < nhits; i++)
        if (hits[i].r.bottom > 0 && hits[i].r.top < CH)
            ui_log("[settings] hit %s at %d,%d\n", hits[i].name, (int)(o.x + (hits[i].r.left + hits[i].r.right) / 2), (int)(o.y + (hits[i].r.top + hits[i].r.bottom) / 2));
}
static void draw(void)
{
    RECT rc;
    GetClientRect(hMain, &rc);
    CW = rc.right; CH = rc.bottom;
    cv_size(&cv, CW, CH);
    nhits = 0;
    cv_fill(&cv, 0, 0, CW, CH, T.bg);
    /* the content first (it scrolls under nothing: the navigation is drawn over its left edge) */
    int x = NAV_W + 32, w = CW - NAV_W - 64, y = 84 - scroll;
    if (w > 760) w = 760;
    cv_clip(&cv, NAV_W, 70, CW - NAV_W, CH - 70);
    if (page != P_ACCOUNTS && hPw1) pw_fields(0, 0, 0, 0);
    if (page != P_NETWORK && hFwName) fw_fields(0, 0, 0);
    switch (page) {
    case P_SYSTEM: {
        /* the parts of System as tabs */
        int tx = x;
        for (int i = 0; i < T_COUNT; i++) {
            char nm[32];
            int tw = 46 + cv_text_w(&cv, ui_font(13, sys_tab == i), tab_name[i]) + 18;
            wsprintfA(nm, "tab %s", tab_id[i]);
            hit(tx, y, tw, 36, H_TAB, i, nm);
            cv_round(&cv, (float)tx, (float)y, (float)tw, 36, 18, sys_tab == i ? T.sel : is_hot() ? T.hover : T.panel, 255);
            cv_round_line(&cv, (float)tx, (float)y, (float)tw, 36, 18, 1, sys_tab == i ? T.accent : T.border, 255);
            ui_icon(&cv, tab_icon[i], (float)(tx + 16), (float)(y + 9), 18, T.text, NULL);
            cv_text_in(&cv, ui_font(13, sys_tab == i), tx + 42, y, tw - 50, 36, tab_name[i], T.text, DT_VCENTER | DT_SINGLELINE);
            tx += tw + 10;
        }
        y += 36 + 24;
        if (sys_tab == T_DISPLAY) draw_display(x, &y, w); else if (sys_tab == T_SOUND) draw_sound(x, &y, w); else if (sys_tab == T_PADS) draw_pads(x, &y, w); else draw_power(x, &y, w);
        break;
    }
    case P_NETWORK: draw_network(x, &y, w); draw_firewall(x, &y, w); break;
    case P_PERSONAL: draw_personal(x, &y, w); break;
    case P_APPS: draw_apps(x, &y, w); break;
    case P_TIME: draw_time(x, &y, w); break;
    case P_ACCOUNTS: draw_accounts(x, &y, w); break;
    case P_ABOUT: draw_about(x, &y, w); break;
    }
    content_h = y + scroll;
    cv_unclip(&cv);
    for (int i = 0; i < nhits; i++) {                      /* what scrolled out of sight cannot be clicked */
        if (hits[i].r.top < 70) hits[i].r.top = 70;
        if (hits[i].r.bottom < hits[i].r.top) hits[i].r.bottom = hits[i].r.top;
    }
    cv_fill(&cv, NAV_W, 0, CW - NAV_W, 70, T.bg);
    cv_text(&cv, ui_font(24, 1), x, 24, page_name[page], T.text);
    if (content_h > CH) {
        int track = CH - 78, th = track * (CH - 70) / (content_h - 70);
        cv_round(&cv, (float)(CW - 9), (float)(74 + (track - th) * scroll / (content_h - CH)), 5, (float)th, 2.5f, T.dark ? 0x6B5A4C : 0xB9AA9B, 255);
    }
    /* navigation */
    cv_fill(&cv, 0, 0, NAV_W, CH, T.panel);
    cv_fill(&cv, NAV_W - 1, 0, 1, CH, T.border);
    WCHAR me[64] = L"User";
    DWORD n = 64;
    GetUserNameW(me, &n);
    cv_circle(&cv, 40, 42, 20, T.accent, 255);
    WCHAR ini[2] = { me[0], 0 };
    CharUpperW(ini);
    cv_text_in(&cv, ui_font(17, 1), 20, 30, 40, 24, ini, T.accent_text, DT_CENTER | DT_SINGLELINE);
    cv_text(&cv, ui_font(14, 1), 72, 24, me, T.text);
    cv_text(&cv, ui_font(12, 0), 72, 45, L"Local account", T.dim);
    for (int i = 0; i < P_COUNT; i++) {
        int ry = 84 + i * 48;
        char nm[40];
        wsprintfA(nm, "nav %s", page_id[i]);
        hit(10, ry, NAV_W - 20, 44, H_NAV, i, nm);
        if (page == i) { cv_round(&cv, 10, (float)ry, (float)(NAV_W - 20), 44, 6, T.sel, 255); cv_round(&cv, 10, (float)(ry + 13), 3, 18, 1.5f, T.accent, 255); }
        else if (is_hot()) cv_round(&cv, 10, (float)ry, (float)(NAV_W - 20), 44, 6, T.hover, 255);
        ui_icon(&cv, page_icon[i], 26, (float)(ry + 12), 20, T.text, NULL);
        cv_text(&cv, ui_font(13, page == i), 60, ry + 6, page_name[i], T.text);
        cv_text(&cv, ui_font(11, 0), 60, ry + 24, page_sub[i], T.dim);
    }
}
static int started;                                       /* the first page is up */
static void redraw(void) { InvalidateRect(hMain, NULL, FALSE); }
static void refresh_log(void) { draw(); redraw(); log_hits(); }
static void go_page(int p)
{
    page = p; scroll = 0; hot = -1; pw_user = -1; add_user = 0; acct_msg[0] = 0;
    KillTimer(hMain, 2);
    fw_adding = 0; fw_msg[0] = 0;
    if (p == P_SYSTEM) display_scan();
    if (p == P_APPS) { installed_scan(); assoc_scan(); SetTimer(hMain, 5, 1500, NULL); } else KillTimer(hMain, 5);
    if (p == P_ACCOUNTS) users_scan();
    if (p == P_ABOUT) {
        WCHAR pv[40] = L"";
        SYSTEM_INFO si;
        MEMORYSTATUSEX ms;
        int cr[4];
        char brand[52] = "";
        reg_get_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"PortalsVersion", pv, 40);
        GetSystemInfo(&si);
        ms.dwLength = sizeof ms;
        GlobalMemoryStatusEx(&ms);
        __cpuid(cr, 0x80000000);
        if ((unsigned)cr[0] >= 0x80000004u) { for (int i = 0; i < 3; i++) { __cpuid(cr, (int)(0x80000002u + (unsigned)i)); memcpy(brand + i * 16, cr, 16); } brand[48] = 0; }
        const char *b = brand;
        while (*b == ' ') b++;
        ui_log("[settings] about: Portals Core %s, %u processor%s, %u MB of memory, %s\n", pv[0] ? u8(pv) : "?", (unsigned)si.dwNumberOfProcessors, si.dwNumberOfProcessors == 1 ? "" : "s",
               (unsigned)(ms.ullTotalPhys >> 20), *b ? b : "x86-64 processor");
    }
    if (p == P_NETWORK) {
        static IP_ADAPTER_INFO ai[8];
        ULONG size = sizeof ai;
        typedef DWORD (WINAPI *gai_fn)(IP_ADAPTER_INFO *, ULONG *);
        HMODULE ip = LoadLibraryW(L"iphlpapi.dll");
        gai_fn gai = ip ? (gai_fn)(void *)GetProcAddress(ip, "GetAdaptersInfo") : NULL;
        int n = 0;
        if (gai && gai(ai, &size) == 0) for (IP_ADAPTER_INFO *a = ai; a; a = a->Next) n++;
        fw_read();
        char first[200] = "";
        if (n) { char nm[100]; lstrcpynA(nm, ai[0].Description, 100); for (char *q = nm; *q; q++) if (*q == ' ') *q = '_'; wsprintfA(first, ", first %s %s", nm, ai[0].IpAddressList.IpAddress.String); }
        ui_log("[settings] network: %d adapter%s%s; firewall %s, %u rules\n", n, n == 1 ? "" : "s", first, !fw_have ? "unavailable" : fw_hdr.enabled ? "on" : "off", fw_have ? (unsigned)fw_hdr.nrules : 0);
    }
    if (p == P_TIME) SetTimer(hMain, 2, 1000, NULL);       /* the clock ticks only while this page is shown */
    KillTimer(hMain, 3);
    KillTimer(hMain, 4);
    if (p == P_SYSTEM && sys_tab == T_SOUND) { snd_scan(); snd_log(); SetTimer(hMain, 4, 1000, NULL); }     /* devices that come and go */
    if (p == P_SYSTEM && sys_tab == T_PADS) SetTimer(hMain, 3, 30, NULL);     /* controllers are read only while they are shown */
    WCHAR t[80];
    wsprintfW(t, L"Settings - %s", p == P_SYSTEM ? tab_name[sys_tab] : page_name[p]);
    SetWindowTextW(hMain, t);
    refresh_log();
}
static void sound_log(void)
{
    int v, m, ev, em;
    ui_sound_get(&v, &m);
    if (ui_sound_endpoint(&ev, &em)) ui_log("[settings] sound: volume %d mute %d (audio endpoint: %d%% mute %d)\n", v, m, ev, em);
    else ui_log("[settings] sound: volume %d mute %d (no audio device)\n", v, m);
}
static void set_volume_at(int mx)
{
    int v, m;
    ui_sound_get(&v, &m);
    v = (mx - vol_x0) * 100 / (vol_x1 - vol_x0 > 0 ? vol_x1 - vol_x0 : 1);
    ui_sound_set(v, 0);
    redraw();
}
static void pending_end(int keep)
{
    KillTimer(hMain, 1);
    pending = 0;
    if (keep) set_mode(pend_w, pend_h, 1);                 /* CDS_UPDATEREGISTRY: the desktop starts in this mode next time */
    else set_mode(old_w, old_h, 0);
    display_scan();
    refresh_log();
}

static void on_click(Hit *h)
{
    switch (h->id) {
    case H_NAV: go_page(h->arg); return;
    case H_TAB: sys_tab = h->arg; go_page(P_SYSTEM); return;
    case H_FWON: {
        fw_read();
        int r = fw_have ? fw_enable(!fw_hdr.enabled) : -1;
        ui_log("[settings] firewall %s: %s\n", fw_hdr.enabled ? "off" : "on", r < 0 ? "refused" : "ok");
        if (r < 0) { if (elevate_offer(L"Turning the firewall on or off", "network")) return; lstrcpyW(fw_msg, L"Changing the firewall needs an administrator."); } else fw_msg[0] = 0;
        break;
    }
    case H_FWDEL: {
        char nm[32];
        if (!fw_have || h->arg >= (int)fw_hdr.nrules) break;
        lstrcpynA(nm, fw_rules[h->arg].name, 32);
        int r = fw_del(nm);
        ui_log("[settings] firewall rule %s removed: %s\n", nm, r < 0 ? "refused" : "ok");
        if (r < 0) { if (elevate_offer(L"Removing a firewall rule", "network")) return; lstrcpyW(fw_msg, L"Removing a rule needs an administrator."); } else fw_msg[0] = 0;
        break;
    }
    case H_FWNEW: fw_adding = 1; fw_msg[0] = 0; fw_act = 1; fw_proto = 6; draw(); SetWindowTextW(hFwName, L""); SetWindowTextW(hFwPort, L""); SetFocus(hFwName); break;
    case H_FWCANCEL: fw_adding = 0; SetFocus(hMain); break;
    case H_FWACT: fw_act = h->arg; break;
    case H_FWPROTO: fw_proto = h->arg; break;
    case H_FWADD: {
        WCHAR wn[40], wp[16];
        char name[40], port[16];
        GetWindowTextW(hFwName, wn, 32); GetWindowTextW(hFwPort, wp, 12);
        WideCharToMultiByte(CP_UTF8, 0, wn, -1, name, sizeof name, NULL, NULL);
        WideCharToMultiByte(CP_UTF8, 0, wp, -1, port, sizeof port, NULL, NULL);
        int bad = !name[0];
        for (char *q = name; *q; q++) if (*q == ' ') *q = '_';
        if (!port[0]) lstrcpyA(port, "any");
        for (char *q = port; *q; q++) if (!((*q >= '0' && *q <= '9') || *q == '-') && lstrcmpiA(port, "any")) bad = 1;
        if (bad) { lstrcpyW(fw_msg, L"Give the rule a name, and a port number, a range like 8000-8010, or any."); break; }
        int r = fw_set(name, fw_act == 2 ? "block" : "allow", fw_proto == 6 ? "tcp" : fw_proto == 17 ? "udp" : "any", port, NULL);
        ui_log("[settings] firewall rule %s %s %s %s: %s\n", name, fw_act == 2 ? "block" : "allow", fw_proto == 6 ? "tcp" : fw_proto == 17 ? "udp" : "any", port, r < 0 ? "refused" : "ok");
        if (r < 0) { if (elevate_offer(L"Adding a firewall rule", "network")) return; lstrcpyW(fw_msg, L"The rule could not be added (adding rules needs an administrator)."); }
        else { fw_msg[0] = 0; fw_adding = 0; SetFocus(hMain); }
        break;
    }
    case H_CLOCK24:
        reg_set_sz(HKEY_CURRENT_USER, INTL_KEY, L"iTime", T.clock24 ? L"0" : L"1");
        reg_set_sz(HKEY_CURRENT_USER, INTL_KEY, L"sTimeFormat", T.clock24 ? L"h:mm:ss tt" : L"HH:mm:ss");
        reg_set_sz(HKEY_CURRENT_USER, INTL_KEY, L"sShortTime", T.clock24 ? L"h:mm tt" : L"HH:mm");
        theme_load();
        ui_log("[settings] clock: %s\n", T.clock24 ? "24-hour" : "12-hour");
        notify_all();
        break;
    case H_DATEFMT: {
        static const WCHAR *fm[3] = { L"yyyy-MM-dd", L"dd/MM/yyyy", L"M/d/yyyy" };
        reg_set_sz(HKEY_CURRENT_USER, INTL_KEY, L"sShortDate", fm[h->arg]);
        theme_load();
        ui_log("[settings] date format %d\n", h->arg);
        notify_all();
        break;
    }
    case H_UNINST: if (h->arg < napps) app_remove(&apps[h->arg]); return;
    case H_APPSET: {
        Assoc *a = &assoc[h->arg];
        WCHAR file[MAX_PATH] = L"", key[200], cmd[MAX_PATH + 16];
        OPENFILENAMEW of;
        ZeroMemory(&of, sizeof of);
        of.lStructSize = sizeof of; of.hwndOwner = hMain; of.lpstrFile = file; of.nMaxFile = MAX_PATH;
        of.lpstrFilter = L"Programs (*.exe)\0*.exe\0"; of.lpstrInitialDir = L"C:\\PORTALS\\APPS";
        of.lpstrTitle = L"Choose a program"; of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&of) || !file[0]) break;
        if (!a->progid[0]) {                               /* a file type nobody registered yet */
            wsprintfW(a->progid, L"Portals%sfile", a->ext);
            for (WCHAR *q = a->progid; *q; q++) if (*q == L'.') *q = L'_';
            wsprintfW(key, L"Software\\Classes\\%s", a->ext);
            reg_set_sz(HKEY_CURRENT_USER, key, NULL, a->progid);
        }
        wsprintfW(key, L"Software\\Classes\\%s\\shell\\open\\command", a->progid);
        wsprintfW(cmd, L"\"%s\" \"%%1\"", file);
        reg_set_sz(HKEY_CURRENT_USER, key, NULL, cmd);
        ui_log("[settings] apps: %s opens with %s\n", u8(a->ext), u8(file));
        assoc_scan();
        break;
    }
    case H_APPRESET:
        for (int i = 0; i < nassoc; i++) {
            WCHAR key[200];
            if (!assoc[i].progid[0]) continue;
            wsprintfW(key, L"Software\\Classes\\%s", assoc[i].progid);
            RegDeleteTreeW(HKEY_CURRENT_USER, key);
            if (!wcsncmp(assoc[i].progid, L"Portals_", 8)) { wsprintfW(key, L"Software\\Classes\\%s", assoc[i].ext); RegDeleteTreeW(HKEY_CURRENT_USER, key); }
        }
        ui_log("[settings] apps: defaults restored\n");
        assoc_scan();
        break;
    case H_MODE:
        if (modes[h->arg].w == cur_w && modes[h->arg].h == cur_h) return;
        if (pending) { KillTimer(hMain, 1); pending = 0; } else { old_w = cur_w; old_h = cur_h; }
        pend_w = modes[h->arg].w; pend_h = modes[h->arg].h;
        if (set_mode(pend_w, pend_h, 0)) { pending = 1; pend_left = 15; SetTimer(hMain, 1, 1000, NULL); }
        display_scan();
        break;
    case H_KEEP: pending_end(1); return;
    case H_REVERT: pending_end(0); return;
    case H_MUTE: { int v, m; ui_sound_get(&v, &m); ui_sound_set(v, !m); sound_log(); notify_all(); break; }
    case H_SNDOUT: case H_SNDIN: {
        sndset_fn f = (sndset_fn)(void *)snd_proc("PortalsSetDefaultSound");
        int ok = f && f(h->id == H_SNDIN, (unsigned)h->arg);
        ui_log("[settings] default sound %s %d: %s\n", h->id == H_SNDIN ? "input" : "output", h->arg, ok ? "ok" : "refused");
        break;
    }
    case H_RUMBLE: pads_rumble(h->arg); return;
    case H_BEEP: MessageBeep(MB_OK); Beep(880, 200); break;
    case H_RENEW: {
        typedef DWORD (WINAPI *rn_fn)(void *);
        HMODULE ip = LoadLibraryW(L"iphlpapi.dll");
        rn_fn f = ip ? (rn_fn)(void *)GetProcAddress(ip, "IpRenewAddress") : NULL;
        struct { ULONG Index; WCHAR Name[128]; } map;
        ZeroMemory(&map, sizeof map);
        map.Index = (ULONG)h->arg;
        DWORD e = f ? f(&map) : 50;
        ui_log("[settings] network: renew DHCP on interface %d: %s\n", h->arg, e ? "failed" : "asked");
        break;
    }
    case H_WALLMODE: reg_set_dw(HKEY_CURRENT_USER, THEME_KEY, L"WallpaperMode", (DWORD)h->arg); ui_log("[settings] wallpaper mode %d\n", h->arg); notify_all(); break;
    case H_WALLCOL:
        reg_set_dw(HKEY_CURRENT_USER, THEME_KEY, L"WallpaperColor", wallcols[h->arg]);
        reg_set_dw(HKEY_CURRENT_USER, THEME_KEY, L"WallpaperMode", 1);
        ui_log("[settings] wallpaper colour %06X\n", wallcols[h->arg]);
        notify_all();
        break;
    case H_BROWSE: {
        WCHAR file[300] = L"";
        OPENFILENAMEW of;
        ZeroMemory(&of, sizeof of);
        of.lStructSize = sizeof of; of.hwndOwner = hMain; of.lpstrFile = file; of.nMaxFile = 300;
        of.lpstrFilter = L"Pictures (*.bmp;*.jpg;*.jpeg)\0*.bmp;*.jpg;*.jpeg\0All files\0*.*\0";
        of.lpstrTitle = L"Choose a picture"; of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        if (GetOpenFileNameW(&of) && file[0]) {
            reg_set_sz(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"Wallpaper", file);
            reg_set_dw(HKEY_CURRENT_USER, THEME_KEY, L"WallpaperMode", 2);
            SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, file, SPIF_UPDATEINIFILE);
            ui_log("[settings] wallpaper picture %s\n", u8(file));
            notify_all();
        }
        break;
    }
    case H_ACCENT:
        reg_set_dw(HKEY_CURRENT_USER, THEME_KEY, L"Accent", accents[h->arg]);
        theme_load();
        ui_log("[settings] accent colour %06X\n", accents[h->arg]);
        notify_all();
        break;
    case H_DARK:
        reg_set_dw(HKEY_CURRENT_USER, THEME_KEY, L"Dark", (DWORD)h->arg);
        theme_load();
        ui_log("[settings] mode %s\n", h->arg ? "dark" : "light");
        notify_all();
        break;
    case H_TZ: {
        DYNAMIC_TIME_ZONE_INFORMATION tz;
        ZeroMemory(&tz, sizeof tz);
        BOOL ok = EnumDynamicTimeZoneInformation((DWORD)h->arg, &tz) == 0 && SetDynamicTimeZoneInformation(&tz);
        ui_log("[settings] time zone bias %d: %s (%s)\n", (int)tz.Bias, ok ? "ok" : "refused", u8(tz.TimeZoneKeyName));
        list_open = 0;
        notify_all();
        break;
    }
    case H_SYNC: case H_SYNCNOW: case H_RTC: {
        NtpInfo ni;
        ZeroMemory(&ni, sizeof ni);
        clock_op(3, (ULONGLONG)(ULONG_PTR)&ni);
        if (!IsUserAnAdmin()) { if (elevate_offer(L"Changing the clock", "time")) return; break; }
        if (h->id == H_RTC) { int local = clock_op(2, clock_op(2, 0) == 1 ? 2 : 1) == 1; ui_log("[settings] board clock: %s\n", local ? "local time" : "UTC"); }
        else if (h->id == H_SYNCNOW) { clock_op(5, 0); ui_log("[settings] time: synchronise now\n"); }
        else { ULONGLONG e = clock_op(4, !ni.enabled); ui_log("[settings] time synchronisation %s: %u\n", ni.enabled ? "off" : "on", (unsigned)e); }
        break;
    }
    case H_LIST: list_open = list_open == h->arg ? 0 : h->arg; break;
    case H_REGION: {
        BOOL ok = set_region && set_region(regions[h->arg].name);
        ui_log("[settings] region %s: %s\n", u8(regions[h->arg].name), ok ? "ok" : "refused");
        list_open = 0;
        SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"intl", SMTO_ABORTIFHUNG, 200, NULL);
        theme_load();
        notify_all();
        break;
    }
    case H_KBUSE: case H_KBDEL: case H_KBADD: {
        DWORD l[8];
        int n = 0;
        if (h->id == H_KBADD) for (int i = 0; i < n_my_kb; i++) if (my_kb[i] == kb_all[h->arg].klid) return;
        if (h->id == H_KBUSE) l[n++] = my_kb[h->arg];
        for (int i = 0; i < n_my_kb && n < 8; i++) if (i != h->arg || h->id == H_KBADD) l[n++] = my_kb[i];
        if (h->id == H_KBADD && n < 8) { l[n++] = kb_all[h->arg].klid; list_open = 0; }
        DWORD e = kb_set ? kb_set(l, (UINT)n) : 1;
        ui_log("[settings] keyboards: %d, first %08X: %u\n", n, (unsigned)l[0], (unsigned)e);
        break;
    }
    case H_TIMEADJ: {
        SYSTEMTIME st;
        FILETIME ft;
        GetSystemTime(&st);
        SystemTimeToFileTime(&st, &ft);
        ULONGLONG v = ((ULONGLONG)ft.dwHighDateTime << 32 | ft.dwLowDateTime) + (LONGLONG)h->arg * 600000000ll;
        ft.dwLowDateTime = (DWORD)v; ft.dwHighDateTime = (DWORD)(v >> 32);
        FileTimeToSystemTime(&ft, &st);
        if (!SetSystemTime(&st)) MessageBoxW(hMain, L"Changing the clock needs an administrator.", L"Time", MB_OK | MB_ICONINFORMATION);
        else { ui_log("[settings] clock adjusted by %d minutes\n", h->arg); notify_all(); }
        break;
    }
    case H_LID: lid_action(h->arg); reg_set_dw(HKEY_CURRENT_USER, L"Software\\Portals\\Power", L"LidAction", (DWORD)h->arg); ui_log("[settings] lid action %d\n", h->arg); notify_all(); break;
    case H_SLEEP: ui_log("[settings] power: sleep\n"); SetSuspendState(FALSE, FALSE, FALSE); break;
    case H_RESTART: if (MessageBoxW(hMain, L"Restart the computer now?", L"Power", MB_YESNO | MB_ICONQUESTION) == IDYES) ui_power(1); break;
    case H_SHUTDOWN: if (MessageBoxW(hMain, L"Shut the computer down now?", L"Power", MB_YESNO | MB_ICONQUESTION) == IDYES) ui_power(0); break;
    case H_PW: pw_user = h->arg; add_user = 0; acct_msg[0] = 0; draw(); SetWindowTextW(hPw1, L""); SetWindowTextW(hPw2, L""); SetFocus(hPw1); break;
    case H_ADDUSER: add_user = 1; pw_user = -1; acct_msg[0] = 0; draw(); SetWindowTextW(hPw1, L""); SetWindowTextW(hPw2, L""); SetWindowTextW(hUserName, L""); SetFocus(hUserName); break;
    case H_PWCANCEL: pw_user = -1; add_user = 0; SetFocus(hMain); break;
    case H_PWSAVE: {
        WCHAR a[64], b[64], name[64];
        GetWindowTextW(hPw1, a, 64); GetWindowTextW(hPw2, b, 64); GetWindowTextW(hUserName, name, 64);
        if (lstrcmpW(a, b)) { lstrcpyW(acct_msg, L"The two passwords are not the same."); break; }
        DWORD e;
        if (h->arg < 0) {
            USER_INFO_1 ui;
            ZeroMemory(&ui, sizeof ui);
            ui.usri1_name = name; ui.usri1_password = a; ui.usri1_priv = USER_PRIV_USER; ui.usri1_flags = UF_SCRIPT | UF_NORMAL_ACCOUNT;
            e = name[0] ? NetUserAdd(NULL, 1, (LPBYTE)&ui, NULL) : 87;
            if (!e) wsprintfW(acct_msg, L"The account '%s' was added.", name);
            else if (e == 5) lstrcpyW(acct_msg, L"Adding an account needs an administrator (run Settings elevated).");
            else wsprintfW(acct_msg, L"The account could not be added (error %u).", (unsigned)e);
            ui_log("[settings] accounts: add %s: %u\n", u8(name), (unsigned)e);
            if (e == 5) { SecureZeroMemory(a, sizeof a); SecureZeroMemory(b, sizeof b); if (elevate_offer(L"Adding an account", "accounts")) return; }
        } else {
            USER_INFO_1003 pi = { a };
            e = NetUserSetInfo(NULL, users[h->arg].name, 1003, (LPBYTE)&pi, NULL);
            if (!e) wsprintfW(acct_msg, L"The password of '%s' was changed.", users[h->arg].name);
            else if (e == 5) lstrcpyW(acct_msg, L"Changing this password needs an administrator (run Settings elevated).");
            else wsprintfW(acct_msg, L"The password could not be changed (error %u).", (unsigned)e);
            ui_log("[settings] accounts: password of %s: %u\n", u8(users[h->arg].name), (unsigned)e);
            if (e == 5) { SecureZeroMemory(a, sizeof a); SecureZeroMemory(b, sizeof b); if (elevate_offer(L"Changing another user's password", "accounts")) return; }
        }
        SecureZeroMemory(a, sizeof a); SecureZeroMemory(b, sizeof b);
        SetWindowTextW(hPw1, L""); SetWindowTextW(hPw2, L"");
        if (!e) { pw_user = -1; add_user = 0; users_scan(); SetFocus(hMain); }
        break;
    }
    }
    refresh_log();
}

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: redraw(); return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        draw();
        cv_show_wnd(&cv, dc, h);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT: ui_edit_colors((HDC)w); return (LRESULT)ui_edit_brush();
    case WM_MOUSEMOVE: case 0x02A3: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l), nh = -1;
        if (drag_id == H_VOL) { set_volume_at(x); return 0; }
        if (m == WM_MOUSEMOVE) for (int i = nhits - 1; i >= 0; i--) if (pt_in(x, y, &hits[i].r)) { nh = i; break; }
        if (nh != hot) { hot = nh; redraw(); }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        for (int i = nhits - 1; i >= 0; i--) if (pt_in(x, y, &hits[i].r) && hits[i].id == H_VOL) { drag_id = H_VOL; SetCapture(h); set_volume_at(x); }
        return 0;
    }
    case WM_LBUTTONUP: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        if (drag_id == H_VOL) { drag_id = 0; ReleaseCapture(); sound_log(); notify_all(); return 0; }
        for (int i = nhits - 1; i >= 0; i--) if (pt_in(x, y, &hits[i].r)) { Hit c = hits[i]; on_click(&c); return 0; }
        return 0;
    }
    case WM_MOUSEWHEEL:
    case WM_KEYDOWN: {                                         /* all of it can be read without a mouse */
        int by;
        if (m == WM_MOUSEWHEEL) by = -(short)HIWORD(w) / 120 * 60;
        else if (w == VK_TAB && GetKeyState(VK_CONTROL) < 0) { go_page((page + (GetKeyState(VK_SHIFT) < 0 ? P_COUNT - 1 : 1)) % P_COUNT); refresh_log(); return 0; }
        else by = w == VK_UP ? -60 : w == VK_DOWN ? 60 : w == VK_PRIOR ? 150 - CH : w == VK_NEXT ? CH - 150 : w == VK_HOME ? -100000 : w == VK_END ? 100000 : 0;
        if (!by) break;
        scroll += by;
        if (scroll > content_h - CH) scroll = content_h - CH;
        if (scroll < 0) scroll = 0;
        refresh_log();
        return 0;
    }
    case WM_TIMER:
        if (w == 1) { if (--pend_left <= 0) pending_end(0); else redraw(); }
        else if (w == 2) redraw();
        else if (w == 3) pads_tick();
        else if (w == 5) installed_tick();
        else if (w == 4 && snd_scan()) { snd_log(); refresh_log(); }
        return 0;
    case WM_DISPLAYCHANGE: display_scan(); redraw(); return 0;
    case WM_ACTIVATE: if (LOWORD(w) != WA_INACTIVE && hMain && started) refresh_log(); break;   /* (the window may have moved; other programs may have changed things) */
    case WM_SETTINGCHANGE: theme_load(); redraw(); return 0;
    case WM_POWERBROADCAST: redraw(); return TRUE;
    case WM_GETMINMAXINFO: ((MINMAXINFO *)l)->ptMinTrackSize.x = 760; ((MINMAXINFO *)l)->ptMinTrackSize.y = 480; return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show)
{
    (void)prev; (void)show;
    hInst = inst;
    theme_load();
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = MainProc; wc.hInstance = inst; wc.lpszClassName = L"PortalsSettings";
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN), ww = sw < 1100 ? sw - 60 : 1040, wh = sh < 800 ? sh - 110 : 700;
    cv_size(&cv, 8, 8);
    hMain = CreateWindowExW(0, L"PortalsSettings", L"Settings", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, (sw - ww) / 2, (sh - 48 - wh) / 2 > 0 ? (sh - 48 - wh) / 2 : 0, ww, wh, NULL, NULL, inst, NULL);
    int p = P_SYSTEM;
    for (int i = 0; i < P_COUNT; i++) if (cmdl && !lstrcmpiA(cmdl, page_id[i])) p = i;
    for (int i = 0; i < T_COUNT; i++) if (cmdl && !lstrcmpiA(cmdl, tab_id[i])) { p = P_SYSTEM; sys_tab = i; }
    ShowWindow(hMain, SW_SHOW);
    RECT wr;
    GetWindowRect(hMain, &wr);
    ui_log("[settings] window %p at %d,%d size %dx%d%s\n", hMain, (int)wr.left, (int)wr.top, (int)(wr.right - wr.left), (int)(wr.bottom - wr.top), IsUserAnAdmin() ? " (elevated)" : "");
    go_page(p);
    started = 1;
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && hFwName && (msg.hwnd == hFwName || msg.hwnd == hFwPort)) {
            if (msg.wParam == VK_TAB) { SetFocus(msg.hwnd == hFwName ? hFwPort : hFwName); continue; }
            if (msg.wParam == VK_RETURN) { Hit c = { { 0, 0, 0, 0 }, H_FWADD, 0, "" }; on_click(&c); continue; }
            if (msg.wParam == VK_ESCAPE) { Hit c = { { 0, 0, 0, 0 }, H_FWCANCEL, 0, "" }; on_click(&c); continue; }
        }
        if (msg.message == WM_KEYDOWN && (msg.hwnd == hPw1 || msg.hwnd == hPw2 || msg.hwnd == hUserName)) {
            if (msg.wParam == VK_TAB) { SetFocus(msg.hwnd == hUserName ? hPw1 : msg.hwnd == hPw1 ? hPw2 : (add_user ? hUserName : hPw1)); continue; }
            if (msg.wParam == VK_RETURN) { Hit c = { { 0, 0, 0, 0 }, H_PWSAVE, add_user ? -1 : pw_user, "" }; on_click(&c); continue; }
            if (msg.wParam == VK_ESCAPE) { Hit c = { { 0, 0, 0, 0 }, H_PWCANCEL, 0, "" }; on_click(&c); continue; }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
