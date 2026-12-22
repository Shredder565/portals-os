/*
 * ptp.h - Windows Precision Touchpad: multi-finger HID reports turned into
 * pointer movement, clicks and scrolling (see ptp.c). Transport independent
 * (HID over I2C today); no kernel services: the caller passes the time and
 * gets input_event_t structures through a callback (kernel: input_push).
 */
#ifndef PORTALS_PTP_H
#define PORTALS_PTP_H
#include "hidparse.h"

#define PTP_MAX_SLOTS 5                    /* finger collections in one report */
#define PTP_MAX_CONTACTS 10

typedef struct ptp_contact {
    u8  used, down, moved, confident;
    u32 id;
    s32 x, y;                               /* logical units */
    s32 x0, y0;                             /* where it went down */
    u64 t_down;
} ptp_contact;

typedef struct ptp_config {
    int tap_ms;                             /* a tap is shorter than this (default 220) */
    int tap_move_um;                        /* and moves less than this (default 1500 = 1.5 mm) */
    int scroll_per_mm;                      /* wheel units per millimetre (default 30: 4 mm = one notch of 120) */
    int scroll_quantum;                     /* wheel events are multiples of this (default 40 = one line) */
    int natural_scroll;                     /* 1 (default): the content follows the fingers, like Windows */
    int speed;                              /* pointer speed in percent (default 100) */
    int tap_to_click;                       /* default 1 */
} ptp_config;

typedef struct ptp_dev {
    /* from the report descriptor */
    int report_id;                          /* of the touch input report */
    int nslots;
    struct { const hid_field *tip, *conf, *id, *x, *y; } slot[PTP_MAX_SLOTS];
    const hid_field *count, *scan, *btn[3];
    const hid_field *f_mode, *f_max, *f_surface, *f_button, *f_padtype;
    hid_desc desc;
    s32 size_x_um, size_y_um;               /* physical size of the pad */
    s32 range_x, range_y;                   /* logical extent */
    int max_contacts, clickpad;
    ptp_config cfg;
    /* state */
    ptp_contact c[PTP_MAX_CONTACTS];
    int frame_left;                         /* hybrid mode: contacts of this frame still to come */
    u8  frame_seen[PTP_MAX_CONTACTS];
    u8  frame_started;
    int nfingers, max_fingers;              /* now / most at once during this touch */
    u64 touch_start, last_frame_ms;
    u32 last_scan; int have_scan;
    int gesture_moved;                      /* the touch moved too far to be a tap */
    s64 acc_x, acc_y, acc_sv, acc_sh;       /* sub-pixel / sub-quantum remainders */
    int scroll_axis;                        /* 0 undecided, 1 vertical, 2 horizontal */
    s32 scroll_dist_x, scroll_dist_y;
    u8  buttons;                            /* physical buttons now */
    u8  prev_n;
    s32 prev_x[PTP_MAX_CONTACTS], prev_y[PTP_MAX_CONTACTS]; u8 prev_valid[PTP_MAX_CONTACTS];
    void (*emit)(void *ctx, const input_event_t *e);
    void *emit_ctx;
    /* statistics */
    u32 n_reports, n_frames, n_taps, n_rtaps, n_scrolls, n_palm;
} ptp_dev;

/* 0 if the descriptor is a precision touchpad (a touch pad application
 * collection with contact fields); -1 otherwise. */
HID_API int  ptp_init(ptp_dev *p, const u8 *report_desc, int len, void (*emit)(void *ctx, const input_event_t *e), void *ctx);
/* The feature report that selects the input mode (3 = report as a touchpad,
 * 0 = behave like a mouse): fills buf with the report ID byte (if the device
 * uses IDs) followed by the data; returns the length, 0 if there is no such
 * feature. *report_id gets the ID. ptp_selective_report: the same for
 * "surface switch / button switch" (both on). */
HID_API int  ptp_input_mode_report(ptp_dev *p, int mode, u8 *buf, int max, int *report_id);
HID_API int  ptp_selective_report(ptp_dev *p, u8 *buf, int max, int *report_id);
/* Contact Count Maximum / pad type from a feature report the device returned (with its ID byte if IDs are used). */
HID_API void ptp_caps_report(ptp_dev *p, const u8 *buf, int len);
/* One input report as the device sent it (with its ID byte if IDs are used). */
HID_API void ptp_report(ptp_dev *p, const u8 *report, int len, u64 now_ms);
#endif
