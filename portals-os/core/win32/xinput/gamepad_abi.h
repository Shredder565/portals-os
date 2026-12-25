/*
 * gamepad_abi.h - system call 0x1E60: game controllers and raw input, between
 * the kernel (drivers/input/gamepad_sys.c) and xinput / dinput8 / winmm /
 * user32's raw input / Settings. Plain structures, no pointers inside.
 */
#ifndef PORTALS_GAMEPAD_ABI_H
#define PORTALS_GAMEPAD_ABI_H

#define GAMEPAD_SYS 0x1E60          /* (op, a, b, c) */
#define PADOP_ENUM   0              /* (index, pad_info *) -> 0, 1 no more */
#define PADOP_STATE  1              /* (id, pad_state *) -> 0, 1 gone */
#define PADOP_RUMBLE 2              /* (id, big | small << 16) -> 0, 1 gone, 2 no motors */
#define PADOP_RDESC  3              /* (id, buf, size) -> bytes of the HID report descriptor, 0 = none */
#define PADOP_RAW    4              /* (u64 *cursor, raw_rec *, timeout ms) -> 1 got one, 0 timeout; cursor ~0 = from now on */
#define PADOP_XSLOT  5              /* (slot 0..3) -> id + 1, 0 = empty */
#define PADOP_XINPUT 6              /* (slot, pad_state *) -> 0, 1 nothing in this slot */

#define PAD_KIND_GENERIC 0          /* HID, understood through its report descriptor */
#define PAD_KIND_X360    1
#define PAD_KIND_XONE    2
#define PAD_KIND_DS4     3
#define PAD_KIND_DS5     4
#define PAD_KIND_X360W   5          /* behind the wireless receiver */

/* axes, in DirectInput's order */
#define PAD_AX_X  0
#define PAD_AX_Y  1
#define PAD_AX_Z  2
#define PAD_AX_RX 3
#define PAD_AX_RY 4
#define PAD_AX_RZ 5
#define PAD_AX_S0 6
#define PAD_AX_S1 7

typedef struct pad_state {
    unsigned int packet;            /* changes whenever something else here does */
    unsigned int buttons;           /* bit n = button n + 1 (DirectInput's numbering) */
    unsigned short ax[8];           /* 0..65535, 32768 = middle; Y 0 = up */
    int pov[4];                     /* hundredths of a degree clockwise from up, -1 = middle */
    /* XInput's view (pad_info.xslot >= 0) */
    unsigned short xbtn;            /* XINPUT_GAMEPAD_*, 0x0400 = guide */
    unsigned char lt, rt;
    short lx, ly, rx, ry;           /* Y up = positive */
    signed char battery;            /* 0..100, -1 unknown */
    unsigned char pad[3];
} pad_state;

typedef struct pad_info {
    unsigned int id;                /* never reused */
    unsigned short vid, pid, version, pad;
    int kind, xslot;                /* XInput slot 0..3 or -1 */
    int nbtn, npov, naxes;
    unsigned int axis_mask;         /* bit PAD_AX_* */
    int motors;
    int hid;                        /* raw reports and a report descriptor exist */
    int usage;                      /* 4 joystick, 5 game pad, 8 multi-axis */
    int in_len;                     /* longest input report with its ID byte */
    char name[48];
} pad_info;

#define RAW_KEY   1
#define RAW_MOUSE 2
#define RAW_HID   3
#define RAW_CHANGE 4                /* a pad came (key = 1) or went (key = 0); dev = its id */
typedef struct raw_rec {
    unsigned int type, dev;         /* dev: pad id for RAW_HID / RAW_CHANGE */
    unsigned int fg;                /* process of the foreground window when it happened */
    unsigned int time;
    /* RAW_KEY: scan code (0xE0xx), virtual key, down; RAW_MOUSE: */
    unsigned short sc, vk; int down;
    int dx, dy, wheel, hwheel, absolute; unsigned int buttons;      /* buttons now */
    unsigned int prev_buttons;
    unsigned int len; unsigned char data[80];                       /* RAW_HID: the report, ID byte first */
} raw_rec;
#endif
