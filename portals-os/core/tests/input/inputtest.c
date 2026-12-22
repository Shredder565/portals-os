/*
 * inputtest.c - host tests of the laptop touchpad stack, which QEMU cannot
 * emulate:
 *
 *   1. hidparse.c on Microsoft's published Precision Touchpad sample report
 *      descriptor (ptp_desc.h) and on a USB wheel mouse descriptor;
 *   2. ptp.c: synthesised multi-finger reports -> pointer movement with
 *      acceleration, tap, two- and three-finger tap, two-finger scrolling
 *      (vertical, horizontal), click pad button, palm rejection, hybrid
 *      mode reports;
 *   3. dw_i2c.c + i2c.c against a register-level model of the DesignWare
 *      controller (FIFOs that take time, TX_ABRT on a NACK, LPSS reset);
 *   4. i2c_hid.c on top of it, talking to a model of a HID over I2C
 *      precision touchpad (HID descriptor, reset, report descriptor,
 *      GET/SET_REPORT, Input Mode 3, input reports);
 *   5. i2c_hid_acpi.c on a namespace compiled from touchpad.asl (PNP0C50,
 *      _DSM, I2cSerialBus, GpioInt / Interrupt).
 *
 *   inputtest touchpad.aml
 */
#include "host.h"
#include "hidparse.h"
#include "ptp.h"
#include "i2c/dw_i2c.h"
#include "i2c_hid.h"
#include "ptp_desc.h"

static int fails, passes;
#define CHECK(cond, ...) do { if (cond) passes++; else { fails++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- captured input events ---- */
#define MAXEV 4096
static input_event_t ev[MAXEV];
static int nev;
static void emit(void *ctx, const input_event_t *e) { (void)ctx; if (nev < MAXEV) ev[nev++] = *e; }
static void sum(int *dx, int *dy, int *wv, int *wh, int *clicks)
{
    *dx = *dy = *wv = *wh = *clicks = 0;
    u8 prev = 0;
    for (int i = 0; i < nev; i++) {
        *dx += ev[i].dx; *dy += ev[i].dy;
        if (ev[i].dz) { if (ev[i].pressed & INPUT_MOUSE_HWHEEL) *wh += ev[i].dz; else *wv += ev[i].dz; }
        if (ev[i].buttons & ~prev) (*clicks)++;
        prev = ev[i].buttons;
    }
}

/* ---- building touch reports of the sample descriptor ---- */
typedef struct { int conf, tip, id, x, y; } finger;
static u32 scan_time;
static int make_report(u8 *r, int slots, const finger *f, int nf, int count, int button)
{
    int k = 0;
    r[k++] = REPORTID_TOUCHPAD;
    for (int s = 0; s < slots; s++) {
        if (s < nf) {
            r[k++] = (u8)((f[s].conf ? 1 : 0) | (f[s].tip ? 2 : 0) | (f[s].id << 2));
            r[k++] = (u8)f[s].x; r[k++] = (u8)(f[s].x >> 8); r[k++] = (u8)f[s].y; r[k++] = (u8)(f[s].y >> 8);
        } else { memset(r + k, 0, 5); k += 5; }
    }
    r[k++] = (u8)scan_time; r[k++] = (u8)(scan_time >> 8);
    r[k++] = (u8)count;
    r[k++] = (u8)(button ? 1 : 0);
    return k;
}

static u64 now_ms = 1000;
static void frame(ptp_dev *p, const finger *f, int nf, int button)
{
    u8 r[40];
    now_ms += 8; scan_time += 80;                              /* 125 reports a second */
    int n = make_report(r, 5, f, nf, nf, button);
    ptp_report(p, r, n, now_ms);
}
static void lift(ptp_dev *p, finger *f, int nf)
{
    for (int i = 0; i < nf; i++) f[i].tip = 0;
    frame(p, f, nf, 0);
    frame(p, NULL, 0, 0);
    now_ms += 400; scan_time += 4000;                          /* a pause between gestures */
}

