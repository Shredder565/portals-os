/*
 * ui.h - what the Portals shell programs (explorer, files, settings, taskmgr,
 * console) share: a back buffer they draw into (a 32-bit DIB section), our own
 * anti-aliased shapes (rounded rectangles, circles, lines: signed distances,
 * no GDI+), text through GDI (the system's TrueType faces), the icons (drawn
 * from shapes at any size) and the theme (accent colour, dark or light brown,
 * kept in the registry under HKCU\Software\Portals\Theme and changed by
 * Settings; WM_SETTINGCHANGE tells every program to read it again).
 *
 * Plain Win32 (user32, gdi32, advapi32); nothing else.
 */
#ifndef PORTALS_SHELL_UI_H
#define PORTALS_SHELL_UI_H

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

typedef unsigned int u32;                    /* a pixel: 0x00RRGGBB */

typedef struct { HDC dc; HBITMAP bmp; HGDIOBJ old; u32 *px; int w, h; RECT clip; } Canvas;
int   cv_size(Canvas *c, int w, int h);     /* (re)create for this size; 1 if it changed */
void  cv_free(Canvas *c);
void  cv_clip(Canvas *c, int x, int y, int w, int h);     /* shapes and text stay inside */
void  cv_unclip(Canvas *c);
void  cv_show(Canvas *c, HDC dst, int x, int y);          /* copy to a window DC */
void  cv_show_wnd(Canvas *c, HDC dst, HWND h);            /* copy to the window, around its visible child windows */
void  cv_fill(Canvas *c, int x, int y, int w, int h, u32 col);
void  cv_fill_a(Canvas *c, int x, int y, int w, int h, u32 col, int a);        /* a: 0..255 */
void  cv_vgrad(Canvas *c, int x, int y, int w, int h, u32 top, u32 bottom);
void  cv_round(Canvas *c, float x, float y, float w, float h, float r, u32 col, int a);
void  cv_round_line(Canvas *c, float x, float y, float w, float h, float r, float th, u32 col, int a);   /* outline, th thick */
void  cv_circle(Canvas *c, float cx, float cy, float r, u32 col, int a);
void  cv_ring(Canvas *c, float cx, float cy, float r, float th, u32 col, int a);
void  cv_arc(Canvas *c, float cx, float cy, float r, float th, float a0, float a1, u32 col, int a);      /* degrees, clockwise from 12 o'clock */
void  cv_line(Canvas *c, float x0, float y0, float x1, float y1, float th, u32 col, int a);
void  cv_tri(Canvas *c, float x0, float y0, float x1, float y1, float x2, float y2, u32 col, int a);
void  cv_text(Canvas *c, HFONT f, int x, int y, const WCHAR *t, u32 col);
void  cv_text_in(Canvas *c, HFONT f, int x, int y, int w, int h, const WCHAR *t, u32 col, UINT dt);     /* DrawText flags */
int   cv_text_w(Canvas *c, HFONT f, const WCHAR *t);
u32   mix(u32 a, u32 b, int t);             /* t = 0: a ... 255: b */

HFONT ui_font(int px, int bold);            /* the UI face (Segoe UI -> the system sans), cached */
HFONT ui_mono(int px);                      /* the monospace face */

/* ---- theme ------------------------------------------------------------- */
typedef struct {
    int dark;
    int clock24, datefmt;                    /* region: 24-hour clock; dates 0 yyyy-MM-dd, 1 dd/MM/yyyy, 2 M/d/yyyy (HKCU\Control Panel\International) */
    u32 accent, accent_hi, accent_text;
    u32 bg, panel, panel2, border, text, dim, hover, press, sel;       /* program windows */
    u32 bar, bar_text, bar_dim, bar_hover, bar_border, flyout, flyout2; /* taskbar and its flyouts (always dark brown) */
    u32 wall_top, wall_bottom;
} Theme;
extern Theme T;
void  theme_load(void);
#define THEME_KEY L"Software\\Portals\\Theme"
int   reg_get_dw(HKEY root, const WCHAR *key, const WCHAR *name, DWORD *v);
void  reg_set_dw(HKEY root, const WCHAR *key, const WCHAR *name, DWORD v);
int   reg_get_sz(HKEY root, const WCHAR *key, const WCHAR *name, WCHAR *out, int cch);
void  reg_set_sz(HKEY root, const WCHAR *key, const WCHAR *name, const WCHAR *v);
void  ui_broadcast_setting(const WCHAR *what);          /* WM_SETTINGCHANGE to every top-level window */
void  ui_round_window(HWND h);              /* DWM: rounded corners and a shadow for a borderless window */
void  ui_log(const char *fmt, ...);         /* a line in the kernel log / serial port (tests read them) */

