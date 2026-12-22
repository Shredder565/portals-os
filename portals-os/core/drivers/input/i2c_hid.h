/*
 * i2c_hid.h - HID over I2C (Microsoft's protocol specification 1.0), the
 * transport of laptop touchpads and touch screens (ACPI PNP0C50).
 */
#ifndef PORTALS_I2C_HID_H
#define PORTALS_I2C_HID_H
#include "i2c/i2c.h"
#include "ptp.h"

typedef struct i2c_hid_desc {               /* the HID descriptor: 30 bytes, little-endian */
    u16 wHIDDescLength, bcdVersion, wReportDescLength, wReportDescRegister, wInputRegister, wMaxInputLength,
        wOutputRegister, wMaxOutputLength, wCommandRegister, wDataRegister, wVendorID, wProductID, wVersionID;
} i2c_hid_desc;

#define I2C_HID_MOUSE 1
#define I2C_HID_PTP   2
typedef struct i2c_hid {
    i2c_bus *bus;
    u16 addr, desc_reg;
    i2c_hid_desc hd;
    u8 *rdesc;                              /* report descriptor */
    u8 *inbuf;                              /* wMaxInputLength bytes */
    int kind;
    ptp_dev *ptp;
    hid_desc *mouse;                        /* a plain HID mouse (or the touchpad's mouse collection) */
    const hid_field *m_x, *m_y, *m_wheel, *m_btn[3];
    int input_mode;                         /* what the device confirmed: 3 = precision touchpad */
    void (*emit)(void *ctx, const input_event_t *e);
    void *emit_ctx;
    u32 n_reports, n_empty, n_errors, n_resets;
    char name[8];
} i2c_hid;

/* Bring the device up: HID descriptor, power on, reset, report descriptor;
 * a precision touchpad is switched to PTP mode. 0 ok, negative: I2C_E_* or
 * -10.. for protocol errors. */
HID_API int i2c_hid_start(i2c_hid *h, i2c_bus *bus, u16 addr, u16 hid_desc_reg, void (*emit)(void *ctx, const input_event_t *e), void *ctx);
/* Read one input report and act on it. Returns 1 if there was one, 0 if the
 * device had nothing (length 0), negative on a bus error. */
HID_API int i2c_hid_poll(i2c_hid *h, u64 now_ms);
HID_API int i2c_hid_get_report(i2c_hid *h, int type, int id, u8 *buf, int max);       /* type 1 input, 3 feature; returns the report's length */
HID_API int i2c_hid_set_report(i2c_hid *h, int type, int id, const u8 *data, int len); /* data: the report with its ID byte if the device uses IDs */
HID_API int i2c_hid_set_power(i2c_hid *h, int on);

/* ACPI: the HID over I2C devices of the namespace (i2c_hid_acpi.c) */
typedef struct i2c_hid_acpi_dev {
    void *node;                             /* aml_node * */
    void *bus_node;                         /* the controller the I2cSerialBus resource names */
    char path[64], hid[16], bus_path[64];
    u16 addr, desc_reg;
    u32 speed;
    int irq_gsi;                            /* Interrupt() resource: the GSI, -1 if none */
    int irq_level, irq_low;
    int gpio_pin;                           /* GpioInt() resource: the pin (needs a GPIO driver: polled for now), -1 if none */
    char gpio_path[64];
} i2c_hid_acpi_dev;
HID_API int i2c_hid_acpi_find(i2c_hid_acpi_dev *out, int max);
#endif