static void test_parser(void)
{
    static hid_desc d;
    int n = hid_parse(ptp_sample_desc, sizeof ptp_sample_desc, &d);
    CHECK(n > 0 && d.uses_ids && !d.truncated, "the sample descriptor parses (%d fields)", n);
    CHECK(d.napp == 3 && d.app[0] == HID_U_TOUCHPAD && d.app[1] == HID_U_CONFIG && d.app[2] == HID_U_MOUSE, "three application collections: touch pad, configuration, mouse");
    CHECK(hid_report_bytes(&d, HID_INPUT, REPORTID_TOUCHPAD) == 29, "touch report: 29 bytes (%d)", hid_report_bytes(&d, HID_INPUT, REPORTID_TOUCHPAD));
    CHECK(hid_report_bytes(&d, HID_FEATURE, REPORTID_PTPHQA) == 256 && hid_report_bytes(&d, HID_FEATURE, REPORTID_MAX_COUNT) == 1 &&
          hid_report_bytes(&d, HID_FEATURE, REPORTID_FEATURE) == 1 && hid_report_bytes(&d, HID_INPUT, REPORTID_MOUSE) == 5, "feature and mouse report sizes");
    int tips = 0;
    const hid_field *x2 = NULL;
    for (int i = 0; i < d.n; i++) {
        if (d.f[i].usage == HID_U_TIP) tips++;
        if (d.f[i].usage == HID_U_X && d.f[i].type == HID_INPUT && d.f[i].report_id == REPORTID_TOUCHPAD && d.f[i].bitoff == 5 * 8 + 8) x2 = &d.f[i];
    }
    CHECK(tips == 5, "five finger collections (%d tip switches)", tips);
    CHECK(x2 && x2->bits == 16 && x2->lmax == 4095 && x2->pmax == 400 && x2->unit == 0x13 && x2->unit_exp == -2 && x2->coll_usage == HID_U_FINGER && x2->app == HID_U_TOUCHPAD,
          "X of the second finger: bits 48..63, 0..4095, 4.00 inches");
    const hid_field *f = hid_find(&d, HID_U_SCAN_TIME, HID_INPUT, REPORTID_TOUCHPAD, 0);
    CHECK(f && f->bitoff == 200 && f->bits == 16 && f->lmax == 65535, "scan time at byte 25");
    f = hid_find(&d, HID_U_CONTACT_CNT, HID_INPUT, -1, 0);
    CHECK(f && f->bitoff == 216 && f->bits == 8, "contact count at byte 27");
    f = hid_find(&d, HID_U_BUTTON(1), HID_INPUT, REPORTID_TOUCHPAD, 0);
    CHECK(f && f->bitoff == 224 && f->bits == 1, "button 1 at byte 28");
    f = hid_find(&d, HID_U_INPUT_MODE, HID_FEATURE, -1, 0);
    CHECK(f && f->report_id == REPORTID_FEATURE && f->app == HID_U_CONFIG && f->bits == 8, "Input Mode feature in the configuration collection");
    f = hid_find(&d, HID_U_X, HID_INPUT, REPORTID_MOUSE, 0);
    CHECK(f && (f->flags & HID_F_REL) && f->app == HID_U_MOUSE && f->bitoff == 8, "the mouse collection's relative X");
    u8 r[8] = { 0 };
    hid_field s = { 0 }; s.bitoff = 3; s.bits = 7; s.flags = HID_F_SIGNED;
    hid_put(r, 8, &s, (u32)-5);
    CHECK(hid_get(r, 8, &s) == -5 && (r[0] & 7) == 0, "hid_put / hid_get of an unaligned signed field");

    /* a USB wheel mouse (QEMU's usb-mouse descriptor) */
    static const u8 mouse[] = { 0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05,
        0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x03, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x03,
        0x81, 0x06, 0xc0, 0xc0 };
    n = hid_parse(mouse, sizeof mouse, &d);
    const hid_field *w = hid_find(&d, HID_U_WHEEL, HID_INPUT, -1, 0), *b3 = hid_find(&d, HID_U_BUTTON(3), HID_INPUT, -1, 0);
    CHECK(n == 8 && !d.uses_ids && w && w->bitoff == 24 && (w->flags & HID_F_REL) && (w->flags & HID_F_SIGNED) && b3 && b3->bitoff == 2, "a USB wheel mouse: 5 buttons, X, Y, wheel (%d fields)", n);
    u8 mr[4] = { 0x04, 0xFE, 0x03, 0xFF };
    CHECK(hid_get(mr, 4, hid_find(&d, HID_U_X, HID_INPUT, -1, 0)) == -2 && hid_get(mr, 4, w) == -1 && hid_get(mr, 4, b3) == 1, "values of a mouse report");
    static const u8 broken[] = { 0x05, 0x0d, 0x09, 0x05, 0xa1, 0x01, 0x26, 0xff };
    CHECK(hid_parse(broken, sizeof broken, &d) < 0, "a truncated descriptor is refused");
    static ptp_dev p;
    CHECK(ptp_init(&p, mouse, sizeof mouse, emit, NULL) < 0, "a mouse is not a precision touchpad");
}

