/*
 * acpi_ev.c - ACPI events: the FADT's registers, fixed events (power and
 * sleep buttons), general purpose events (GPE blocks 0 and 1 with their
 * \_GPE._Lxx / _Exx methods or a driver's handler), and the Notify queue.
 *
 * The SCI interrupt handler calls acpi_ev_sci(): it only latches what is
 * pending - fixed event status bits are cleared, an edge GPE's status bit is
 * cleared, a level GPE is masked (its status is cleared after its method
 * ran, then it is unmasked: the usual ACPI protocol). The worker thread then
 * calls acpi_ev_process(), which runs the methods and handlers and delivers
 * the Notify() values AML produced to the registered handlers.
 *
 * Hardware access goes through aml_os_io_* (ports), so the host tests run
 * this file against simulated PM1/GPE registers.
 */
#include "aml_int.h"
#include "acpi.h"

acpi_fadt_t acpi_fadt;

#define PM1_TMR    (1u << 0)
#define PM1_GBL    (1u << 5)
#define PM1_PWRBTN (1u << 8)
#define PM1_SLPBTN (1u << 9)
#define PM1_RTC    (1u << 10)
#define PM1_WAK    (1u << 15)

#define MAX_GPE 256
enum { G_NONE, G_LEVEL, G_EDGE, G_HANDLER };
static struct gpe { u8 type, enabled; aml_node *method; acpi_gpe_fn fn; void *ctx; } gpes[MAX_GPE];
static struct { u32 port; int bytes, base; } blk[2];
static volatile u8 gpe_pending[MAX_GPE];
static volatile u32 fixed_pending, any_pending;
static spinlock_t ev_lock = SPINLOCK_INIT;
static acpi_fixed_fn fixed_handler;
static acpi_ev_stats_t st;

#define NQ 64
static struct { aml_node *n; u32 v; } nq[NQ];
static u32 nq_head, nq_tail;
#define MAX_NH 32
static struct { aml_node *dev; acpi_notify_fn fn; void *ctx; } nh[MAX_NH];
static int n_nh;

static u32 gas_port(const u8 *g) { return (g[0] == 1 && rd64(g + 4)) ? (u32)rd64(g + 4) : 0; }

int acpi_parse_fadt(const u8 *t, acpi_fadt_t *f)
{
    memset(f, 0, sizeof *f);
    if (!t || memcmp(t, "FACP", 4)) return -1;
    u32 len = rd32(t + 4);
    if (len < 116) return -1;
    f->revision = t[8];
    f->facs = rd32(t + 36); f->dsdt = rd32(t + 40);
    f->sci_int = rd16(t + 46);
    f->smi_cmd = rd32(t + 48); f->acpi_enable = t[52]; f->acpi_disable = t[53];
    f->pm1a_evt = rd32(t + 56); f->pm1b_evt = rd32(t + 60);
    f->pm1a_cnt = rd32(t + 64); f->pm1b_cnt = rd32(t + 68);
    f->pm_tmr = rd32(t + 76);
    f->gpe0_blk = rd32(t + 80); f->gpe1_blk = rd32(t + 84);
    f->pm1_evt_len = t[88]; f->pm1_cnt_len = t[89];
    f->gpe0_len = t[92]; f->gpe1_len = t[93]; f->gpe1_base = t[94];
    f->flags = rd32(t + 112);
    if (len >= 140 && rd64(t + 132)) f->facs = rd64(t + 132);
    if (len >= 148 && rd64(t + 140)) f->dsdt = rd64(t + 140);
    /* the 64-bit "X_" blocks win when they are I/O ports */
    if (len >= 160 && gas_port(t + 148)) f->pm1a_evt = gas_port(t + 148);
    if (len >= 172 && gas_port(t + 160)) f->pm1b_evt = gas_port(t + 160);
    if (len >= 184 && gas_port(t + 172)) f->pm1a_cnt = gas_port(t + 172);
    if (len >= 196 && gas_port(t + 184)) f->pm1b_cnt = gas_port(t + 184);
    if (len >= 232 && gas_port(t + 220)) f->gpe0_blk = gas_port(t + 220);
    if (len >= 244 && gas_port(t + 232)) f->gpe1_blk = gas_port(t + 232);
    f->valid = 1;
    return 0;
}

