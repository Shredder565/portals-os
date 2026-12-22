/*
 * i2c_hid_acpi.c - HID over I2C devices in the ACPI namespace.
 *
 * A device with _HID or _CID PNP0C50 (or ACPI0C50) that is present (_STA):
 *   _CRS  I2cSerialBus(address, speed, "\\_SB.PCI0.I2C1") - the controller and
 *         our address on it; and how the device asks for attention: an
 *         Interrupt() (an I/O APIC input) or a GpioInt() (a pin of a GPIO
 *         controller; without a GPIO driver the device is polled)
 *   _DSM  UUID 3cdff6f7-4267-4555-ad05-b30a3d8938de, revision 1, function 1:
 *         the register number of the HID descriptor
 */
#define HIDPARSE_IMPL
#include "i2c_hid.h"
#include "acpi/aml.h"

typedef struct { i2c_hid_acpi_dev *out; int n, max; } find_ctx;

static int find_cb(aml_node *n, int depth, void *vctx)
{
    (void)depth;
    find_ctx *c = vctx;
    if (aml_type(n) != AML_DEVICE) return 0;
    if (!aml_exists(n, "_HID") && !aml_exists(n, "_CID")) return 0;
    if (!aml_match_id(n, "PNP0C50") && !aml_match_id(n, "ACPI0C50")) return 0;
    if (!(aml_sta(n) & 1) || c->n >= c->max) return 1;
    i2c_hid_acpi_dev *d = &c->out[c->n];
    memset(d, 0, sizeof *d);
    d->node = n; d->irq_gsi = -1; d->gpio_pin = -1;
    aml_path(n, d->path, sizeof d->path);
    aml_hid(n, d->hid, sizeof d->hid);
    aml_res r[12];
    int nr = aml_crs(n, r, 12), have = 0;
    for (int i = 0; i < nr; i++) {
        if (r[i].type == AML_RES_I2C && !have) {
            have = 1;
            d->addr = r[i].i2c_addr; d->speed = r[i].i2c_speed;
            fmt_snprintf(d->bus_path, sizeof d->bus_path, "%s", r[i].source);
            d->bus_node = aml_find(r[i].source[0] == '\\' ? NULL : n, r[i].source);
        } else if (r[i].type == AML_RES_IRQ && r[i].nirq && d->irq_gsi < 0) {
            d->irq_gsi = (int)r[i].irqs[0]; d->irq_level = r[i].level; d->irq_low = r[i].active_low;
        } else if (r[i].type == AML_RES_GPIO && r[i].gpio_int && r[i].nirq && d->gpio_pin < 0) {
            d->gpio_pin = (int)r[i].irqs[0];
            fmt_snprintf(d->gpio_path, sizeof d->gpio_path, "%s", r[i].source);
        }
    }
    if (!have) return 1;
    u8 uuid[16];
    aml_uuid("3cdff6f7-4267-4555-ad05-b30a3d8938de", uuid);
    aml_obj *res = NULL;
    aml_value v;
    if (aml_dsm(n, uuid, 1, 1, NULL, &res) < 0) return 1;
    aml_get(res, &v);
    aml_unref(res);
    if (v.type != AML_INT) return 1;
    d->desc_reg = (u16)v.ival;
    c->n++;
    return 1;
}

int i2c_hid_acpi_find(i2c_hid_acpi_dev *out, int max)
{
    find_ctx c = { out, 0, max };
    aml_walk(NULL, find_cb, &c);
    return c.n;
}