static void test_gestures(void)
{
    static ptp_dev p;
    int dx, dy, wv, wh, clicks;
    CHECK(ptp_init(&p, ptp_sample_desc, sizeof ptp_sample_desc, emit, NULL) == 0, "ptp_init accepts the sample descriptor");
    CHECK(p.nslots == 5 && p.report_id == REPORTID_TOUCHPAD && p.count && p.scan && p.btn[0] && p.f_mode && p.f_max, "5 finger slots, count, scan time, button, features");
    CHECK(p.size_x_um == 101600 && p.size_y_um == 69850, "physical size 101.6 x 69.85 mm (%d x %d um)", p.size_x_um, p.size_y_um);
    u8 fr[8]; int id = -1;
    int n = ptp_input_mode_report(&p, 3, fr, sizeof fr, &id);
    CHECK(n == 2 && id == REPORTID_FEATURE && fr[0] == REPORTID_FEATURE && fr[1] == 3, "Input Mode feature report: [04 03]");
    n = ptp_selective_report(&p, fr, sizeof fr, &id);
    CHECK(n == 2 && id == REPORTID_FUNCTION_SWITCH && fr[1] == 3, "surface + button switch feature report: [05 03]");
    u8 caps[2] = { REPORTID_MAX_COUNT, 0x05 };
    ptp_caps_report(&p, caps, 2);
    CHECK(p.max_contacts == 5 && p.clickpad, "contact count maximum 5, click pad");

    /* 1. a slow stroke to the right: 4 units (0.1 mm) per 8 ms = 12 mm/s, 6 mm in all */
    finger f[3] = { { 1, 1, 0, 1000, 1000 } };
    nev = 0;
    for (int i = 0; i < 60; i++) { frame(&p, f, 1, 0); f[0].x += 4; }
    lift(&p, f, 1);
    sum(&dx, &dy, &wv, &wh, &clicks);
    int slow = dx;
    CHECK(dx >= 20 && dx <= 45 && dy == 0 && !clicks && !wv, "slow stroke: 6 mm -> %d pixels, straight, no click", dx);
    /* 2. a fast one: 80 units (2 mm) per 8 ms = 248 mm/s, 40 mm in all */
    f[0] = (finger){ 1, 1, 0, 500, 1000 };
    nev = 0;
    for (int i = 0; i < 20; i++) { frame(&p, f, 1, 0); f[0].x += 80; }
    lift(&p, f, 1);
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(dx >= 1100 && dx <= 1500 && !clicks, "fast stroke: 40 mm -> %d pixels", dx);
    CHECK(dx * 6 > slow * 40 * 4, "acceleration: the fast stroke moves more than 4 times as far per mm (%d px / 40 mm against %d px / 6 mm)", dx, slow);
    /* diagonal up-left: signs */
    f[0] = (finger){ 1, 1, 1, 2000, 2000 };
    nev = 0;
    for (int i = 0; i < 40; i++) { frame(&p, f, 1, 0); f[0].x -= 10; f[0].y -= 15; }
    lift(&p, f, 1);
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(dx < -20 && dy < -20 && !clicks, "up and to the left: (%d, %d)", dx, dy);

    /* 3. tap */
    f[0] = (finger){ 1, 1, 0, 2000, 1500 };
    nev = 0;
    for (int i = 0; i < 5; i++) frame(&p, f, 1, 0);
    lift(&p, f, 1);
    CHECK(nev == 2 && ev[0].buttons == 1 && ev[1].buttons == 0 && !ev[0].dx && p.n_taps == 1, "tap -> left click (%d events)", nev);
    /* a tap with a little jitter still counts */
    f[0] = (finger){ 1, 1, 0, 2000, 1500 };
    nev = 0;
    for (int i = 0; i < 6; i++) { frame(&p, f, 1, 0); f[0].x += (i & 1) ? 6 : -5; }
    lift(&p, f, 1);
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(clicks == 1 && dx == 0 && dy == 0, "a tap with 0.2 mm of jitter is a click and does not move the pointer");
    /* 4. resting a finger is not a tap */
    f[0] = (finger){ 1, 1, 0, 2000, 1500 };
    nev = 0;
    for (int i = 0; i < 40; i++) frame(&p, f, 1, 0);
    lift(&p, f, 1);
    CHECK(nev == 0, "a finger resting 320 ms is not a tap");
    /* 5. a short flick is movement, not a tap */
    f[0] = (finger){ 1, 1, 0, 2000, 1500 };
    nev = 0;
    for (int i = 0; i < 8; i++) { frame(&p, f, 1, 0); f[0].x += 30; }
    lift(&p, f, 1);
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(!clicks && dx > 0, "a 6 mm flick moves the pointer and does not click");

    /* 6. two-finger tap */
    f[0] = (finger){ 1, 1, 0, 1500, 1500 }; f[1] = (finger){ 1, 1, 1, 2300, 1500 };
    nev = 0;
    frame(&p, f, 1, 0);                                          /* the fingers never land in the same scan */
    for (int i = 0; i < 6; i++) frame(&p, f, 2, 0);
    lift(&p, f, 2);
    CHECK(nev == 2 && ev[0].buttons == 2 && ev[1].buttons == 0 && p.n_rtaps == 1, "two-finger tap -> right click");
    /* three-finger tap */
    f[0] = (finger){ 1, 1, 0, 1500, 1500 }; f[1] = (finger){ 1, 1, 1, 2300, 1500 }; f[2] = (finger){ 1, 1, 2, 3000, 1500 };
    nev = 0;
    for (int i = 0; i < 6; i++) frame(&p, f, 3, 0);
    lift(&p, f, 3);
    CHECK(nev == 2 && ev[0].buttons == 4, "three-finger tap -> middle click");

    /* 7. two-finger scrolling: fingers move down 20 units (0.34 mm) per frame, 13.6 mm */
    f[0] = (finger){ 1, 1, 0, 1500, 800 }; f[1] = (finger){ 1, 1, 1, 2300, 820 };
    nev = 0;
    for (int i = 0; i < 40; i++) { frame(&p, f, 2, 0); f[0].y += 20; f[1].y += 20; f[0].x += (i & 1); }
    lift(&p, f, 2);
    sum(&dx, &dy, &wv, &wh, &clicks);
    int all40 = 1, hires = 1;
    for (int i = 0; i < nev; i++) { if (ev[i].dz % 40) all40 = 0; if (!(ev[i].pressed & INPUT_MOUSE_HIRES)) hires = 0; }
    CHECK(wv >= 320 && wv <= 420 && wh == 0 && dx == 0 && dy == 0 && !clicks, "two fingers down 13.6 mm: wheel +%d (the content follows the fingers), no pointer movement, no click", wv);
    CHECK(all40 && hires && nev >= 8, "scrolling arrives smoothly: %d steps of 40 (a line), flagged high-resolution", nev);
    /* 8. up */
    f[0] = (finger){ 1, 1, 0, 1500, 2800 }; f[1] = (finger){ 1, 1, 1, 2300, 2820 };
    nev = 0;
    for (int i = 0; i < 40; i++) { frame(&p, f, 2, 0); f[0].y -= 20; f[1].y -= 20; }
    lift(&p, f, 2);
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(wv <= -320 && wh == 0, "two fingers up: wheel %d", wv);
    /* 9. horizontal: to the right */
    f[0] = (finger){ 1, 1, 0, 1000, 1500 }; f[1] = (finger){ 1, 1, 1, 1000, 2300 };
    nev = 0;
    for (int i = 0; i < 40; i++) { frame(&p, f, 2, 0); f[0].x += 16; f[1].x += 16; }
    lift(&p, f, 2);
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(wh <= -320 && wv == 0 && dx == 0, "two fingers to the right: horizontal wheel %d (WM_MOUSEHWHEEL), nothing vertical", wh);
    /* the axis stays locked when the stroke drifts */
    f[0] = (finger){ 1, 1, 0, 1500, 800 }; f[1] = (finger){ 1, 1, 1, 2300, 820 };
    nev = 0;
    for (int i = 0; i < 40; i++) { frame(&p, f, 2, 0); f[0].y += 20; f[1].y += 20; if (i > 15) { f[0].x += 25; f[1].x += 25; } }
    lift(&p, f, 2);
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(wv > 300 && wh == 0, "a vertical scroll that drifts sideways stays vertical");

    /* 10. the click pad's button */
    f[0] = (finger){ 1, 1, 0, 2000, 2000 };
    nev = 0;
    for (int i = 0; i < 3; i++) frame(&p, f, 1, 0);
    for (int i = 0; i < 10; i++) { frame(&p, f, 1, 1); f[0].x += 20; }          /* pressed, dragging */
    frame(&p, f, 1, 0);
    lift(&p, f, 1);
    sum(&dx, &dy, &wv, &wh, &clicks);
    int dragged = 0;
    for (int i = 0; i < nev; i++) if (ev[i].dx > 0 && ev[i].buttons == 1) dragged = 1;
    CHECK(clicks == 1 && ev[0].buttons == 1 && dragged && ev[nev - 1].buttons == 0, "click pad: press, drag with the button held, release (one click, no tap on top)");
    f[0] = (finger){ 1, 1, 0, 1500, 2000 }; f[1] = (finger){ 1, 1, 1, 2300, 2000 };
    nev = 0;
    for (int i = 0; i < 3; i++) frame(&p, f, 2, 0);
    for (int i = 0; i < 5; i++) frame(&p, f, 2, 1);
    frame(&p, f, 2, 0);
    lift(&p, f, 2);
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(clicks == 1 && ev[0].buttons == 2 && ev[nev - 1].buttons == 0, "click pad pressed with two fingers -> right button");

    /* 11. a palm (confidence 0) */
    f[0] = (finger){ 0, 1, 2, 300, 2500 };
    nev = 0;
    for (int i = 0; i < 30; i++) { frame(&p, f, 1, 0); f[0].x += 30; }
    lift(&p, f, 1);
    CHECK(nev == 0 && p.n_palm == 1, "a palm (confidence 0) moves nothing and clicks nothing");
    /* a palm resting while a finger works */
    f[0] = (finger){ 1, 1, 0, 1000, 1000 }; f[1] = (finger){ 0, 1, 2, 3800, 2600 };
    nev = 0;
    for (int i = 0; i < 40; i++) { frame(&p, f, 2, 0); f[0].x += 20; }
    lift(&p, f, 2);
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(dx > 50 && !wv && !wh && !clicks, "a finger moves the pointer while a palm rests on the pad (no scrolling)");

    /* 12. a second finger landing does not make the pointer jump */
    f[0] = (finger){ 1, 1, 0, 1000, 1000 }; f[1] = (finger){ 1, 1, 1, 3500, 2500 };
    nev = 0;
    for (int i = 0; i < 30; i++) { frame(&p, f, 1, 0); f[0].x += 10; }
    for (int i = 0; i < 5; i++) frame(&p, f, 2, 0);
    f[1].tip = 0; frame(&p, f, 2, 0);
    for (int i = 0; i < 5; i++) frame(&p, f, 1, 0);
    lift(&p, f, 1);
    int jump = 0;
    for (int i = 0; i < nev; i++) if (ev[i].dx > 40 || ev[i].dx < -40 || ev[i].dy > 40 || ev[i].dy < -40) jump = 1;
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(!jump && !clicks, "a second finger landing and leaving: no jump, no click");

    /* 13. hybrid mode: two slots per report, three contacts */
    static ptp_dev h;
    CHECK(ptp_init(&h, ptp_hybrid_desc, sizeof ptp_hybrid_desc, emit, NULL) == 0 && h.nslots == 2, "a pad with two finger slots per report");
    finger g[3] = { { 1, 1, 0, 1500, 1500 }, { 1, 1, 1, 2300, 1500 }, { 1, 1, 2, 3000, 1500 } };
    u8 r[40];
    nev = 0;
    for (int i = 0; i < 7; i++) {
        if (i == 6) g[0].tip = g[1].tip = g[2].tip = 0;
        now_ms += 8; scan_time += 80;
        n = make_report(r, 2, g, 2, 3, 0);                       /* the first report: contact count 3, two of them */
        ptp_report(&h, r, n, now_ms);
        n = make_report(r, 2, g + 2, 1, 0, 0);                   /* the rest, contact count 0 */
        ptp_report(&h, r, n, now_ms);
    }
    CHECK(h.n_frames == 7 && h.n_reports == 14 && h.max_fingers == 3, "hybrid mode: two reports make one frame (%u frames of %u reports, %d fingers)", h.n_frames, h.n_reports, h.max_fingers);
    CHECK(nev == 2 && ev[0].buttons == 4, "and the three-finger tap split over two reports is recognised");
    /* speed setting */
    p.cfg.speed = 200;
    f[0] = (finger){ 1, 1, 0, 1000, 1000 };
    nev = 0;
    for (int i = 0; i < 60; i++) { frame(&p, f, 1, 0); f[0].x += 4; }
    lift(&p, f, 1);
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(dx >= slow * 2 - 3 && dx <= slow * 2 + 3, "pointer speed 200%%: %d pixels instead of %d", dx, slow);
    p.cfg.speed = 100;
}