/* ---- PM1 ---------------------------------------------------------------------------- */
static u32 pm1_read(int enable)
{
    acpi_fadt_t *f = &acpi_fadt;
    u32 half = f->pm1_evt_len / 2u, v = 0;
    if (!half) return 0;
    if (f->pm1a_evt) v |= (u32)aml_os_io_read(f->pm1a_evt + (enable ? half : 0), 16);
    if (f->pm1b_evt) v |= (u32)aml_os_io_read(f->pm1b_evt + (enable ? half : 0), 16);
    return v;
}

static void pm1_write(int enable, u32 v)
{
    acpi_fadt_t *f = &acpi_fadt;
    u32 half = f->pm1_evt_len / 2u;
    if (!half) return;
    if (f->pm1a_evt) aml_os_io_write(f->pm1a_evt + (enable ? half : 0), 16, v);
    if (f->pm1b_evt) aml_os_io_write(f->pm1b_evt + (enable ? half : 0), 16, v);
}

/* ---- GPE registers -------------------------------------------------------------------- */
static int gpe_locate(int gpe, u32 *sts, u32 *en, u8 *bit)
{
    for (int b = 0; b < 2; b++) {
        if (!blk[b].port || gpe < blk[b].base || gpe >= blk[b].base + blk[b].bytes * 8) continue;
        int i = gpe - blk[b].base;
        *sts = blk[b].port + (u32)(i / 8);
        *en = blk[b].port + (u32)blk[b].bytes + (u32)(i / 8);
        *bit = (u8)(1u << (i & 7));
        return 0;
    }
    return -1;
}

static void gpe_set_enable(int gpe, int on)
{
    u32 s, e; u8 bit;
    if (gpe_locate(gpe, &s, &e, &bit)) return;
    u64 f = spin_lock_irqsave(&ev_lock);                     /* the SCI handler changes the same byte */
    u8 v = (u8)aml_os_io_read(e, 8);
    aml_os_io_write(e, 8, on ? (v | bit) : (v & ~bit));
    spin_unlock_irqrestore(&ev_lock, f);
}

static void gpe_clear(int gpe)
{
    u32 s, e; u8 bit;
    if (!gpe_locate(gpe, &s, &e, &bit)) aml_os_io_write(s, 8, bit);
}

static int hexdig(char ch) { return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1; }

/* ---- Notify --------------------------------------------------------------------------- */
static void notify_cb(aml_node *n, u32 v, void *ctx)
{
    (void)ctx;
    u64 f = spin_lock_irqsave(&ev_lock);
    if (nq_head - nq_tail >= NQ) { st.dropped++; nq_tail++; }
    nq[nq_head % NQ].n = n; nq[nq_head % NQ].v = v;
    nq_head++;
    any_pending = 1;
    spin_unlock_irqrestore(&ev_lock, f);
}

int acpi_notify_register(aml_node *dev, acpi_notify_fn fn, void *ctx)
{
    if (n_nh >= MAX_NH) return -1;
    nh[n_nh].dev = dev; nh[n_nh].fn = fn; nh[n_nh].ctx = ctx;
    n_nh++;
    return 0;
}

void acpi_set_fixed_handler(acpi_fixed_fn fn) { fixed_handler = fn; }

