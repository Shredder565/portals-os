/*
 * i2c_hid.c - the HID over I2C protocol.
 *
 * The device has a few 16-bit "registers" (their numbers come from its HID
 * descriptor, whose own register number comes from ACPI _DSM):
 *
 *   HID descriptor   write [reg], read 30 bytes: lengths and register numbers
 *   report desc.     write [wReportDescRegister], read wReportDescLength bytes
 *   command          write [wCommandRegister, (report type << 4 | report ID), opcode, ...]
 *                      0x01 RESET      the device answers with an interrupt and
 *                                      two zero bytes in its input register
 *                      0x02 GET_REPORT + [wDataRegister], then read: length, report
 *                      0x03 SET_REPORT + [wDataRegister, length, report]
 *                      0x08 SET_POWER  low byte 0 = on, 1 = sleep
 *   input            a plain read of wMaxInputLength bytes: 2 length bytes
 *                    (0 = nothing to report), then the report (with its ID)
 *
 * Report IDs of 15 and above use the escape form (ID nibble 0xF, the ID in a
 * third byte). All of this is transport: what the reports mean is decided by
 * the report descriptor - a Windows Precision Touchpad goes to ptp.c (after
 * we write Input Mode 3 so that it stops emulating a mouse), a plain HID
 * mouse is handled here with the shared parser.
 */
#define HIDPARSE_IMPL
#include "i2c_hid.h"

#define OP_RESET      0x01
#define OP_GET_REPORT 0x02
#define OP_SET_REPORT 0x03
#define OP_SET_POWER  0x08

static u16 le16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }

/* [wCommandRegister, type/id, opcode, (id)] - returns the length */
static int cmd_head(i2c_hid *h, u8 *b, int type, int id, int opcode)
{
    int k = 0;
    b[k++] = (u8)h->hd.wCommandRegister; b[k++] = (u8)(h->hd.wCommandRegister >> 8);
    b[k++] = (u8)((type << 4) | (id >= 15 ? 15 : id));
    b[k++] = (u8)opcode;
    if (id >= 15) b[k++] = (u8)id;
    return k;
}

int i2c_hid_set_power(i2c_hid *h, int on)
{
    u8 b[4] = { (u8)h->hd.wCommandRegister, (u8)(h->hd.wCommandRegister >> 8), on ? 0 : 1, OP_SET_POWER };
    return i2c_write(h->bus, h->addr, b, 4);
}

int i2c_hid_get_report(i2c_hid *h, int type, int id, u8 *buf, int max)
{
    u8 c[8], r[2 + 256];
    int k = cmd_head(h, c, type, id, OP_GET_REPORT);
    c[k++] = (u8)h->hd.wDataRegister; c[k++] = (u8)(h->hd.wDataRegister >> 8);
    int want = max + 2 > (int)sizeof r ? (int)sizeof r : max + 2;
    int e = i2c_write_read(h->bus, h->addr, c, (u16)k, r, (u16)want);
    if (e) return e;
    int len = le16(r);
    if (len < 2) return 0;
    len -= 2;
    if (len > want - 2) len = want - 2;
    memcpy(buf, r + 2, (size_t)len);
    return len;
}

int i2c_hid_set_report(i2c_hid *h, int type, int id, const u8 *data, int len)
{
    u8 c[12 + 256];
    if (len < 0 || len > 256) return I2C_E_ARG;
    int k = cmd_head(h, c, type, id, OP_SET_REPORT);
    c[k++] = (u8)h->hd.wDataRegister; c[k++] = (u8)(h->hd.wDataRegister >> 8);
    c[k++] = (u8)(len + 2); c[k++] = (u8)((len + 2) >> 8);
    memcpy(c + k, data, (size_t)len);
    return i2c_write(h->bus, h->addr, c, (u16)(k + len));
}

static void mouse_report(i2c_hid *h, const u8 *r, int len, u64 now)
{
    if (h->mouse->uses_ids) {
        if (len < 1 || r[0] != h->m_x->report_id) return;
        r++; len--;
    }
    input_event_t e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_MOUSE; e.time_ms = now;
    e.dx = hid_get(r, len, h->m_x); e.dy = hid_get(r, len, h->m_y);
    if (h->m_wheel) e.dz = hid_get(r, len, h->m_wheel);
    for (int b = 0; b < 3; b++) if (h->m_btn[b] && hid_get(r, len, h->m_btn[b])) e.buttons |= (u8)(1u << b);
    h->emit(h->emit_ctx, &e);
}

int i2c_hid_poll(i2c_hid *h, u64 now)
{
    int e = i2c_read(h->bus, h->addr, h->inbuf, h->hd.wMaxInputLength);
    if (e) { h->n_errors++; return e; }
    int len = le16(h->inbuf);
    if (len == 0) { h->n_empty++; return 0; }                 /* also what a reset looks like */
    if (len < 3 || len > h->hd.wMaxInputLength) { h->n_errors++; return 0; }
    h->n_reports++;
    if (h->kind == I2C_HID_PTP && h->input_mode == 3) ptp_report(h->ptp, h->inbuf + 2, len - 2, now);
    else if (h->mouse) mouse_report(h, h->inbuf + 2, len - 2, now);
    return 1;
}

