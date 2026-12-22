/*
 * i2c.h - I2C buses for Portals Core (drivers/i2c/).
 *
 * A controller driver (dw_i2c.c: Synopsys DesignWare, as in Intel LPSS and
 * AMD FCH) registers an i2c_bus; client drivers (drivers/input/i2c_hid.c)
 * find the bus their ACPI I2cSerialBus resource names and do transfers:
 * a sequence of messages sent with a START (or repeated START) each and one
 * STOP at the end. Transfers block (thread context) and are serialised per
 * bus. Returns 0, or a negative I2C_E_* error.
 */
#ifndef PORTALS_I2C_H
#define PORTALS_I2C_H
#include "kapi.h"

#ifdef I2C_IMPL
#define I2C_API
#else
#define I2C_API __attribute__((weak))       /* other folders: the link must not break without drivers/i2c */
#endif

#define I2C_M_RD 1                          /* read from the device (else write) */
typedef struct i2c_msg { u16 addr; u16 flags; u16 len; u8 *buf; } i2c_msg;

#define I2C_E_NACK    (-1)                  /* nobody answered at that address, or the device refused a byte */
#define I2C_E_TIMEOUT (-2)
#define I2C_E_BUS     (-3)                  /* arbitration lost, bus stuck */
#define I2C_E_ARG     (-4)

typedef struct i2c_bus {
    char name[16];                          /* "i2c0" */
    int  (*xfer)(struct i2c_bus *bus, i2c_msg *msgs, int n);
    void *priv;
    void *acpi_node;                        /* the controller's namespace node (aml_node *), NULL if unknown */
    u32  speed_hz;
    u32  n_xfers, n_errors;
    kevent_t lock; int lock_init;
} i2c_bus;

I2C_API int      i2c_register(i2c_bus *bus);            /* returns its index */
I2C_API int      i2c_count(void);
I2C_API i2c_bus *i2c_get(int index);
I2C_API i2c_bus *i2c_find_acpi(void *acpi_node);        /* the bus of a namespace node */
I2C_API int      i2c_transfer(i2c_bus *bus, i2c_msg *msgs, int n);
I2C_API int      i2c_write(i2c_bus *bus, u16 addr, const u8 *data, u16 len);
I2C_API int      i2c_read(i2c_bus *bus, u16 addr, u8 *data, u16 len);
I2C_API int      i2c_write_read(i2c_bus *bus, u16 addr, const u8 *w, u16 wn, u8 *r, u16 rn);
#endif