/* ---- icons --------------------------------------------------------------- */
enum { IC_NONE, IC_START, IC_FOLDER, IC_FILE, IC_TEXT, IC_IMAGE, IC_APP, IC_DRIVE, IC_PC, IC_RECYCLE, IC_SETTINGS, IC_TERMINAL,
       IC_TASKMGR, IC_FILES, IC_SEARCH, IC_POWER, IC_USER, IC_NETWORK, IC_NONET, IC_VOLUME, IC_MUTE, IC_BATTERY, IC_BACK, IC_FORWARD,
       IC_UP, IC_REFRESH, IC_NEWFOLDER, IC_CUT, IC_COPY, IC_PASTE, IC_DELETE, IC_RENAME, IC_HOME, IC_DESKTOP, IC_DOCUMENTS,
       IC_DOWNLOADS, IC_DISPLAY, IC_SOUND, IC_PALETTE, IC_CLOCK, IC_INFO, IC_ACCOUNTS, IC_CHEVRON, IC_CLOSE, IC_LIST, IC_GRID,
       IC_SORT, IC_RUN, IC_SLEEP, IC_RESTART, IC_SHUTDOWN, IC_PLUG, IC_CHECK, IC_PROPS, IC_SYSTEM, IC_CHART, IC_CHEVRON_UP, IC_WIFI,
       IC_MUSIC, IC_VIDEO, IC_ARCHIVE, IC_DLL, IC_ENDTASK, IC_NOTEPAD, IC_RUNAPP, IC_SHIELD, IC_APPGRID, IC_GEAR, IC_USERADD, IC_DIMENSIONS };
/* glyph icons take the colour col; the coloured ones (folder, file, app tiles...) ignore it.
 * label: for IC_APP, the name whose first letter and colour make the tile. */
void  ui_icon(Canvas *c, int id, float x, float y, float size, u32 col, const WCHAR *label);
int   ui_icon_for_exe(const WCHAR *exe_name);           /* explorer.exe -> IC_FILES ...; IC_APP if unknown */
int   ui_icon_for_file(const WCHAR *name, DWORD attr);  /* by extension */

/* ---- what the shell programs agree on ----------------------------------------- */
#define RECYCLE_NAME L"Recycle Bin"            /* explorer.exe "Recycle Bin": what the volumes' $Recycle.Bin folders hold */
#define SHELL_KEY   L"Software\\Portals\\Shell"
void  ui_app_title(const WCHAR *exe, WCHAR *out, int cch);     /* explorer.exe -> "Files", gmines.exe -> "Gmines" */
int   ui_exe_is_gui(const WCHAR *path);         /* the PE header's subsystem: 1 windows, 0 console, -1 not a program */
int   ui_find_program(const WCHAR *name, WCHAR *path);   /* "notepad" -> C:\\PORTALS\\APPS\\notepad.exe; 1 if it is a program */
void  ui_open_path(HWND owner, const WCHAR *path);             /* a folder in Files, a program, or a document by its file type */

/* ---- sound.c: the master volume (audio endpoint + registry) -------------------- */
int   ui_sound_device(void);                    /* 1 if there is an audio output */
void  ui_sound_get(int *pct, int *mute);        /* the saved volume 0..100 and mute */
void  ui_sound_set(int pct, int mute);          /* set the endpoint's master volume and save it */
int   ui_sound_endpoint(int *pct, int *mute);   /* read the endpoint back (IAudioEndpointVolume); 0 = no device */

/* ---- small helpers -------------------------------------------------------- */
int   pt_in(int x, int y, const RECT *r);
void  ui_fmt_size(unsigned long long bytes, WCHAR *out);        /* "1.4 MB" */
void  ui_fmt_time(const FILETIME *ft, WCHAR *out, int with_time);   /* "2026-12-22 14:05" (the user's formats) */
void  ui_fmt_clock(const SYSTEMTIME *st, WCHAR *out, int seconds);  /* "14:05" or "2:05 PM" */
void  ui_fmt_date(const SYSTEMTIME *st, WCHAR *out);                /* "2026-12-22", "22/12/2026" or "12/22/2026" */
#define INTL_KEY L"Control Panel\\International"
int   ui_run(const WCHAR *cmdline);         /* CreateProcess; 1 if started */
int   ui_power(int restart);                /* shut down (0) or restart (1): SeShutdownPrivilege enabled, ExitWindowsEx */
void  ui_edit_colors(HDC dc);               /* in WM_CTLCOLOREDIT: the theme's colours */
HBRUSH ui_edit_brush(void);

#endif
