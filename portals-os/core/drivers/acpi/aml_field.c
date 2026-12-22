/*
 * aml_field.c - operation regions and field units.
 *
 * A Field is a run of bits in an OperationRegion, read and written in units
 * of its access width (ByteAcc..QWordAcc; AnyAcc and BufferAcc use bytes).
 * Partial units follow the update rule (Preserve reads first, WriteAsOnes /
 * WriteAsZeros fill). IndexField writes the unit's byte offset to the index
 * register and goes through the data register; BankField selects its bank
 * first. Fields wider than an Integer are Buffers.
 *
 * Address spaces: SystemMemory, SystemIO, PCI_Config (bus/device/function
 * from _ADR, _BBN, _SEG and the bridges' secondary bus numbers) and CMOS are
 * built in; EmbeddedControl and anything else go to the handler installed
 * with aml_install_region_handler. Spaces without a handler (SMBus,
 * GeneralPurposeIo, GenericSerialBus, IPMI before their drivers exist) read
 * as zero and ignore writes, reported once per space.
 */
#include "aml_int.h"

static aml_obj *ieval(aml_node *dev, const char *seg)
{
    aml_node *n = ns_lookup_seg(dev, seg);
    if (!n) return NULL;
    int saved = A.err;
    A.err = 0;
    aml_obj *r = n->type == AML_METHOD ? call_method(NULL, n, NULL, 0) : node_value(NULL, n);
    if (A.err) { aml_unref(r); r = NULL; }
    A.err = saved;
    return r;
}

static u64 ieval_int(aml_node *dev, const char *seg, u64 def)
{
    aml_obj *r = ieval(dev, seg);
    u64 v = def;
    if (r) to_int(r, &v);
    aml_unref(r);
    return v;
}

static int is_pci_root(aml_node *n)
{
    static const char *const segs[] = { "_HID", "_CID" };
    for (int k = 0; k < 2; k++) {
        aml_obj *r = ieval(n, segs[k]);
        int yes = 0;
        for (u32 i = 0; r && i < (r->type == AML_PKG ? r->pkg.n : 1u); i++) {
            aml_obj *e = r->type == AML_PKG ? r->pkg.e[i] : r;
            if (e->type == AML_INT && (e->ival == 0x030AD041 || e->ival == 0x080AD041)) yes = 1;
            if (e->type == AML_STR && (!strcmp(e->str.ptr, "PNP0A03") || !strcmp(e->str.ptr, "PNP0A08"))) yes = 1;
        }
        aml_unref(r);
        if (yes) return 1;
    }
    return 0;
}

/* Which PCI function does a PCI_Config region belong to? */
static void pci_location(aml_node *rnode, u16 *seg, u8 *bus, u8 *dev, u8 *fn)
{
    aml_node *chain[16];
    int n = 0;
    aml_node *root = NULL;
    for (aml_node *t = rnode->parent; t && t != A.root; t = t->parent) {
        if (t->type != AML_DEVICE) continue;
        if (is_pci_root(t)) { root = t; break; }
        if (n < 16) chain[n++] = t;
    }
    *seg = 0; *bus = 0; *dev = 0; *fn = 0;
    if (root) { *seg = (u16)ieval_int(root, "_SEG", 0); *bus = (u8)ieval_int(root, "_BBN", 0); }
    if (n == 0) {                                            /* the region sits in the host bridge itself */
        u64 adr = root ? ieval_int(root, "_ADR", 0) : 0;
        *dev = (u8)(adr >> 16); *fn = (u8)adr;
        return;
    }
    for (int i = n - 1; i >= 0; i--) {
        u64 adr = ieval_int(chain[i], "_ADR", 0);
        *dev = (u8)((adr >> 16) & 31); *fn = (u8)(adr & 7);
        if (i > 0) *bus = (u8)aml_os_pci_read(*seg, *bus, *dev, *fn, 0x19, 8);     /* through a bridge: its secondary bus */
    }
}

