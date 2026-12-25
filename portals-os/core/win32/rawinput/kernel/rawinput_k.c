/*
 * rawinput_k.c - what the kernel's raw input (drivers/input/gamepad_sys.c)
 * needs from the window manager: who is in the foreground, and telling every
 * program that a device came or went (WM_DEVICECHANGE, DBT_DEVNODES_CHANGED).
 */
#include "../../gui/kernel/gui.h"

extern wnd *g_active;
void wm_kick(void);
u32  rawin_foreground_pid(void);
void rawin_devices_changed(void);

u32 rawin_foreground_pid(void)                       /* thread context */
{
    W32_LOCK();
    u32 pid = g_active ? g_active->pid : 0;
    W32_UNLOCK();
    return pid;
}
void rawin_devices_changed(void)
{
    W32_LOCK();
    for (wnd *w = g_ztop; w; w = w->znext)
        if (!w->parent && w->tid) queue_post(w->tid, w->hwnd, 0x0219 /* WM_DEVICECHANGE */, 7, 0, 0);
    W32_UNLOCK();
}
