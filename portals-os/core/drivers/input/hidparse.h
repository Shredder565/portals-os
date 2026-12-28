/*
 * hidparse.h - a HID report descriptor parser shared by the HID transports
 * (drivers/usb/hid.c: USB mice and tablets; drivers/input/i2c_hid.c: HID over
 * I2C touchpads; drivers/input/ptp.c: Windows Precision Touchpads).
 *
 * hid_parse() turns a report descriptor into a flat list of fields: one entry
 * per variable data item (Input, Output or Feature) with its usage, report
 * ID, bit position inside the report (after the ID byte), size, logical and
 * physical range, unit, and the collections it sits in (the application
 * collection's usage, and the index of the innermost logical/physical
 * collection - each finger of a touchpad is one). Constant padding only
 * moves the bit position. Arrays (keyboard key lists) are reported as one
 * field per element with usage 0 and HID_F_ARRAY set.
 *
 * No kernel services are used: the host tests (tests/input) compile this file.
 */
#ifndef PORTALS_HIDPARSE_H
#define PORTALS_HIDPARSE_H
#ifdef PORTALS_USER_BUILD
#include "../../src/user/user.h"
#else
#include "../../src/kapi.h"
#endif

#ifdef HIDPARSE_IMPL
#define HID_API
#else
#define HID_API __attribute__((weak))      /* other driver folders: the link must not break without drivers/input */
#endif

#define HID_INPUT   0
#define HID_OUTPUT  1
#define HID_FEATURE 2
#define HID_F_REL   1                       /* relative (mouse movement) */
#define HID_F_ARRAY 2
#define HID_F_SIGNED 4                      /* logical minimum < 0 */

/* usages as (page << 16) | id */
#define HID_U_POINTER     0x00010001
#define HID_U_MOUSE       0x00010002
#define HID_U_X           0x00010030
#define HID_U_Y           0x00010031
#define HID_U_WHEEL       0x00010038
#define HID_U_BUTTON(n)   (0x00090000u | (n))
#define HID_U_HPAN        0x000C0238       /* AC Pan: horizontal wheel */
#define HID_U_TOUCHPAD    0x000D0005
#define HID_U_CONFIG      0x000D000E       /* Device Configuration collection */
#define HID_U_FINGER      0x000D0022
#define HID_U_TIP         0x000D0042
#define HID_U_CONFIDENCE  0x000D0047
#define HID_U_WIDTH       0x000D0048
#define HID_U_HEIGHT      0x000D0049
#define HID_U_CONTACT_ID  0x000D0051
#define HID_U_INPUT_MODE  0x000D0052
#define HID_U_CONTACT_CNT 0x000D0054
#define HID_U_CONTACT_MAX 0x000D0055
#define HID_U_SCAN_TIME   0x000D0056
#define HID_U_SURFACE_SW  0x000D0057
#define HID_U_BUTTON_SW   0x000D0058
#define HID_U_PAD_TYPE    0x000D0059

typedef struct hid_field {
    u32 usage;
    u32 app;                    /* usage of the application collection around it */
    u32 coll_usage;             /* usage of the innermost collection */
    u16 coll;                   /* index of the innermost collection (0 = none); the same for all fields of one finger */
    u16 bitoff;                 /* in the report, not counting the report ID byte */
    u8  bits;
    u8  report_id;              /* 0: the device does not use report IDs */
    u8  type;                   /* HID_INPUT / HID_OUTPUT / HID_FEATURE */
    u8  flags;                  /* HID_F_* */
    s32 lmin, lmax, pmin, pmax;
    u32 unit;                   /* 0x11 = centimetres, 0x13 = inches, 0x1001 = seconds (SI linear) */
    s8  unit_exp;
} hid_field;

#define HID_MAX_FIELDS 192
typedef struct hid_desc {
    int n;
    int uses_ids;
    int truncated;              /* more fields than HID_MAX_FIELDS */
    u32 app[8]; int napp;       /* application collections (top level usages) */
    u16 report_bits[3][256];    /* size of each report in bits (without the ID byte), by type and ID */
    hid_field f[HID_MAX_FIELDS];
} hid_desc;

HID_API int hid_parse(const u8 *desc, int len, hid_desc *out);          /* number of fields, -1 on a broken descriptor */
/* The value of a field in a report (data after the ID byte), sign-extended if the logical range is signed. */
HID_API s32 hid_get(const u8 *data, int len, const hid_field *f);
HID_API void hid_put(u8 *data, int len, const hid_field *f, u32 v);
/* First field with this usage, type (and report ID; -1 = any), starting at index `from`. NULL if none. */
HID_API const hid_field *hid_find(const hid_desc *d, u32 usage, int type, int report_id, int from);
HID_API int hid_report_bytes(const hid_desc *d, int type, int report_id);  /* without the ID byte */
#endif
