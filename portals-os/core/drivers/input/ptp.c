/*
 * ptp.c - Windows Precision Touchpad (PTP) input.
 *
 * A precision touchpad does not send mouse movement: it reports every
 * contact (finger) with an ID, a position in device units, "tip" (touching)
 * and "confidence" (not a palm), plus a contact count, a scan time and the
 * physical button of a click pad. The host switches it into this mode by
 * writing 3 to the Input Mode feature (before that it emulates a mouse), and
 * the host - we - turn contacts into what programs expect:
 *
 *   one finger moving       pointer movement, with acceleration: slow strokes
 *                           are precise (6 pixels per mm), fast ones cross the
 *                           screen (up to 36 pixels per mm at 250 mm/s)
 *   tap                     left click            (down and up within 220 ms,
 *   two-finger tap          right click            moved less than 1.5 mm)
 *   three-finger tap        middle click
 *   two fingers moving      scrolling: WM_MOUSEWHEEL / WM_MOUSEHWHEEL in steps
 *                           of 40 (a line), 30 units per mm, axis chosen by
 *                           the first 2 mm, the content follows the fingers
 *   click pad button        left button; with two fingers on the pad: right
 *   palm (confidence 0)     ignored
 *
 * Reports may carry fewer finger slots than fingers ("hybrid mode"): the
 * first report of a frame has the contact count, the following ones 0 - the
 * frame is complete when that many contacts arrived. Not done yet: tap and
 * drag, pinch zoom, three-finger swipes, edge gestures.
 *
 * Positions are scaled with the physical size the descriptor gives (units
 * and exponent of X and Y), so speeds are in millimetres whatever the
 * device's resolution; without it a 100 x 60 mm pad is assumed.
 */
#define HIDPARSE_IMPL
#include "ptp.h"

static s32 abs32(s32 v) { return v < 0 ? -v : v; }

/* physical extent of a field in micrometres (0 if the descriptor does not say) */
static s32 extent_um(const hid_field *f)
{
    s64 v = (s64)f->pmax - f->pmin;
    if (v <= 0 || (f->unit != 0x11 && f->unit != 0x13)) return 0;
    v *= f->unit == 0x11 ? 10000 : 25400;                       /* centimetres or inches */
    for (int e = f->unit_exp; e > 0; e--) v *= 10;
    for (int e = f->unit_exp; e < 0; e++) v /= 10;
    return v > 0 && v < 1000000 ? (s32)v : 0;
}

int ptp_init(ptp_dev *p, const u8 *rd, int len, void (*emit)(void *ctx, const input_event_t *e), void *ctx)
{
    memset(p, 0, sizeof *p);
    if (hid_parse(rd, len, &p->desc) <= 0) return -1;
    hid_desc *d = &p->desc;
    /* finger collections of the touch pad's input report: tip + X + Y (+ contact ID, confidence) */
    int rid = -1;
    for (int i = 0; i < d->n; i++) {
        const hid_field *f = &d->f[i];
        if (f->type != HID_INPUT || f->app != HID_U_TOUCHPAD || f->usage != HID_U_TIP || !f->coll) continue;
        if (rid < 0) rid = f->report_id;
        if (f->report_id != rid || p->nslots >= PTP_MAX_SLOTS) continue;
        int s = p->nslots;
        p->slot[s].tip = f;
        for (int k = 0; k < d->n; k++) {
            const hid_field *g = &d->f[k];
            if (g->type != HID_INPUT || g->coll != f->coll || g->report_id != rid) continue;
            if (g->usage == HID_U_X && !p->slot[s].x) p->slot[s].x = g;
            else if (g->usage == HID_U_Y && !p->slot[s].y) p->slot[s].y = g;
            else if (g->usage == HID_U_CONTACT_ID) p->slot[s].id = g;
            else if (g->usage == HID_U_CONFIDENCE) p->slot[s].conf = g;
        }
        if (p->slot[s].x && p->slot[s].y) p->nslots++;
    }
    if (!p->nslots) return -1;
    p->report_id = rid;
    p->count = hid_find(d, HID_U_CONTACT_CNT, HID_INPUT, rid, 0);
    p->scan = hid_find(d, HID_U_SCAN_TIME, HID_INPUT, rid, 0);
    for (int b = 0; b < 3; b++) p->btn[b] = hid_find(d, HID_U_BUTTON(b + 1), HID_INPUT, rid, 0);
    p->f_mode = hid_find(d, HID_U_INPUT_MODE, HID_FEATURE, -1, 0);
    p->f_max = hid_find(d, HID_U_CONTACT_MAX, HID_FEATURE, -1, 0);
    p->f_padtype = hid_find(d, HID_U_PAD_TYPE, HID_FEATURE, -1, 0);
    p->f_surface = hid_find(d, HID_U_SURFACE_SW, HID_FEATURE, -1, 0);
    p->f_button = hid_find(d, HID_U_BUTTON_SW, HID_FEATURE, -1, 0);
    const hid_field *x = p->slot[0].x, *y = p->slot[0].y;
    p->range_x = x->lmax - x->lmin; p->range_y = y->lmax - y->lmin;
    if (p->range_x <= 0 || p->range_y <= 0) return -1;
    p->size_x_um = extent_um(x); p->size_y_um = extent_um(y);
    if (!p->size_x_um || !p->size_y_um) {
        /* no physical size: 100 mm wide, the height from the aspect ratio of the logical range */
        p->size_x_um = 100000;
        p->size_y_um = (s32)((s64)100000 * p->range_y / p->range_x);
    }
    p->max_contacts = p->nslots;
    p->clickpad = 1;
    p->cfg.tap_ms = 220; p->cfg.tap_move_um = 1500; p->cfg.scroll_per_mm = 30; p->cfg.scroll_quantum = 40;
    p->cfg.natural_scroll = 1; p->cfg.speed = 100; p->cfg.tap_to_click = 1;
    p->emit = emit; p->emit_ctx = ctx;
    return 0;
}