int region_access(aml_node *rnode, int write, u64 off, int width, u64 *v)
{
    aml_obj *r = rnode->obj;
    u64 addr = r->rgn.base + off;
    int sp = r->rgn.space;
    if (sp < 16 && A.handler[sp].fn) {
        if (A.handler[sp].fn(A.handler[sp].ctx, rnode, write, addr, width, v)) { aml_fail("address space %d handler failed at 0x%llx", sp, addr); return -1; }
        return 0;
    }
    switch (sp) {
    case AML_SPACE_MEM:
        if (write) aml_os_mem_write(addr, width, *v); else *v = aml_os_mem_read(addr, width);
        return 0;
    case AML_SPACE_IO:
        if (write) aml_os_io_write((u32)addr, width, *v); else *v = aml_os_io_read((u32)addr, width);
        return 0;
    case AML_SPACE_PCI: {
        u16 seg; u8 bus, dev, fn;
        pci_location(rnode, &seg, &bus, &dev, &fn);
        if (write) aml_os_pci_write(seg, bus, dev, fn, (u16)addr, width, *v); else *v = aml_os_pci_read(seg, bus, dev, fn, (u16)addr, width);
        return 0;
    }
    case AML_SPACE_CMOS:
        if (!write) *v = 0;
        for (int i = 0; i < width / 8; i++) {
            aml_os_io_write(0x70, 8, (addr + (u64)i) & 0x7F);
            if (write) aml_os_io_write(0x71, 8, (*v >> (8 * i)) & 0xFF); else *v |= aml_os_io_read(0x71, 8) << (8 * i);
        }
        return 0;
    default: {
        static u32 warned;
        if (sp < 32 && !(warned & (1u << sp))) {
            warned |= 1u << sp;
            aml_os_log("[acpi] address space %d has no handler: reads give 0, writes are dropped (%s)\n", sp, aml_name(rnode));
        }
        if (!write) *v = 0;
        return 0;
    }
    }
}

static int access_bits(aml_obj *f)
{
    int sp = -1;
    if (f->fld.kind != 1 && f->fld.region && f->fld.region->obj) sp = f->fld.region->obj->rgn.space;
    if (sp == AML_SPACE_EC || sp == AML_SPACE_SMBUS || sp == AML_SPACE_CMOS) return 8;
    switch (f->fld.flags & 0x0F) {
    case 2: return 16;
    case 3: return 32;
    case 4: return 64;
    }
    return 8;
}

static int field_write_int(aml_ctx *c, aml_node *fnode, u64 v)
{
    aml_obj *o = aml_new_int(v);
    if (!o) return -1;
    int r = field_write(c, fnode, o);
    aml_unref(o);
    return r;
}

/* one unit (W bits at unit index u) of a field's storage */
static int unit_access(aml_ctx *c, aml_obj *f, int write, u64 u, int W, u64 *v)
{
    switch (f->fld.kind) {
    case 0: return region_access(f->fld.region, write, u * (u64)(W / 8), W, v);
    case 2:
        if (field_write_int(c, f->fld.bank, f->fld.bankval)) return -1;
        return region_access(f->fld.region, write, u * (u64)(W / 8), W, v);
    case 1: {
        if (field_write_int(c, f->fld.index, u * (u64)(W / 8))) return -1;
        if (write) return field_write_int(c, f->fld.data, *v);
        aml_obj *d = field_read(c, f->fld.data);
        if (!d) return -1;
        int r = to_int(d, v);
        aml_unref(d);
        return r;
    }
    }
    return -1;
}

static int serial_space(aml_obj *f)
{
    if (f->fld.kind == 1 || !f->fld.region || !f->fld.region->obj) return 0;
    int sp = f->fld.region->obj->rgn.space;
    return (sp == AML_SPACE_SMBUS || sp == AML_SPACE_IPMI || sp == AML_SPACE_GSBUS) && (f->fld.flags & 0x0F) == 5;
}

