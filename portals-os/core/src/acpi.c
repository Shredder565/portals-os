/*
 * acpi.c - the ACPI tables we need, power off and restart.
 *
 * RSDP (from UEFI) -> XSDT (or RSDT on old machines) -> the tables:
 *   FADT ("FACP"): power-management I/O ports, the PM timer, the reset
 *                  register, and where the DSDT is;
 *   MADT ("APIC"): local APIC and I/O APIC addresses, and how ISA
 *                  interrupts are wired to the I/O APIC;
 *   DSDT:          the \_S5 package that says what to write to PM1a_CNT to
 *                  switch the machine off. We do not run AML; like many
 *                  small systems we just find the bytes of "Name (_S5_,
 *                  Package () { a, b, ... })" and read the first two numbers.
 *
 * Power off:  PM1a_CNT (and PM1b_CNT) = SLP_TYP << 10 | SLP_EN.
 * Restart:    the FADT reset register, then the keyboard controller's
 *             reset line (command 0xFE).
 * If both fail, main.c falls back to UEFI runtime services ResetSystem.
 */
#include "core.h"

u64 acpi_lapic_base, acpi_ioapic_base, acpi_mcfg_base;
u8  acpi_mcfg_bus_start, acpi_mcfg_bus_end;
u32 acpi_cpu_apic_ids[MAX_CPUS];
int acpi_n_cpus;
u32 acpi_ioapic_gsi_base;
u16 acpi_pm_timer_port;
int acpi_pm_timer_32bit, acpi_has_8042 = 1;

static u32 pm1a_cnt, pm1b_cnt, smi_cmd;
static u8  acpi_enable_val, reset_space, reset_value;
static u64 reset_addr;
static int s5_found, reset_ok;
static u16 slp_typa, slp_typb;

#define MAX_ISO 16
static struct { u8 irq; u32 gsi; u16 flags; } iso[MAX_ISO];
static int n_iso;

typedef struct __attribute__((packed)) {
    char sig[4]; u32 length; u8 rev, checksum; char oem[6], oem_table[8];
    u32 oem_rev, creator, creator_rev;
} sdt_header;

static int checksum_ok(const void *p, size_t n)
{
    u8 s = 0;
    for (size_t i = 0; i < n; i++) s += ((const u8 *)p)[i];
    return s == 0;
}

/* Read a little-endian field from a table at a byte offset. */
static u64 f64(const u8 *t, int o) { u64 v; memcpy(&v, t + o, 8); return v; }
static u32 f32(const u8 *t, int o) { u32 v; memcpy(&v, t + o, 4); return v; }
static u16 f16(const u8 *t, int o) { u16 v; memcpy(&v, t + o, 2); return v; }

/* AML: a PkgLength is 1-4 bytes; skip it. */
static const u8 *skip_pkglen(const u8 *p) { return p + 1 + (*p >> 6); }

/* AML: read one small integer (ZeroOp, OneOp, BytePrefix, WordPrefix). */
static const u8 *aml_int(const u8 *p, u16 *v)
{
    switch (*p) {
    case 0x00: *v = 0; return p + 1;
    case 0x01: *v = 1; return p + 1;
    case 0x0A: *v = p[1]; return p + 2;
    case 0x0B: *v = (u16)(p[1] | p[2] << 8); return p + 3;
    default: *v = *p; return p + 1;          /* some firmware writes the raw byte */
    }
}

static void parse_dsdt(const u8 *dsdt)
{
    u32 len = ((const sdt_header *)dsdt)->length;
    for (u32 i = sizeof(sdt_header); i + 8 < len; i++) {
        if (memcmp(dsdt + i, "_S5_", 4) != 0) continue;
        /* Must be "NameOp _S5_" (0x08, possibly with a root '\' prefix) followed by PackageOp (0x12). */
        if (!(dsdt[i - 1] == 0x08 || (dsdt[i - 2] == 0x08 && dsdt[i - 1] == '\\')) || dsdt[i + 4] != 0x12) continue;
        const u8 *p = skip_pkglen(dsdt + i + 5);
        p++;                                       /* NumElements */
        p = aml_int(p, &slp_typa);
        aml_int(p, &slp_typb);
        s5_found = 1;
        return;
    }
}

static void parse_fadt(const u8 *t)
{
    u32 len = ((const sdt_header *)t)->length;
    smi_cmd = f32(t, 48);
    acpi_enable_val = t[52];
    pm1a_cnt = f32(t, 64);
    pm1b_cnt = f32(t, 68);
    acpi_pm_timer_port = (u16)f32(t, 76);
    u32 flags = len >= 116 ? f32(t, 112) : 0;
    acpi_pm_timer_32bit = (flags >> 8) & 1;
    if (len >= 129 && (flags & (1 << 10))) {         /* RESET_REG_SUP */
        reset_space = t[116];
        reset_addr = f64(t, 120);
        reset_value = t[128];
        reset_ok = reset_addr != 0 && (reset_space == 0 || reset_space == 1);
    }
    if (((const sdt_header *)t)->rev >= 2 && len >= 112)
        acpi_has_8042 = (f16(t, 109) & 2) || !f16(t, 109);   /* IAPC_BOOT_ARCH bit 1 (0 = not filled in) */
    /* Prefer the 64-bit "X_" fields when they are present and use I/O ports. */
    if (len >= 184 && t[172] == 1 && f64(t, 176)) pm1a_cnt = (u32)f64(t, 176);
    if (len >= 220 && t[208] == 1 && f64(t, 212)) acpi_pm_timer_port = (u16)f64(t, 212);
    u64 dsdt = (len >= 148 && f64(t, 140)) ? f64(t, 140) : f32(t, 40);
    if (dsdt && !memcmp((void *)dsdt, "DSDT", 4)) parse_dsdt((const u8 *)dsdt);
}