static int feature_report(ptp_dev *p, const hid_field *f, u8 *buf, int max, int *report_id)
{
    if (!f) return 0;
    int n = hid_report_bytes(&p->desc, HID_FEATURE, f->report_id), k = p->desc.uses_ids ? 1 : 0;
    if (n + k > max) return 0;
    memset(buf, 0, (size_t)(n + k));
    if (k) buf[0] = f->report_id;
    if (report_id) *report_id = f->report_id;
    return n + k;
}

int ptp_input_mode_report(ptp_dev *p, int mode, u8 *buf, int max, int *report_id)
{
    int n = feature_report(p, p->f_mode, buf, max, report_id), k = p->desc.uses_ids ? 1 : 0;
    if (n) hid_put(buf + k, n - k, p->f_mode, (u32)mode);
    return n;
}

int ptp_selective_report(ptp_dev *p, u8 *buf, int max, int *report_id)
{
    if (!p->f_surface || !p->f_button || p->f_surface->report_id != p->f_button->report_id) return 0;
    int n = feature_report(p, p->f_surface, buf, max, report_id), k = p->desc.uses_ids ? 1 : 0;
    if (n) { hid_put(buf + k, n - k, p->f_surface, 1); hid_put(buf + k, n - k, p->f_button, 1); }
    return n;
}

void ptp_caps_report(ptp_dev *p, const u8 *buf, int len)
{
    int k = p->desc.uses_ids ? 1 : 0;
    if (!p->f_max || len <= k || (k && buf[0] != p->f_max->report_id)) return;
    int m = hid_get(buf + k, len - k, p->f_max);
    if (m > 0 && m <= PTP_MAX_CONTACTS) p->max_contacts = m;
    if (p->f_padtype && p->f_padtype->report_id == p->f_max->report_id) p->clickpad = hid_get(buf + k, len - k, p->f_padtype) == 0;   /* 0 = depressible click pad, 1 = pressure pad */
}

/* ---- output ---- */
static void emit_mouse(ptp_dev *p, s32 dx, s32 dy, u8 buttons, u64 now)
{
    input_event_t e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_MOUSE; e.dx = dx; e.dy = dy; e.buttons = buttons; e.time_ms = now;
    p->emit(p->emit_ctx, &e);
}

static void emit_wheel(ptp_dev *p, s32 dz, int horizontal, u64 now)
{
    input_event_t e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_MOUSE; e.buttons = p->buttons; e.dz = dz; e.time_ms = now;
    e.pressed = (u8)(INPUT_MOUSE_HIRES | (horizontal ? INPUT_MOUSE_HWHEEL : 0));
    p->emit(p->emit_ctx, &e);
    p->n_scrolls++;
}

static void click(ptp_dev *p, u8 bit, u64 now)
{
    emit_mouse(p, 0, 0, (u8)(p->buttons | bit), now);
    emit_mouse(p, 0, 0, p->buttons, now);
}

/* pointer gain in pixels per millimetre * 256, by finger speed in mm/s */
static s32 gain(const ptp_dev *p, s32 mm_s)
{
    s32 g;
    if (mm_s < 10) g = 6 * 256;
    else if (mm_s < 150) g = 6 * 256 + (mm_s - 10) * (24 * 256) / 140;
    else if (mm_s < 250) g = 30 * 256 + (mm_s - 150) * (6 * 256) / 100;
    else g = 36 * 256;
    return g * p->cfg.speed / 100;
}

static s32 um_x(const ptp_dev *p, s32 d) { return (s32)((s64)d * p->size_x_um / p->range_x); }
static s32 um_y(const ptp_dev *p, s32 d) { return (s32)((s64)d * p->size_y_um / p->range_y); }

