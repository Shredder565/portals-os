/*
 * gamepad.h - game controllers: one normalised state for every kind, whatever
 * protocol the device speaks.
 *
 *   USB HID pads and joysticks (drivers/usb/hid.c)   --hid report-->  pad_hid_report
 *     generic ones from their report descriptor, DualShock 4 / DualSense by their fixed USB report
 *   Xbox 360 (wired, wireless receiver) and Xbox One / Series pads (drivers/usb/xpad.c: vendor-
 *     specific interfaces)                           --packet----->   pad_x360_report / pad_gip_report
 *                                                                         |
 *            pad_state: DirectInput view (axes 0..65535, buttons, hats) + XInput view (when the layout is known)
 *                                                                         |
 *   gamepad_sys.c: the list of pads, XInput slots, the record of raw input; system call GAMEPAD_SYS
 *     --> win32/xinput, win32/dinput, winmm's joyGetPosEx, win32/rawinput, Settings > Controllers
 *
 * gamepad.c uses nothing of the kernel: tests/usb/host compiles it with the tests. Everything a device sends
 * is hostile: lengths are checked before every read, and values are clamped.
 *
 * Protocol sources (public descriptions only): the Xbox 360 report layout (free60 wiki, Linux Documentation/
 * input/devices/xpad.rst), GIP (Microsoft's published [MS-GIPUSB]), DualShock 4 / DualSense (the PS4/PS5 pages of
 * the "game controller collective" and psdevwiki), HID usage tables 1.12.
 */
#ifndef PORTALS_GAMEPAD_H
#define PORTALS_GAMEPAD_H
#include "hidparse.h"
#include "../../win32/xinput/gamepad_abi.h"

#ifdef GAMEPAD_IMPL
#define PAD_API
#else
#define PAD_API __attribute__((weak))       /* the USB folder must link without drivers/input */
#endif

typedef struct pad_map {                     /* where a HID pad keeps its things (made once from the descriptor) */
    int  kind;                               /* PAD_KIND_* */
    int  ids, nbtn, npov, naxes;
    u32  axis_mask;                          /* bit n: axis n (PAD_AX_*) exists */
    hid_field ax[8], btn[32], pov[4];
} pad_map;

PAD_API int  pad_map_init(pad_map *m, const hid_desc *d, u16 vid, u16 pid);    /* 0: it is a pad or joystick we can use */
PAD_API int  pad_hid_report(const pad_map *m, const u8 *data, int len, pad_state *st);   /* 1: st was updated */
PAD_API void pad_neutral(pad_state *st);
/* Xbox 360: 20-byte input report. 1: updated. Wireless receiver: also *present = 0 / 1 when a pad left or came (else -1). */
PAD_API int  pad_x360_report(const u8 *d, int len, pad_state *st);
PAD_API int  pad_x360w_report(const u8 *d, int len, pad_state *st, int *present);
/* Xbox One and later (GIP). 1: updated; ack (13 bytes, NULL if not wanted) is filled and *nack set when the pad asks for one. */
PAD_API int  pad_gip_report(const u8 *d, int len, pad_state *st, u8 *ack, int *nack);
/* Output reports. Motors 0..65535 (big / low frequency, small / high frequency). Return the length to send, 0 = this kind has no motors. */
PAD_API int  pad_rumble_x360(u8 *out, u16 big, u16 small_);
PAD_API int  pad_rumble_x360w(u8 *out, u16 big, u16 small_);
PAD_API int  pad_rumble_gip(u8 *out, u8 seq, u16 big, u16 small_);
PAD_API int  pad_rumble_hid(int kind, u8 *out, u16 big, u16 small_);   /* interrupt-OUT report with its ID byte first */

/* ---- the registry (gamepad_sys.c): USB thread unless noted ------------------- */
typedef struct pad_dev {
    pad_info info;                           /* the driver fills vid, pid, kind, name, counts; the registry id and xslot */
    pad_state st;                            /* written by pad_input */
    const u8 *rdesc; u16 rdesc_len;          /* HID: the report descriptor (stays until pad_remove) */
    u16 in_len;                              /* HID: longest input report including the ID byte */
    int (*rumble)(struct pad_dev *p, u16 big, u16 small_);    /* any thread, must not block (usb_defer) */
    void *priv;
    volatile u16 want_big, want_small;
    volatile int present;
    struct pad_dev *next;
} pad_dev;
PAD_API void pad_add(pad_dev *p);
PAD_API void pad_remove(pad_dev *p);         /* returns when no system call uses p any more */
PAD_API void pad_input(pad_dev *p, const pad_state *st, const u8 *raw, int rawlen);   /* interrupt context; raw: the HID report (NULL: none) */
#endif