/* ---- a register-level model of the DesignWare I2C controller ---- */
#define FIFO 16
typedef struct slave {
    int (*start)(struct slave *s, int addr, int read);          /* 1 = ACK */
    int (*write)(struct slave *s, u8 b);
    u8  (*read)(struct slave *s);
    void (*stop)(struct slave *s);
} slave;

static struct dwm {
    u32 reg[0x400 / 4];
    u32 tx[FIFO]; int ntx;
    u8  rx[FIFO]; int nrx;
    int active, dir;                    /* in a transfer; 0 write, 1 read */
    u32 raw, abort;
    slave *dev;
    int tx_overflow, rx_overflow, written_disabled, tar_changed_enabled, restarts, starts, stops, ticks;
    int slow;                           /* status reads per FIFO entry (time passing) */
    int countdown;
    char trace[512]; int ntrace;
} M;

static void trace(const char *fmt, ...)
{
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    if (M.ntrace < (int)sizeof M.trace - 24) M.ntrace += vsnprintf(M.trace + M.ntrace, sizeof M.trace - (u32)M.ntrace, fmt, ap);
    __builtin_va_end(ap);
}

static void model_step(void)            /* the controller shifts out one FIFO entry */
{
    if (!M.ntx || !(M.reg[DW_IC_ENABLE / 4] & 1)) return;
    if (M.countdown > 0) { M.countdown--; return; }
    M.countdown = M.slow;
    u32 c = M.tx[0];
    M.ntx--;
    for (int i = 0; i < M.ntx; i++) M.tx[i] = M.tx[i + 1];
    int rdm = (c & DW_CMD_READ) != 0;
    if (!M.active || (c & DW_CMD_RESTART) || rdm != M.dir) {
        if (M.active) { M.restarts++; trace("Sr"); } else { M.starts++; trace("S"); }
        M.active = 1; M.dir = rdm;
        int addr = (int)(M.reg[DW_IC_TAR / 4] & 0x3FF);
        trace("%02x%c ", addr, rdm ? 'r' : 'w');
        if (!M.dev || !M.dev->start(M.dev, addr, rdm)) {         /* nobody there: abort, flush, STOP */
            M.raw |= DW_INT_TX_ABRT; M.abort = 1;                /* ABRT_7B_ADDR_NOACK */
            M.ntx = 0; M.active = 0;
            trace("NACK P ");
            return;
        }
    }
    if (rdm) {
        u8 b = M.dev->read(M.dev);
        if (M.nrx >= FIFO) M.rx_overflow++; else M.rx[M.nrx++] = b;
    } else if (!M.dev->write(M.dev, (u8)c)) {
        M.raw |= DW_INT_TX_ABRT; M.abort = 8;                    /* ABRT_TXDATA_NOACK */
        M.ntx = 0; M.active = 0;
        M.dev->stop(M.dev);
        trace("NACK P ");
        return;
    }
    if (c & DW_CMD_STOP) { M.active = 0; M.stops++; M.raw |= DW_INT_STOP_DET; M.dev->stop(M.dev); trace("P "); }
}

