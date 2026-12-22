/*
 * aml_res.c - resource templates (_CRS, _PRS, Connection()): IRQ, extended
 * interrupts, I/O ports, memory ranges, address space descriptors, GPIO
 * connections and I2C/SPI/UART serial bus connections.
 */
#include "aml_int.h"

static void copy_source(aml_res *r, const u8 *d, u32 off, u32 total)
{
    u32 k = 0;
    while (off + k < total && d[off + k] && k < sizeof r->source - 1) { r->source[k] = (char)d[off + k]; k++; }
    r->source[k] = 0;
}

int aml_parse_res(const u8 *b, u32 len, aml_res *out, int max)
{
    int n = 0;
    u32 i = 0;
    while (i < len) {
        u8 tag = b[i];
        const u8 *d;
        u32 dl, total;
        if (tag & 0x80) {
            if (i + 3 > len) break;
            dl = rd16(b + i + 1); d = b + i + 3; total = 3 + dl;
        } else { dl = tag & 7; d = b + i + 1; total = 1 + dl; tag &= 0x78; }
        if (i + total > len) break;
        if (tag == 0x78) break;                              /* end tag */
        aml_res r;
        memset(&r, 0, sizeof r);
        switch (tag) {
        case 0x20: {                                         /* IRQ */
            if (dl < 2) break;
            u16 mask = rd16(d);
            r.type = AML_RES_IRQ;
            r.level = 0; r.active_low = 0;
            if (dl >= 3) { r.level = !(d[2] & 1); r.active_low = (d[2] >> 3) & 1; r.shared = (d[2] >> 4) & 1; r.wake = (d[2] >> 5) & 1; }
            for (int k = 0; k < 16; k++) if ((mask >> k) & 1 && r.nirq < 8) r.irqs[r.nirq++] = (u32)k;
            r.base = r.nirq ? r.irqs[0] : 0;
            break;
        }
        case 0x28: if (dl >= 2) { r.type = AML_RES_DMA; r.base = d[0]; } break;
        case 0x40: if (dl >= 7) { r.type = AML_RES_IO; r.base = rd16(d + 1); r.len = d[6]; } break;
        case 0x48: if (dl >= 3) { r.type = AML_RES_IO; r.base = rd16(d) & 0x3FF; r.len = d[2]; } break;
        case 0x81: if (dl >= 9) { r.type = AML_RES_MEM; r.base = (u64)rd16(d + 1) << 8; r.len = (u64)rd16(d + 7) << 8; } break;
        case 0x82: if (dl >= 12) { r.type = AML_RES_REG; r.addr_type = d[0]; r.base = rd64(d + 4); r.len = d[1]; } break;
        case 0x84: r.type = AML_RES_VENDOR; r.len = dl; break;
        case 0x85: if (dl >= 17) { r.type = AML_RES_MEM; r.base = rd32(d + 1); r.len = rd32(d + 13); } break;
        case 0x86: if (dl >= 9) { r.type = AML_RES_MEM; r.base = rd32(d + 1); r.len = rd32(d + 5); } break;
        case 0x87: if (dl >= 23) { r.type = AML_RES_ADDR; r.addr_type = d[0]; r.base = rd32(d + 7); r.len = rd32(d + 19); } break;
        case 0x88: if (dl >= 13) { r.type = AML_RES_ADDR; r.addr_type = d[0]; r.base = rd16(d + 5); r.len = rd16(d + 11); } break;
        case 0x8A: if (dl >= 43) { r.type = AML_RES_ADDR; r.addr_type = d[0]; r.base = rd64(d + 11); r.len = rd64(d + 35); } break;
        case 0x8B: if (dl >= 53) { r.type = AML_RES_ADDR; r.addr_type = d[0]; r.base = rd64(d + 13); r.len = rd64(d + 37); } break;
        case 0x89: {                                         /* Extended Interrupt */
            if (dl < 2) break;
            r.type = AML_RES_IRQ;
            r.level = !((d[0] >> 1) & 1); r.active_low = (d[0] >> 2) & 1; r.shared = (d[0] >> 3) & 1; r.wake = (d[0] >> 4) & 1;
            u32 cnt = d[1];
            for (u32 k = 0; k < cnt && 2 + 4 * k + 4 <= dl && r.nirq < 8; k++) r.irqs[r.nirq++] = rd32(d + 2 + 4 * k);
            r.base = r.nirq ? r.irqs[0] : 0;
            if (2 + 4 * cnt + 1 < dl) copy_source(&r, d, 2 + 4 * cnt + 1, dl);
            break;
        }
        case 0x8C: {                                         /* GPIO connection */
            if (dl < 20) break;
            r.type = AML_RES_GPIO;
            r.gpio_int = d[1] == 0;
            u16 fl = rd16(d + 4);
            r.level = !(fl & 1); r.active_low = ((fl >> 1) & 3) == 1; r.shared = (fl >> 3) & 1; r.wake = (fl >> 4) & 1;
            u32 pin_off = rd16(d + 11), src_off = rd16(d + 14), ven_off = rd16(d + 16);
            u32 pin_end = src_off > pin_off ? src_off : (ven_off > pin_off ? ven_off : total);
            for (u32 o = pin_off; o + 2 <= pin_end && o + 2 <= total && r.nirq < 8; o += 2) r.irqs[r.nirq++] = rd16(b + i + o);
            r.base = r.nirq ? r.irqs[0] : 0;
            if (src_off && src_off < total) copy_source(&r, b + i, src_off, total);
            break;
        }
        case 0x8E: {                                         /* serial bus connection */
            if (dl < 9) break;
            u8 bus = d[2];
            u32 tlen = rd16(d + 7);
            r.type = bus == 1 ? AML_RES_I2C : bus == 2 ? AML_RES_SPI : AML_RES_UART;
            if (bus == 1 && tlen >= 6 && dl >= 9 + 6) {
                r.i2c_10bit = d[4] & 1;
                r.i2c_speed = rd32(d + 9);
                r.i2c_addr = rd16(d + 13);
            }
            if (9 + tlen < dl) copy_source(&r, d, 9 + tlen, dl);
            break;
        }
        }
        if (r.type && n < max) out[n++] = r;
        i += total;
    }
    return n;
}

int aml_crs(aml_node *dev, aml_res *out, int max)
{
    aml_obj *r = NULL;
    if (!aml_find(dev, "_CRS") || aml_eval(dev, "_CRS", NULL, 0, &r) < 0) return 0;
    int n = 0;
    if (r && r->type == AML_BUF) n = aml_parse_res(r->buf.ptr, r->buf.len, out, max);
    aml_unref(r);
    return n;
}