static ptp_contact *find_contact(ptp_dev *p, u32 id, int create)
{
    ptp_contact *free_c = NULL;
    for (int i = 0; i < PTP_MAX_CONTACTS; i++) {
        if (p->c[i].used && p->c[i].id == id) return &p->c[i];
        if (!p->c[i].used && !free_c) free_c = &p->c[i];
    }
    if (!create || !free_c) return NULL;
    memset(free_c, 0, sizeof *free_c);
    free_c->used = 1; free_c->id = id;
    return free_c;
}

/* A complete frame: every contact of this scan is in p->c (frame_seen marks them). */
static void frame_done(ptp_dev *p, u64 now, u32 dt_us)
{
    p->n_frames++;
    /* contacts that were not in this frame have lifted */
    for (int i = 0; i < PTP_MAX_CONTACTS; i++)
        if (p->c[i].used && !p->frame_seen[i]) p->c[i].down = 0;
    ptp_contact *f[PTP_MAX_CONTACTS];
    int n = 0;
    for (int i = 0; i < PTP_MAX_CONTACTS; i++) if (p->c[i].used && p->c[i].down && p->c[i].confident) f[n++] = &p->c[i];

    if (n > 0 && p->nfingers == 0) {                           /* a touch begins */
        p->touch_start = now; p->max_fingers = 0; p->gesture_moved = 0;
        p->scroll_axis = 0; p->scroll_dist_x = p->scroll_dist_y = 0;
        p->acc_sv = p->acc_sh = 0;
    }
    if (n > p->max_fingers) p->max_fingers = n;
    for (int i = 0; i < n; i++) {
        s32 mx = abs32(um_x(p, f[i]->x - f[i]->x0)), my = abs32(um_y(p, f[i]->y - f[i]->y0));
        if (mx > p->cfg.tap_move_um || my > p->cfg.tap_move_um) { f[i]->moved = 1; p->gesture_moved = 1; }
    }

    /* movement since the last frame, averaged over the fingers that were already down */
    s64 sx = 0, sy = 0; int nm = 0;
    for (int i = 0; i < n; i++) {
        int k = (int)(f[i] - p->c);
        if (p->prev_valid[k]) { sx += f[i]->x - p->prev_x[k]; sy += f[i]->y - p->prev_y[k]; nm++; }
    }
    s32 dxu = 0, dyu = 0;                                      /* micrometres */
    if (nm && n == p->prev_n) { dxu = um_x(p, (s32)(sx / nm)); dyu = um_y(p, (s32)(sy / nm)); }   /* a finger arriving or leaving: no jump */

    if (n == 1 && (dxu || dyu) && (p->gesture_moved || now - p->touch_start >= (u64)p->cfg.tap_ms || p->buttons)) {
        /* the pointer */
        s64 dist = (s64)abs32(dxu) + abs32(dyu);
        if (dt_us < 2000) dt_us = 2000;
        if (dt_us > 50000) dt_us = 50000;
        s32 mm_s = (s32)(dist * 1000 / dt_us);                 /* um / us * 1000 = mm/s */
        s32 g = gain(p, mm_s);
        p->acc_x += (s64)dxu * g; p->acc_y += (s64)dyu * g;
        s32 px = (s32)(p->acc_x / 256000), py = (s32)(p->acc_y / 256000);
        p->acc_x -= (s64)px * 256000; p->acc_y -= (s64)py * 256000;
        if (px || py) emit_mouse(p, px, py, p->buttons, now);
    } else if (n == 2 && (dxu || dyu) && !p->buttons) {
        /* scrolling */
        p->scroll_dist_x += dxu; p->scroll_dist_y += dyu;
        if (!p->scroll_axis && (abs32(p->scroll_dist_x) > 2000 || abs32(p->scroll_dist_y) > 2000))
            p->scroll_axis = abs32(p->scroll_dist_y) >= abs32(p->scroll_dist_x) ? 1 : 2;
        int q = p->cfg.scroll_quantum > 0 ? p->cfg.scroll_quantum : 1, dir = p->cfg.natural_scroll ? 1 : -1;
        if (p->scroll_axis == 1) {
            /* fingers down = the content moves down = towards the start of the document = wheel away from the user (+) */
            p->acc_sv += (s64)dyu * p->cfg.scroll_per_mm * dir;
            s32 w = (s32)(p->acc_sv / 1000 / q) * q;
            if (w) { p->acc_sv -= (s64)w * 1000; emit_wheel(p, w, 0, now); }
        } else if (p->scroll_axis == 2) {
            /* fingers right = the content moves right = scroll to the left (-) */
            p->acc_sh += (s64)dxu * p->cfg.scroll_per_mm * -dir;
            s32 w = (s32)(p->acc_sh / 1000 / q) * q;
            if (w) { p->acc_sh -= (s64)w * 1000; emit_wheel(p, w, 1, now); }
        }
    }

    /* every finger lifted: was it a tap? */
    if (n == 0 && p->nfingers > 0) {
        if (p->cfg.tap_to_click && !p->gesture_moved && !p->buttons && now - p->touch_start <= (u64)p->cfg.tap_ms) {
            if (p->max_fingers == 1) { click(p, 1, now); p->n_taps++; }
            else if (p->max_fingers == 2) { click(p, 2, now); p->n_rtaps++; }
            else if (p->max_fingers == 3) click(p, 4, now);
        }
        p->acc_x = p->acc_y = 0;
    }
    p->nfingers = n;
    p->prev_n = (u8)n;
    for (int i = 0; i < PTP_MAX_CONTACTS; i++) {
        ptp_contact *c = &p->c[i];
        p->prev_valid[i] = c->used && c->down && c->confident;
        p->prev_x[i] = c->x; p->prev_y[i] = c->y;
        if (c->used && !c->down) c->used = 0;
        p->frame_seen[i] = 0;
    }
    p->last_frame_ms = now;
}