static u32 model_rd(dw_i2c *d, u32 off)
{
    (void)d;
    int in_reset = (M.reg[LPSS_PRIV_RESETS / 4] & 3) != 3;
    if (off == LPSS_PRIV_RESETS) return M.reg[off / 4];
    if (in_reset) return 0;
    switch (off) {
    case DW_IC_COMP_TYPE: return DW_COMP_TYPE_VALUE;
    case DW_IC_COMP_VERSION: return 0x3230322A;
    case DW_IC_COMP_PARAM_1: return (FIFO - 1) << 16 | (FIFO - 1) << 8 | 0x2A;
    case DW_IC_ENABLE_STATUS: return M.reg[DW_IC_ENABLE / 4] & 1;
    case DW_IC_STATUS:
        M.ticks++;
        model_step();
        return (M.active || M.ntx ? DW_STAT_ACTIVITY | DW_STAT_MST_ACT : 0) | (M.ntx < FIFO ? DW_STAT_TFNF : 0) | (M.ntx == 0 ? DW_STAT_TFE : 0) | (M.nrx ? DW_STAT_RFNE : 0);
    case DW_IC_RAW_INTR_STAT: return M.raw;
    case DW_IC_TX_ABRT_SOURCE: return M.abort;
    case DW_IC_CLR_TX_ABRT: M.raw &= ~(u32)DW_INT_TX_ABRT; M.abort = 0; return 0;
    case DW_IC_CLR_INTR: M.raw = 0; return 0;
    case DW_IC_TXFLR: return (u32)M.ntx;
    case DW_IC_RXFLR: return (u32)M.nrx;
    case DW_IC_DATA_CMD: {
        if (!M.nrx) return 0;
        u8 b = M.rx[0];
        M.nrx--;
        for (int i = 0; i < M.nrx; i++) M.rx[i] = M.rx[i + 1];
        return b;
    }
    }
    return off < 0x400 ? M.reg[off / 4] : 0;
}

static void model_wr(dw_i2c *d, u32 off, u32 v)
{
    (void)d;
    if (off == LPSS_PRIV_RESETS) { M.reg[off / 4] = v; return; }
    if ((M.reg[LPSS_PRIV_RESETS / 4] & 3) != 3) return;
    int en = M.reg[DW_IC_ENABLE / 4] & 1;
    switch (off) {
    case DW_IC_DATA_CMD:
        if (!en) { M.written_disabled++; return; }
        if (M.ntx >= FIFO) { M.tx_overflow++; return; }
        M.tx[M.ntx++] = v;
        return;
    case DW_IC_TAR: case DW_IC_CON:
        if (en) M.tar_changed_enabled++;
        break;
    case DW_IC_ENABLE:
        if (!(v & 1)) { M.ntx = 0; M.nrx = 0; if (M.active) { M.active = 0; if (M.dev) M.dev->stop(M.dev); } }
        break;
    }
    if (off < 0x400) M.reg[off / 4] = v;
}

