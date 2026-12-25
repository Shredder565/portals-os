/* rawin.h - between rawinput.c (user32), hidp.c (hid.dll) and win32/dinput. */
#ifndef PORTALS_RAWIN_H
#define PORTALS_RAWIN_H
#include "../../xinput/gamepad_abi.h"
unsigned int hidp_preparsed_size(void);
int  hidp_preparse(const unsigned char *rdesc, int len, void *out);       /* 1 ok */
int  rawin_pad_info(unsigned int id, pad_info *inf);
void rawin_pad_path(const pad_info *i, char *o, int n);                   /* "\\?\HID#VID_..&PID_..#..." */
#endif