void ptp_report(ptp_dev *p, const u8 *r, int len, u64 now)
{
    if (p->desc.uses_ids) {
        if (len < 1 || r[0] != p->report_id) return;
        r++; len--;
    }
    p->n_reports++;
    /* buttons: a click pad's button with two fingers resting is a right click */
    u8 raw = 0;
    for (int b = 0; b < 3; b++) if (p->btn[b] && hid_get(r, len, p->btn[b])) raw |= (u8)(1u << b);

    int count = p->count ? hid_get(r, len, p->count) : -1;
    if (!p->frame_started || p->frame_left <= 0) {
        /* the first report of a frame says how many contacts it has (without a count: one frame per report) */
        p->frame_left = count >= 0 ? count : p->nslots;
        p->frame_started = 1;
        if (p->frame_left > PTP_MAX_CONTACTS) p->frame_left = PTP_MAX_CONTACTS;
    }
    int take = p->frame_left < p->nslots ? p->frame_left : p->nslots;
    for (int s = 0; s < take; s++) {
        u32 id = p->slot[s].id ? (u32)hid_get(r, len, p->slot[s].id) : (u32)s;
        int tip = hid_get(r, len, p->slot[s].tip) != 0;
        int conf = p->slot[s].conf ? hid_get(r, len, p->slot[s].conf) != 0 : 1;
        ptp_contact *c = find_contact(p, id, tip);
        if (!c) continue;
        int k = (int)(c - p->c);
        s32 x = hid_get(r, len, p->slot[s].x) - p->slot[s].x->lmin, y = hid_get(r, len, p->slot[s].y) - p->slot[s].y->lmin;
        if (tip && !c->down) { c->x0 = x; c->y0 = y; c->t_down = now; c->moved = 0; c->confident = 1; }
        if (!conf && c->confident) { c->confident = 0; p->n_palm++; }      /* once a palm, a palm until it lifts */
        c->x = x; c->y = y;
        c->down = (u8)tip;
        p->frame_seen[k] = 1;
    }
    p->frame_left -= take;
    if (p->frame_left > 0) return;                             /* more contacts follow in the next report */
    p->frame_started = 0;

    u32 dt_us = 8000;
    if (p->scan) {
        u32 t = (u32)hid_get(r, len, p->scan), mask = p->scan->bits >= 32 ? 0xFFFFFFFFu : (1u << p->scan->bits) - 1;
        if (p->have_scan) dt_us = ((t - p->last_scan) & mask) * 100;      /* scan time counts 100 us */
        p->last_scan = t; p->have_scan = 1;
        if (now - p->last_frame_ms > 200) dt_us = 8000;                   /* the pad was idle: the counter may have wrapped */
    } else if (p->last_frame_ms && now > p->last_frame_ms) dt_us = (u32)(now - p->last_frame_ms) * 1000;

    /* the physical button */
    int resting = 0;
    for (int i = 0; i < PTP_MAX_CONTACTS; i++) if (p->c[i].used && p->c[i].down && p->c[i].confident) resting++;
    u8 want = raw;
    if ((raw & 1) && !(p->buttons & 1) && p->clickpad && resting == 2 && !p->btn[1]) want = (u8)((raw & ~1u) | 2);   /* pressed with two fingers */
    else if ((raw & 1) && (p->buttons & 2) && !(p->buttons & 1) && !p->btn[1]) want = (u8)((raw & ~1u) | 2);          /* still held as a right click */
    if (want != p->buttons) { p->buttons = want; p->gesture_moved = 1; emit_mouse(p, 0, 0, p->buttons, now); }
    frame_done(p, now, dt_us);
}