aml_obj *field_read(aml_ctx *c, aml_node *fnode)
{
    aml_obj *f = fnode->obj;
    if (!f || f->type != AML_FIELD) { aml_fail("%s is not a field", aml_name(fnode)); return NULL; }
    u32 bits = f->fld.bitlen;
    if (serial_space(f)) {
        /* SMBus / GenericSerialBus buffer protocol: status, length, data. No bus driver behind AML yet: an empty transfer. */
        u64 dummy = 0;
        region_access(f->fld.region, 0, 0, 8, &dummy);
        return aml_new_buf(NULL, 2u + (f->fld.attrib_len ? f->fld.attrib_len : 32u));
    }
    if (bits == 0 || bits > 0x80000) { aml_fail("field %s has %u bits", aml_name(fnode), bits); return NULL; }
    int W = access_bits(f);
    u32 nbytes = (bits + 7) / 8;
    u8 small[8] = { 0 };
    u8 *out = nbytes <= 8 ? small : kzalloc(nbytes);
    if (!out) { aml_fail("out of memory"); return NULL; }
    int locked = (f->fld.flags & 0x10) && aml_os_global_lock(1) == 0;
    u64 first = f->fld.bitoff / (u32)W, last = ((u64)f->fld.bitoff + bits - 1) / (u32)W;
    for (u64 u = first; u <= last && !A.err; u++) {
        u64 v = 0;
        if (unit_access(c, f, 0, u, W, &v)) { if (!A.err) aml_fail("field %s: read failed", aml_name(fnode)); break; }
        u64 ubit = u * (u64)W;
        u64 lo = ubit > f->fld.bitoff ? ubit : f->fld.bitoff;
        u64 hi = ubit + (u64)W < (u64)f->fld.bitoff + bits ? ubit + (u64)W : (u64)f->fld.bitoff + bits;
        for (u64 b = lo; b < hi; b++)
            if ((v >> (b - ubit)) & 1) { u64 d = b - f->fld.bitoff; out[d >> 3] |= (u8)(1u << (d & 7)); }
    }
    if (locked) aml_os_global_lock(0);
    aml_obj *r = NULL;
    if (!A.err) {
        if (bits <= (A.int64 ? 64u : 32u)) { u64 v = 0; memcpy(&v, out, nbytes); r = aml_new_int(v); }
        else r = aml_new_buf(out, nbytes);
    }
    if (out != small) kfree(out);
    return r;
}

int field_write(aml_ctx *c, aml_node *fnode, aml_obj *val)
{
    aml_obj *f = fnode->obj;
    if (!f || f->type != AML_FIELD) { aml_fail("%s is not a field", aml_name(fnode)); return -1; }
    u32 bits = f->fld.bitlen;
    if (serial_space(f)) { u64 dummy = 0; region_access(f->fld.region, 1, 0, 8, &dummy); return 0; }
    if (bits == 0 || bits > 0x80000) { aml_fail("field %s has %u bits", aml_name(fnode), bits); return -1; }
    int W = access_bits(f);
    u32 nbytes = (bits + 7) / 8;
    u8 small[8] = { 0 };
    u8 *src = nbytes <= 8 ? small : kzalloc(nbytes);
    if (!src) { aml_fail("out of memory"); return -1; }
    if (val->type == AML_BUF || val->type == AML_STR) {
        aml_obj *b = to_buf(val);
        if (b) memcpy(src, b->buf.ptr, b->buf.len < nbytes ? b->buf.len : nbytes);
        aml_unref(b);
    } else {
        u64 v;
        if (to_int(val, &v)) { if (src != small) kfree(src); aml_fail("cannot store a %d in field %s", val->type, aml_name(fnode)); return -1; }
        memcpy(src, &v, nbytes < 8 ? nbytes : 8);
    }
    int rule = (f->fld.flags >> 5) & 3;
    int locked = (f->fld.flags & 0x10) && aml_os_global_lock(1) == 0;
    u64 first = f->fld.bitoff / (u32)W, last = ((u64)f->fld.bitoff + bits - 1) / (u32)W;
    for (u64 u = first; u <= last && !A.err; u++) {
        u64 ubit = u * (u64)W;
        u64 lo = ubit > f->fld.bitoff ? ubit : f->fld.bitoff;
        u64 hi = ubit + (u64)W < (u64)f->fld.bitoff + bits ? ubit + (u64)W : (u64)f->fld.bitoff + bits;
        u64 full = W == 64 ? ~0ull : ((1ull << W) - 1);
        u64 mask = 0, v = 0;
        for (u64 b = lo; b < hi; b++) {
            mask |= 1ull << (b - ubit);
            u64 d = b - f->fld.bitoff;
            if ((src[d >> 3] >> (d & 7)) & 1) v |= 1ull << (b - ubit);
        }
        if (mask != full) {
            u64 old = 0;
            if (rule == 0) { if (unit_access(c, f, 0, u, W, &old)) break; }
            else if (rule == 1) old = full;
            v |= old & ~mask;
        }
        if (unit_access(c, f, 1, u, W, &v)) { if (!A.err) aml_fail("field %s: write failed", aml_name(fnode)); break; }
    }
    if (locked) aml_os_global_lock(0);
    if (src != small) kfree(src);
    return A.err ? -1 : 0;
}