int i2c_hid_start(i2c_hid *h, i2c_bus *bus, u16 addr, u16 desc_reg, void (*emit)(void *ctx, const input_event_t *e), void *ctx)
{
    u8 b[32], reg[2] = { (u8)desc_reg, (u8)(desc_reg >> 8) };
    memset(h, 0, sizeof *h);
    h->bus = bus; h->addr = addr; h->desc_reg = desc_reg; h->emit = emit; h->emit_ctx = ctx;
    int e = i2c_write_read(bus, addr, reg, 2, b, 30);
    if (e) return e;
    u16 *f = &h->hd.wHIDDescLength;
    for (int i = 0; i < 13; i++) f[i] = le16(b + 2 * i);
    if (h->hd.wHIDDescLength != 30 || h->hd.bcdVersion != 0x0100) return -10;
    if (h->hd.wReportDescLength < 8 || h->hd.wReportDescLength > 8192 || h->hd.wMaxInputLength < 3 || h->hd.wMaxInputLength > 4096) return -11;

    if ((e = i2c_hid_set_power(h, 1)) != 0) return e;
    sleep_ms(2);
    u8 rst[4] = { (u8)h->hd.wCommandRegister, (u8)(h->hd.wCommandRegister >> 8), 0, OP_RESET };
    if ((e = i2c_write(bus, addr, rst, 4)) != 0) return e;
    h->inbuf = kzalloc(h->hd.wMaxInputLength + 2u);
    h->rdesc = kzalloc(h->hd.wReportDescLength);
    if (!h->inbuf || !h->rdesc) return -12;
    /* the reset is done when the input register reads two zero bytes (the device raises its interrupt for it; up to 5 s) */
    int done = 0;
    for (int i = 0; i < 100 && !done; i++) {
        u8 z[2] = { 0xFF, 0xFF };
        if (i2c_read(bus, addr, z, 2) == 0 && z[0] == 0 && z[1] == 0) done = 1;
        else sleep_ms(i < 20 ? 5 : 50);
    }
    if (!done) return -13;
    h->n_resets++;

    reg[0] = (u8)h->hd.wReportDescRegister; reg[1] = (u8)(h->hd.wReportDescRegister >> 8);
    if ((e = i2c_write_read(bus, addr, reg, 2, h->rdesc, h->hd.wReportDescLength)) != 0) return e;

    h->ptp = kzalloc(sizeof *h->ptp);
    if (!h->ptp) return -12;
    if (ptp_init(h->ptp, h->rdesc, h->hd.wReportDescLength, emit, ctx) == 0) {
        h->kind = I2C_HID_PTP;
        u8 fr[64];
        int id = 0, n;
        if (h->ptp->f_max && (n = i2c_hid_get_report(h, 3, h->ptp->f_max->report_id, fr, sizeof fr)) > 0) ptp_caps_report(h->ptp, fr, n);
        if ((n = ptp_input_mode_report(h->ptp, 3, fr, sizeof fr, &id)) > 0 && i2c_hid_set_report(h, 3, id, fr, n) == 0) {
            /* read it back: a device that keeps mode 0 goes on sending mouse reports */
            u8 back[64];
            int k = h->ptp->desc.uses_ids ? 1 : 0, m = i2c_hid_get_report(h, 3, id, back, sizeof back);
            h->input_mode = m > k ? hid_get(back + k, m - k, h->ptp->f_mode) : 3;
        } else h->input_mode = n > 0 ? 0 : 3;                  /* no Input Mode feature: it always reports contacts */
        if ((n = ptp_selective_report(h->ptp, fr, sizeof fr, &id)) > 0) i2c_hid_set_report(h, 3, id, fr, n);
    }
    /* a mouse collection: plain HID mice, and the fallback of a touchpad that stayed in mouse mode */
    hid_desc *d = h->kind == I2C_HID_PTP ? &h->ptp->desc : NULL;
    if (!d) {
        kfree(h->ptp); h->ptp = NULL;
        d = kzalloc(sizeof *d);
        if (!d || hid_parse(h->rdesc, h->hd.wReportDescLength, d) <= 0) { kfree(d); return -14; }
    }
    for (int i = 0; i < d->n; i++) {
        const hid_field *x = &d->f[i];
        if (x->usage != HID_U_X || x->type != HID_INPUT || !(x->flags & HID_F_REL) || x->app != HID_U_MOUSE) continue;
        h->mouse = d; h->m_x = x;
        h->m_y = hid_find(d, HID_U_Y, HID_INPUT, x->report_id, 0);
        h->m_wheel = hid_find(d, HID_U_WHEEL, HID_INPUT, x->report_id, 0);
        for (int b = 0; b < 3; b++) h->m_btn[b] = hid_find(d, HID_U_BUTTON(b + 1), HID_INPUT, x->report_id, 0);
        if (!h->m_y) h->mouse = NULL;
        break;
    }
    if (!h->kind && h->mouse) h->kind = I2C_HID_MOUSE;
    if (!h->kind) { if (d != (h->ptp ? &h->ptp->desc : NULL)) kfree(d); return -15; }      /* a keyboard, a sensor hub...: not handled yet */
    return 0;
}