static void parse_madt(const u8 *t)
{
    u32 len = ((const sdt_header *)t)->length;
    acpi_lapic_base = f32(t, 36);
    for (u32 o = 44; o + 2 <= len; o += t[o + 1]) {
        const u8 *e = t + o;
        if (e[1] < 2) break;
        if (e[0] == 0 && (f32(e, 4) & 1) && acpi_n_cpus < MAX_CPUS) acpi_cpu_apic_ids[acpi_n_cpus++] = e[3];   /* enabled CPU */
        else if (e[0] == 9 && (f32(e, 8) & 1) && acpi_n_cpus < MAX_CPUS) acpi_cpu_apic_ids[acpi_n_cpus++] = f32(e, 4);   /* x2APIC CPU */
        else if (e[0] == 1 && !acpi_ioapic_base) { acpi_ioapic_base = f32(e, 4); acpi_ioapic_gsi_base = f32(e, 8); }
        else if (e[0] == 2 && n_iso < MAX_ISO) { iso[n_iso].irq = e[3]; iso[n_iso].gsi = f32(e, 4); iso[n_iso].flags = f16(e, 8); n_iso++; }
        else if (e[0] == 5) acpi_lapic_base = f64(e, 4);
    }
}

u32 acpi_isa_irq(u32 irq, int *active_low, int *level)
{
    *active_low = 0; *level = 0;                    /* ISA default: edge, active high */
    for (int i = 0; i < n_iso; i++) {
        if (iso[i].irq != irq) continue;
        if ((iso[i].flags & 3) == 3) *active_low = 1;
        if (((iso[i].flags >> 2) & 3) == 3) *level = 1;
        return iso[i].gsi;
    }
    return irq;
}

void acpi_init(void)
{
    const u8 *rsdp = (const u8 *)boot.rsdp;
    if (!rsdp || memcmp(rsdp, "RSD PTR ", 8) || !checksum_ok(rsdp, 20)) {
        kprintf("[portals] ACPI: no tables found\n");
        return;
    }
    int xsdt = rsdp[15] >= 2 && f64(rsdp, 24);
    const u8 *root = (const u8 *)(xsdt ? f64(rsdp, 24) : f32(rsdp, 16));
    u32 len = ((const sdt_header *)root)->length;
    int esize = xsdt ? 8 : 4, n = (int)((len - sizeof(sdt_header)) / esize);
    for (int i = 0; i < n; i++) {
        const u8 *t = (const u8 *)(xsdt ? f64(root, 36 + i * 8) : f32(root, 36 + i * 4));
        if (!t) continue;
        if (!memcmp(t, "FACP", 4)) parse_fadt(t);
        else if (!memcmp(t, "APIC", 4)) parse_madt(t);
        else if (!memcmp(t, "MCFG", 4) && ((const sdt_header *)t)->length >= 44 + 16) {
            /* first allocation: base address, segment, start bus, end bus */
            if (f16(t, 44 + 8) == 0) { acpi_mcfg_base = f64(t, 44); acpi_mcfg_bus_start = t[44 + 10]; acpi_mcfg_bus_end = t[44 + 11]; }
        }
    }
    kprintf("[portals] ACPI %s: PM1a_CNT=0x%x, PM timer=0x%x, I/O APIC at 0x%llx, %d CPU(s), \\_S5 %s",
            xsdt ? "2.0+" : "1.0", pm1a_cnt, acpi_pm_timer_port, acpi_ioapic_base, acpi_n_cpus, s5_found ? "found" : "missing");
    if (s5_found) kprintf(" (SLP_TYP %u/%u)", slp_typa, slp_typb);
    kprintf("\n");
}

void acpi_poweroff(void)
{
    if (!pm1a_cnt || !s5_found) return;
    /* If the firmware left ACPI in "legacy mode", switch it on first. */
    if (!(inw((u16)pm1a_cnt) & 1) && smi_cmd && acpi_enable_val) {
        outb((u16)smi_cmd, acpi_enable_val);
        for (int i = 0; i < 300 && !(inw((u16)pm1a_cnt) & 1); i++) udelay(1000);
    }
    kprintf("[portals] ACPI power off (PM1a_CNT 0x%x, SLP_TYP %u)\n", pm1a_cnt, slp_typa);
    outw((u16)pm1a_cnt, (u16)((slp_typa << 10) | (1 << 13)));
    if (pm1b_cnt) outw((u16)pm1b_cnt, (u16)((slp_typb << 10) | (1 << 13)));
    udelay(200000);                                  /* give the hardware time to act */
}

void acpi_reboot(void)
{
    if (reset_ok) {
        if (reset_space == 1) outb((u16)reset_addr, reset_value);
        else *(volatile u8 *)reset_addr = reset_value;
        udelay(100000);
    }
    if (acpi_has_8042) {                             /* pulse the CPU reset line via the i8042 */
        for (int i = 0; i < 100000 && (inb(0x64) & 2); i++) ;
        outb(0x64, 0xFE);
        udelay(100000);
    }
}