/* ---- buffer fields (CreateField, CreateByteField ...) ---------------------------------- */
aml_obj *buffield_read(aml_obj *bf)
{
    aml_obj *b = bf->bf.buf;
    u32 bits = bf->bf.bitlen, off = bf->bf.bitoff;
    if ((u64)off + bits > (u64)b->buf.len * 8) { aml_fail("buffer field outside its buffer"); return NULL; }
    u32 nbytes = (bits + 7) / 8;
    aml_obj *r = aml_new_buf(NULL, nbytes < 8 ? 8 : nbytes);
    if (!r) return NULL;
    for (u32 i = 0; i < bits; i++)
        if ((b->buf.ptr[(off + i) >> 3] >> ((off + i) & 7)) & 1) r->buf.ptr[i >> 3] |= (u8)(1u << (i & 7));
    if (bits <= (A.int64 ? 64u : 32u)) {
        u64 v;
        memcpy(&v, r->buf.ptr, 8);
        aml_unref(r);
        return aml_new_int(v);
    }
    r->buf.len = nbytes;
    return r;
}

int buffield_write(aml_obj *bf, aml_obj *val)
{
    aml_obj *b = bf->bf.buf;
    u32 bits = bf->bf.bitlen, off = bf->bf.bitoff;
    if ((u64)off + bits > (u64)b->buf.len * 8) { aml_fail("buffer field outside its buffer"); return -1; }
    if (b->flags & OBJF_STATIC) {
        u8 *d = kmalloc(b->buf.len ? b->buf.len : 1);
        if (!d) { aml_fail("out of memory"); return -1; }
        memcpy(d, b->buf.ptr, b->buf.len); b->buf.ptr = d; b->flags &= (u8)~OBJF_STATIC;
    }
    u8 tmp[8] = { 0 };
    const u8 *src = tmp;
    u32 srclen = 8;
    aml_obj *sb = NULL;
    if (val->type == AML_BUF || val->type == AML_STR) { sb = to_buf(val); if (!sb) return -1; src = sb->buf.ptr; srclen = sb->buf.len; }
    else { u64 v; if (to_int(val, &v)) { aml_fail("cannot store a %d in a buffer field", val->type); return -1; } memcpy(tmp, &v, 8); }
    for (u32 i = 0; i < bits; i++) {
        int bit = (i >> 3) < srclen ? (src[i >> 3] >> (i & 7)) & 1 : 0;
        u8 *d = &b->buf.ptr[(off + i) >> 3];
        if (bit) *d |= (u8)(1u << ((off + i) & 7)); else *d &= (u8)~(1u << ((off + i) & 7));
    }
    aml_unref(sb);
    return 0;
}
