/* i2c.c - the list of I2C buses and the transfer helpers (see i2c.h). */
#define I2C_IMPL
#include "i2c.h"

#define MAX_BUS 12
static i2c_bus *buses[MAX_BUS];
static int n_buses;

int i2c_register(i2c_bus *bus)
{
    if (n_buses >= MAX_BUS) return -1;
    if (!bus->name[0]) fmt_snprintf(bus->name, sizeof bus->name, "i2c%d", n_buses);
    kevent_init(&bus->lock, 0, 1); bus->lock_init = 1;
    buses[n_buses] = bus;
    return n_buses++;
}

int i2c_count(void) { return n_buses; }
i2c_bus *i2c_get(int i) { return i >= 0 && i < n_buses ? buses[i] : NULL; }

i2c_bus *i2c_find_acpi(void *node)
{
    for (int i = 0; node && i < n_buses; i++) if (buses[i]->acpi_node == node) return buses[i];
    return NULL;
}

int i2c_transfer(i2c_bus *bus, i2c_msg *msgs, int n)
{
    if (!bus || !bus->xfer || n <= 0) return I2C_E_ARG;
    for (int i = 0; i < n; i++) if (!msgs[i].len || !msgs[i].buf || msgs[i].addr > 0x3FF) return I2C_E_ARG;
    kevent_wait(&bus->lock, KWAIT_INFINITE);
    int r = bus->xfer(bus, msgs, n);
    bus->n_xfers++;
    if (r) bus->n_errors++;
    kevent_set(&bus->lock);
    return r;
}

int i2c_write(i2c_bus *bus, u16 addr, const u8 *data, u16 len)
{
    i2c_msg m = { addr, 0, len, (u8 *)data };
    return i2c_transfer(bus, &m, 1);
}

int i2c_read(i2c_bus *bus, u16 addr, u8 *data, u16 len)
{
    i2c_msg m = { addr, I2C_M_RD, len, data };
    return i2c_transfer(bus, &m, 1);
}

int i2c_write_read(i2c_bus *bus, u16 addr, const u8 *w, u16 wn, u8 *r, u16 rn)
{
    i2c_msg m[2] = { { addr, 0, wn, (u8 *)w }, { addr, I2C_M_RD, rn, r } };
    return i2c_transfer(bus, m, 2);
}