int acpi_gpe_install(int gpe, acpi_gpe_fn fn, void *ctx)
{
    if (gpe < 0 || gpe >= MAX_GPE) return -1;
    u32 s, e; u8 bit;
    if (gpe_locate(gpe, &s, &e, &bit)) return -1;
    gpes[gpe].fn = fn; gpes[gpe].ctx = ctx; gpes[gpe].type = G_HANDLER;
    if (!gpes[gpe].enabled) { st.n_gpe_enabled++; gpes[gpe].enabled = 1; }
    gpe_clear(gpe);
    gpe_set_enable(gpe, 1);
    return 0;
}

/* ACPI mode: SCI_EN in PM1 control; ask the firmware (SMI) if it is still in legacy mode */
void acpi_mode_on(void)
{
    acpi_fadt_t *f = &acpi_fadt;
    if (f->pm1a_cnt && !(aml_os_io_read(f->pm1a_cnt, 16) & 1) && f->smi_cmd && f->acpi_enable) {
        aml_os_io_write(f->smi_cmd, 8, f->acpi_enable);
        for (int i = 0; i < 300 && !(aml_os_io_read(f->pm1a_cnt, 16) & 1); i++) aml_os_stall(1000);
    }
}

int acpi_ev_init(void)
{
    acpi_fadt_t *f = &acpi_fadt;
    memset(gpes, 0, sizeof gpes);
    memset(&st, 0, sizeof st);
    memset((void *)gpe_pending, 0, sizeof gpe_pending);
    fixed_pending = 0; any_pending = 0; nq_head = nq_tail = 0; n_nh = 0;
    blk[0].port = f->gpe0_blk; blk[0].bytes = f->gpe0_len / 2; blk[0].base = 0;
    blk[1].port = f->gpe1_blk; blk[1].bytes = f->gpe1_len / 2; blk[1].base = f->gpe1_base;
    if (f->flags & FADT_HW_REDUCED) { blk[0].port = blk[1].port = 0; }
    aml_set_notify_callback(notify_cb, NULL);

    acpi_mode_on();
    /* everything off and acknowledged */
    pm1_write(1, 0);
    pm1_write(0, 0xFFFF & ~0u);
    for (int b = 0; b < 2; b++)
        for (int i = 0; blk[b].port && i < blk[b].bytes; i++) {
            aml_os_io_write(blk[b].port + (u32)blk[b].bytes + (u32)i, 8, 0);
            aml_os_io_write(blk[b].port + (u32)i, 8, 0xFF);
        }
    /* \_GPE._Lxx / _Exx */
    aml_node *g = aml_find(NULL, "\\_GPE");
    for (aml_node *n = aml_child(g, NULL); n; n = aml_child(g, n)) {
        const char *nm = aml_name(n);
        if (aml_type(n) != AML_METHOD || nm[0] != '_' || (nm[1] != 'L' && nm[1] != 'E')) continue;
        int hi = hexdig(nm[2]), lo = hexdig(nm[3]);
        if (hi < 0 || lo < 0) continue;
        int num = hi * 16 + lo;
        u32 s, e; u8 bit;
        if (gpe_locate(num, &s, &e, &bit)) continue;
        gpes[num].type = nm[1] == 'L' ? G_LEVEL : G_EDGE;
        gpes[num].method = n;
        st.n_gpe++;
    }
    return 0;
}

void acpi_ev_enable(void)
{
    acpi_fadt_t *f = &acpi_fadt;
    for (int i = 0; i < MAX_GPE; i++)
        if (gpes[i].type == G_LEVEL || gpes[i].type == G_EDGE) {
            if (!gpes[i].enabled) st.n_gpe_enabled++;
            gpes[i].enabled = 1;
            gpe_clear(i);
            gpe_set_enable(i, 1);
        } else if (gpes[i].type == G_HANDLER) gpe_set_enable(i, 1);   /* (the EC's: off since acpi_sleep_prepare) */
    if (f->flags & FADT_HW_REDUCED) return;
    u32 en = PM1_GBL;
    if (!(f->flags & FADT_PWR_BUTTON)) en |= PM1_PWRBTN;
    if (!(f->flags & FADT_SLP_BUTTON)) en |= PM1_SLPBTN;
    pm1_write(0, PM1_PWRBTN | PM1_SLPBTN | PM1_GBL | PM1_RTC | PM1_WAK);
    pm1_write(1, en);
}