/* ---- a model of a HID over I2C precision touchpad at address 0x2C ---- */
static struct pad {
    slave s;
    u8 w[300]; int nw;                  /* bytes written in this transfer */
    u8 out[600]; int nout, pos;         /* what the next read returns */
    int power, mode, switches, resets, reset_pending;
    u8 q[16][40]; int qlen[16], qn;     /* input reports waiting */
    int bad_cmds, sets, gets;
} P;

static const u8 hid_descriptor[30] = { 30, 0, 0x00, 0x01, sizeof ptp_sample_desc & 0xFF, sizeof ptp_sample_desc >> 8, 0x21, 0x00, 0x24, 0x00, 32, 0,
                                       0x25, 0x00, 0, 0, 0x22, 0x00, 0x23, 0x00, 0xF3, 0x04, 0x51, 0x06, 0x02, 0x01, 0, 0, 0, 0 };

static void pad_input(void)             /* the input register */
{
    memset(P.out, 0, sizeof P.out);
    P.pos = 0;
    if (P.reset_pending) { P.reset_pending = 0; P.nout = 2; return; }
    if (!P.qn) { P.nout = 2; return; }
    int n = P.qlen[0];
    P.out[0] = (u8)(n + 2); P.out[1] = 0;
    memcpy(P.out + 2, P.q[0], (size_t)n);
    P.nout = n + 2;
    P.qn--;
    for (int i = 0; i < P.qn; i++) { memcpy(P.q[i], P.q[i + 1], 40); P.qlen[i] = P.qlen[i + 1]; }
}

static void pad_command(void)
{
    if (P.nw < 2) return;
    int reg = P.w[0] | P.w[1] << 8;
    P.pos = 0;
    if (reg == 0x20 && P.nw == 2) { memcpy(P.out, hid_descriptor, 30); P.nout = 30; return; }
    if (reg == 0x21 && P.nw == 2) { memcpy(P.out, ptp_sample_desc, sizeof ptp_sample_desc); P.nout = sizeof ptp_sample_desc; return; }
    if (reg != 0x22 || P.nw < 4) { P.bad_cmds++; return; }
    int id = P.w[2] & 15, type = (P.w[2] >> 4) & 3, op = P.w[3] & 15, k = 4;
    if (id == 15) id = P.w[k++];
    switch (op) {
    case 0x08: P.power = (P.w[2] & 3) == 0; break;
    case 0x01: P.resets++; P.mode = 0; P.switches = 0; P.reset_pending = 1; P.qn = 0; break;
    case 0x02:                          /* GET_REPORT */
        if (P.nw < k + 2 || (P.w[k] | P.w[k + 1] << 8) != 0x23 || type != 3) { P.bad_cmds++; break; }
        P.gets++;
        memset(P.out, 0, sizeof P.out);
        if (id == REPORTID_MAX_COUNT) { P.out[0] = 4; P.out[2] = (u8)id; P.out[3] = 0x05; P.nout = 4; }
        else if (id == REPORTID_FEATURE) { P.out[0] = 4; P.out[2] = (u8)id; P.out[3] = (u8)P.mode; P.nout = 4; }
        else { P.out[0] = 0; P.nout = 2; }
        break;
    case 0x03: {                        /* SET_REPORT */
        if (P.nw < k + 4 || (P.w[k] | P.w[k + 1] << 8) != 0x23 || type != 3) { P.bad_cmds++; break; }
        int len = P.w[k + 2] | P.w[k + 3] << 8;
        if (len != P.nw - k - 2 || P.w[k + 4] != id) { P.bad_cmds++; break; }
        P.sets++;
        if (id == REPORTID_FEATURE) P.mode = P.w[k + 5];
        else if (id == REPORTID_FUNCTION_SWITCH) P.switches = P.w[k + 5];
        break;
    }
    default: P.bad_cmds++;
    }
}

static int pad_start(slave *s, int addr, int rdm)
{
    (void)s;
    if (addr != 0x2C) return 0;
    if (rdm) { if (P.nw) pad_command(); else pad_input(); P.nw = 0; }
    else P.nw = 0;
    return 1;
}
static int pad_write(slave *s, u8 b) { (void)s; if (P.nw < (int)sizeof P.w) P.w[P.nw++] = b; return 1; }
static u8 pad_read(slave *s) { (void)s; return P.pos < P.nout ? P.out[P.pos++] : 0; }
static void pad_stop(slave *s) { (void)s; if (P.nw) { pad_command(); P.nout = 0; } P.nw = 0; }

static void pad_queue(const finger *f, int nf, int button)
{
    scan_time += 80;
    if (P.qn < 16) { P.qlen[P.qn] = make_report(P.q[P.qn], 5, f, nf, nf, button); P.qn++; }
}

static dw_i2c ctl;
static void test_i2c(void)
{
    memset(&M, 0, sizeof M);
    memset(&P, 0, sizeof P);
    P.s.start = pad_start; P.s.write = pad_write; P.s.read = pad_read; P.s.stop = pad_stop;
    M.dev = &P.s;
    M.slow = 2;
    ctl.rd = model_rd; ctl.wr = model_wr;
    ctl.clk_hz = 120000000;
    ctl.resets_off = LPSS_PRIV_RESETS;
    ctl.fs_hcnt = 0x65; ctl.fs_lcnt = 0xD2; ctl.sda_hold = 0x1E;        /* as FMCN gave them */
    CHECK(dw_i2c_init(&ctl) == 0 && (M.reg[LPSS_PRIV_RESETS / 4] & 3) == 3, "DesignWare controller: released from the LPSS reset and recognised");
    CHECK(ctl.tx_depth == 16 && ctl.rx_depth == 16 && ctl.version == 0x3230322A, "FIFO depths 16/16 from IC_COMP_PARAM_1, version 2.02");
    CHECK(M.reg[DW_IC_FS_SCL_HCNT / 4] == 0x65 && M.reg[DW_IC_FS_SCL_LCNT / 4] == 0xD2 && M.reg[DW_IC_SDA_HOLD / 4] == 0x1E, "fast mode timing from ACPI programmed");
    /* standard mode counts computed from the 120 MHz clock: 4.0 us high, 4.7 us low */
    CHECK(M.reg[DW_IC_SS_SCL_HCNT / 4] == 481 && M.reg[DW_IC_SS_SCL_LCNT / 4] == 565, "standard mode timing computed (%u/%u)", M.reg[DW_IC_SS_SCL_HCNT / 4], M.reg[DW_IC_SS_SCL_LCNT / 4]);
    CHECK((M.reg[DW_IC_CON / 4] & 0x67) == 0x65 && M.reg[DW_IC_INTR_MASK / 4] == 0, "master, fast mode, restart enabled, slave off, interrupts masked");
    CHECK(i2c_count() >= 1 && i2c_get(i2c_count() - 1) == &ctl.bus, "registered as an I2C bus (%s)", ctl.bus.name);

    /* write then read with a repeated START: the HID descriptor */
    u8 reg[2] = { 0x20, 0x00 }, buf[64];
    M.ntrace = 0;
    int e = i2c_write_read(&ctl.bus, 0x2C, reg, 2, buf, 30);
    CHECK(e == 0 && !memcmp(buf, hid_descriptor, 30), "write 2 + read 30 with a repeated START");
    CHECK(!strcmp(M.trace, "S2cw Sr2cr P "), "on the wire: %s", M.trace);
    CHECK(M.starts == 1 && M.restarts == 1 && M.stops == 1 && !M.tx_overflow && !M.rx_overflow && !M.written_disabled && !M.tar_changed_enabled, "one START, one repeated START, one STOP; FIFOs never overrun");
    /* a read longer than the receive FIFO */
    reg[0] = 0x21;
    static u8 big[sizeof ptp_sample_desc];
    e = i2c_write_read(&ctl.bus, 0x2C, reg, 2, big, sizeof big);
    CHECK(e == 0 && !memcmp(big, ptp_sample_desc, sizeof big) && !M.rx_overflow && !M.tx_overflow, "a %u-byte read through the 16-byte FIFOs", (u32)sizeof big);
    /* nobody at that address */
    M.ntrace = 0;
    e = i2c_read(&ctl.bus, 0x50, buf, 4);
    CHECK(e == I2C_E_NACK && ctl.last_abort == 1 && !(M.raw & DW_INT_TX_ABRT), "no device at 0x50: NACK reported (abort source 0x%x), abort cleared", ctl.last_abort);
    e = i2c_write_read(&ctl.bus, 0x2C, (u8[]){ 0x20, 0x00 }, 2, buf, 30);
    CHECK(e == 0 && !memcmp(buf, hid_descriptor, 30), "the bus works again after an abort");
    CHECK(i2c_read(&ctl.bus, 0x2C, buf, 0) == I2C_E_ARG && ctl.bus.n_errors == 1 && ctl.bus.n_xfers == 4, "argument check; statistics (%u transfers, %u errors)", ctl.bus.n_xfers, ctl.bus.n_errors);
    /* a controller that hangs */
    M.slow = 1 << 30;
    u64 t0 = host_ms;
    e = i2c_read(&ctl.bus, 0x2C, buf, 4);
    CHECK(e == I2C_E_TIMEOUT && host_ms - t0 >= 200 && host_ms - t0 < 2000, "a stuck bus times out (%llu ms)", host_ms - t0);
    M.slow = 2; M.countdown = 0;
    CHECK(i2c_write_read(&ctl.bus, 0x2C, reg, 2, big, 16) == 0, "and recovers");

    /* ---- HID over I2C on top ---- */
    static i2c_hid h;
    memset(&P.q, 0, sizeof P.q); P.qn = 0; P.resets = 0; P.bad_cmds = 0;
    e = i2c_hid_start(&h, &ctl.bus, 0x2C, 0x20, emit, NULL);
    CHECK(e == 0, "i2c_hid_start (%d)", e);
    CHECK(h.hd.wReportDescLength == sizeof ptp_sample_desc && h.hd.wMaxInputLength == 32 && h.hd.wVendorID == 0x04F3 && h.hd.wCommandRegister == 0x22, "HID descriptor read (vendor %04x)", h.hd.wVendorID);
    CHECK(P.power == 1 && P.resets == 1 && !P.reset_pending && P.bad_cmds == 0, "SET_POWER on, RESET, reset acknowledged, every command well-formed");
    CHECK(h.kind == I2C_HID_PTP && P.mode == 3 && h.input_mode == 3 && P.switches == 3, "recognised as a precision touchpad; Input Mode 3 written and read back; surface and button switches on");
    CHECK(h.ptp && h.ptp->max_contacts == 5 && P.gets == 2 && P.sets == 2, "contact count maximum read with GET_REPORT (%d)", h.ptp ? h.ptp->max_contacts : -1);
    CHECK(i2c_hid_poll(&h, host_ms) == 0, "nothing to report: length 0");
    /* a tap, sent as input reports */
    finger f[2] = { { 1, 1, 0, 2000, 1500 } };
    nev = 0;
    u64 t = host_ms + 1000;
    for (int i = 0; i < 4; i++) { pad_queue(f, 1, 0); CHECK(i2c_hid_poll(&h, t += 8) == 1, "input report %d read", i); }
    f[0].tip = 0; pad_queue(f, 1, 0); i2c_hid_poll(&h, t += 8);
    pad_queue(NULL, 0, 0); i2c_hid_poll(&h, t += 8);
    CHECK(nev == 2 && ev[0].buttons == 1 && ev[1].buttons == 0 && h.n_reports == 6, "a tap through controller model, I2C, HID and gestures: left click");
    /* movement */
    f[0] = (finger){ 1, 1, 0, 1000, 1000 };
    nev = 0; t += 500;
    for (int i = 0; i < 30; i++) { pad_queue(f, 1, 0); i2c_hid_poll(&h, t += 8); f[0].x += 40; }
    int dx, dy, wv, wh, clicks;
    sum(&dx, &dy, &wv, &wh, &clicks);
    CHECK(dx > 200 && dy == 0, "a stroke through the whole stack: %d pixels", dx);
    CHECK(!M.tx_overflow && !M.rx_overflow && P.bad_cmds == 0 && h.n_errors == 0, "no FIFO overrun, no malformed command, no errors");
    /* GET_REPORT / SET_REPORT with a report ID above 14 use the escape byte */
    M.ntrace = 0; P.bad_cmds = 0;
    u8 rep[4] = { 0x20, 1, 2, 3 };
    i2c_hid_set_report(&h, 3, 0x20, rep, 4);
    CHECK(P.bad_cmds == 0 && P.sets == 3, "SET_REPORT with report ID 0x20 (escape form) accepted by the device model");
    /* a device that keeps mode 0 is used as a mouse */
    static i2c_hid h2;
    P.resets = 0;
    e = i2c_hid_start(&h2, &ctl.bus, 0x2C, 0x20, emit, NULL);
    P.mode = 0; h2.input_mode = 0;                               /* as if the write had been ignored */
    u8 mrep[6] = { REPORTID_MOUSE, 0x01, 5, 0, 0xFD, 0xFF };
    memcpy(P.q[0], mrep, 6); P.qlen[0] = 6; P.qn = 1;
    nev = 0;
    i2c_hid_poll(&h2, t += 8);
    CHECK(e == 0 && nev == 1 && ev[0].dx == 5 && ev[0].buttons == 1, "a pad left in mouse mode: its mouse collection's reports are used (dx %d)", nev ? ev[0].dx : 0);
    static i2c_hid h3;
    CHECK(i2c_hid_start(&h3, &ctl.bus, 0x2D, 0x20, emit, NULL) == I2C_E_NACK, "no device at the address: start fails cleanly");
}