int acpi_ev_sci(void)
{
    int found = 0;
    u64 lf = spin_lock_irqsave(&ev_lock);
    st.sci++;
    u32 sts = pm1_read(0), en = pm1_read(1);
    u32 act = sts & (en | PM1_WAK) & (PM1_PWRBTN | PM1_SLPBTN | PM1_GBL | PM1_RTC);
    if (act) {
        pm1_write(0, act);                                   /* write 1 to clear */
        fixed_pending |= act;
        found = 1;
    }
    for (int b = 0; b < 2; b++) {
        if (!blk[b].port) continue;
        for (int i = 0; i < blk[b].bytes; i++) {
            u32 sp = blk[b].port + (u32)i, ep = blk[b].port + (u32)blk[b].bytes + (u32)i;
            u8 s = (u8)aml_os_io_read(sp, 8);
            if (!s) continue;
            u8 e = (u8)aml_os_io_read(ep, 8);
            u8 a = s & e;
            for (int bit = 0; a && bit < 8; bit++) {
                if (!((a >> bit) & 1)) continue;
                int num = blk[b].base + i * 8 + bit;
                struct gpe *g = &gpes[num];
                st.gpe[b]++;
                if (g->type == G_NONE) {                     /* nobody handles it: off, or it storms */
                    e &= (u8)~(1u << bit);
                    aml_os_io_write(ep, 8, e);
                    aml_os_io_write(sp, 8, (u64)(1u << bit));
                    continue;
                }
                if (g->type == G_LEVEL) { e &= (u8)~(1u << bit); aml_os_io_write(ep, 8, e); }   /* masked until handled */
                else aml_os_io_write(sp, 8, (u64)(1u << bit));
                gpe_pending[num] = 1;
                found = 1;
            }
        }
    }
    if (found) any_pending = 1;
    spin_unlock_irqrestore(&ev_lock, lf);
    return found;
}

int acpi_ev_pending(void) { return any_pending != 0; }

void acpi_ev_process(void)
{
    for (int round = 0; round < 16; round++) {
        u64 f = spin_lock_irqsave(&ev_lock);
        u32 fx = fixed_pending;
        fixed_pending = 0;
        any_pending = 0;
        spin_unlock_irqrestore(&ev_lock, f);
        int did = 0;
        if (fx) {
            did = 1;
            st.fixed++;
            if ((fx & PM1_PWRBTN) && fixed_handler) fixed_handler(ACPI_EV_POWER_BUTTON);
            if ((fx & PM1_SLPBTN) && fixed_handler) fixed_handler(ACPI_EV_SLEEP_BUTTON);
            if ((fx & PM1_RTC) && fixed_handler) fixed_handler(ACPI_EV_RTC);
        }
        for (int i = 0; i < MAX_GPE; i++) {
            if (!gpe_pending[i]) continue;
            gpe_pending[i] = 0;
            did = 1;
            struct gpe *g = &gpes[i];
            if (g->type == G_HANDLER && g->fn) g->fn(i, g->ctx);
            else if (g->method) { st.gpe_methods++; aml_eval(g->method, NULL, NULL, 0, NULL); }
            if (g->type == G_LEVEL) { gpe_clear(i); gpe_set_enable(i, 1); }
        }
        for (;;) {
            f = spin_lock_irqsave(&ev_lock);
            int have = nq_tail != nq_head;
            aml_node *n = NULL; u32 v = 0;
            if (have) { n = nq[nq_tail % NQ].n; v = nq[nq_tail % NQ].v; nq_tail++; }
            spin_unlock_irqrestore(&ev_lock, f);
            if (!have) break;
            did = 1;
            st.notifies++;
            int handled = 0;
            for (int k = 0; k < n_nh; k++)
                if (!nh[k].dev || nh[k].dev == n) { nh[k].fn(n, v, nh[k].ctx); handled = 1; }
            if (!handled && aml_debug) { char p[80]; aml_path(n, p, sizeof p); aml_os_log("[acpi] Notify(%s, 0x%x): no handler\n", p, v); }
        }
        if (!did) break;
    }
}