static void test_acpi(const char *aml)
{
    u32 len;
    u8 *dsdt = host_load_file(aml, &len);
    if (!dsdt) { CHECK(0, "cannot read %s", aml); return; }
    aml_init();
    CHECK(aml_load_table(dsdt, "DSDT") == 0, "touchpad DSDT loads");
    i2c_hid_acpi_dev d[4];
    int n = i2c_hid_acpi_find(d, 4);
    CHECK(n == 2, "two HID over I2C devices present (the one with _STA 0 skipped): %d", n);
    if (n < 2) return;
    CHECK(!strcmp(d[0].path, "\\_SB_.PCI0.I2C1.TPD0") && !strcmp(d[0].hid, "ELAN0651") && d[0].addr == 0x15 && d[0].speed == 400000 && d[0].desc_reg == 1,
          "TPD0: matched by _CID PNP0C50; address 0x%x, 400 kHz, HID descriptor register %u from _DSM", d[0].addr, d[0].desc_reg);
    CHECK(d[0].bus_node == aml_find(NULL, "\\_SB.PCI0.I2C1") && d[0].bus_node && d[0].gpio_pin == 0x3B && !strcmp(d[0].gpio_path, "\\_SB.GPI0") && d[0].irq_gsi < 0,
          "TPD0: controller \\_SB.PCI0.I2C1, interrupt = GPIO pin 0x3B of %s (polled)", d[0].gpio_path);
    CHECK(!strcmp(d[1].path, "\\_SB_.I2C2.TPL1") && d[1].addr == 0x2C && d[1].speed == 100000 && d[1].desc_reg == 0x20 && d[1].irq_gsi == 0x2B && d[1].irq_low && d[1].gpio_pin < 0,
          "TPL1: address 0x2C, 100 kHz, register 0x20, APIC interrupt %d", d[1].irq_gsi);
    CHECK(d[1].bus_node == aml_find(NULL, "\\_SB.I2C2") && d[1].bus_node, "TPL1: a relative resource source (\"^^I2C2\") resolved");
    /* the controller's own description */
    aml_res r[4];
    int nr = aml_crs(d[1].bus_node, r, 4);
    CHECK(nr == 2 && r[0].type == AML_RES_MEM && r[0].base == 0xFE105000 && r[0].len == 0x1000 && r[1].type == AML_RES_IRQ && r[1].irqs[0] == 7, "the ACPI-enumerated controller's window and interrupt");
    aml_obj *p = NULL;
    u64 hc = 0, lc = 0;
    CHECK(aml_eval(d[0].bus_node, "FMCN", NULL, 0, &p) == 0 && !aml_pkg_int(p, 0, &hc) && !aml_pkg_int(p, 1, &lc) && hc == 0x65 && lc == 0xD2, "FMCN timing package");
    aml_unref(p);
    /* the bus lookup the driver does */
    ctl.bus.acpi_node = d[1].bus_node;
    CHECK(i2c_find_acpi(d[1].bus_node) == &ctl.bus && i2c_find_acpi(d[0].bus_node) == NULL, "a device finds its bus by the controller's namespace node");
}

int main(int argc, char **argv)
{
    host_quiet = 1;
    test_parser();
    test_gestures();
    test_i2c();
    if (argc > 1) test_acpi(argv[1]);
    printf("%s inputtest: %d checks passed, %d failed\n", fails ? "FAIL" : "PASS", passes, fails);
    return fails != 0;
}