void acpi_ev_get_stats(acpi_ev_stats_t *s) { *s = st; }

/* ---- sleep states ----------------------------------------------------------------------- */
int acpi_sleep_prepare(int state, u16 *typa, u16 *typb)
{
    char name[8];
    fmt_snprintf(name, sizeof name, "\\_S%d_", state);
    aml_obj *pkg = NULL;
    if (aml_eval(NULL, name, NULL, 0, &pkg) < 0 || !pkg) return -1;
    u64 a = 0, b = 0;
    int bad = aml_pkg_int(pkg, 0, &a);
    if (aml_pkg_int(pkg, 1, &b)) b = a;
    aml_unref(pkg);
    if (bad) return -1;
    *typa = (u16)a; *typb = (u16)b;
    aml_obj *arg = aml_new_int((u64)state);
    if (aml_exists(NULL, "\\_PTS")) aml_eval(NULL, "\\_PTS", &arg, 1, NULL);
    if (aml_exists(NULL, "\\_SI._SST")) { aml_obj *z = aml_new_int(state == 5 ? 0 : 3); aml_eval(NULL, "\\_SI._SST", &z, 1, NULL); aml_unref(z); }
    aml_unref(arg);
    /* no more events: GPEs off and acknowledged, wake status cleared */
    for (int b2 = 0; b2 < 2; b2++)
        for (int i = 0; blk[b2].port && i < blk[b2].bytes; i++) {
            aml_os_io_write(blk[b2].port + (u32)blk[b2].bytes + (u32)i, 8, 0);
            aml_os_io_write(blk[b2].port + (u32)i, 8, 0xFF);
        }
    pm1_write(1, 0);
    pm1_write(0, PM1_WAK | PM1_PWRBTN | PM1_SLPBTN);
    return 0;
}

u32 acpi_pm1_status(void) { return pm1_read(0); }
void acpi_pm1_wake(u32 enable) { pm1_write(1, 0); pm1_write(0, PM1_WAK | PM1_PWRBTN | PM1_SLPBTN | PM1_RTC | PM1_GBL | PM1_TMR); if (enable) pm1_write(1, enable); }
void acpi_gpe_wake(int gpe, int on) { gpe_clear(gpe); gpe_set_enable(gpe, on); }
int acpi_gpe_status(int gpe)
{
    u32 s, e; u8 bit;
    return !gpe_locate(gpe, &s, &e, &bit) && (aml_os_io_read(s, 8) & bit);
}

void acpi_sleep_enter(u16 typa, u16 typb)
{
    acpi_fadt_t *f = &acpi_fadt;
    if (!f->pm1a_cnt) return;
    u32 a = (u32)aml_os_io_read(f->pm1a_cnt, 16) & ~(7u << 10) & ~(1u << 13);
    aml_os_io_write(f->pm1a_cnt, 16, a | ((u32)typa << 10));
    if (f->pm1b_cnt) aml_os_io_write(f->pm1b_cnt, 16, ((u32)aml_os_io_read(f->pm1b_cnt, 16) & ~(7u << 10) & ~(1u << 13)) | ((u32)typb << 10));
    aml_os_io_write(f->pm1a_cnt, 16, a | ((u32)typa << 10) | (1u << 13));
    if (f->pm1b_cnt) aml_os_io_write(f->pm1b_cnt, 16, ((u32)aml_os_io_read(f->pm1b_cnt, 16) & ~(7u << 10)) | ((u32)typb << 10) | (1u << 13));
}
