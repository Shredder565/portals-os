/*
 * hda_codec.c - Intel High Definition Audio codecs: the widget graph and
 * the choice of output and input paths. Independent of the controller: all
 * it needs is a function that sends one command (verb) and returns the
 * response, so tests/audio runs it on the host against captured responses.
 *
 * A codec (Realtek ALC*, Conexant, IDT, Cirrus, VIA, QEMU's hda-duplex ...)
 * has a root node, function groups (we use the Audio Function Group, AFG)
 * and widgets: converters (DAC, ADC), pin complexes (the jacks and the
 * internal speaker/microphone), mixers, selectors, power, beep, vendor
 * widgets. Each widget lists the widgets it takes input from (connection
 * list); an output path is pin <- (selector/mixer)* <- DAC, an input path
 * ADC <- (selector/mixer)* <- pin. What a pin is used for comes from its
 * "configuration default" (written by the BIOS): headphone, speaker, line
 * out, mic, line in, its location and whether it is a jack.
 *
 * Choices (like a simple version of Linux's generic parser):
 *  - outputs: every analog pin that can output and is a line out, speaker or
 *    headphone (of line outs in one association only the first sequence:
 *    the others are surround channels). Each gets a DAC path, preferring a
 *    DAC no other output uses. All chosen DACs listen to the same stream
 *    tag, so one DMA stream plays on all outputs;
 *  - headphone jack sense: when a headphone is plugged in (presence
 *    detect), speaker pins are switched off; unplugged, back on;
 *  - input: a microphone jack, else an internal microphone, else line in,
 *    aux, CD; the first ADC that reaches it;
 *  - amplifiers on the paths unmuted at 0 dB (the "offset" step), the other
 *    inputs of mixers on the path muted (no analog loopback), selectors
 *    pointed along the path; output pins enabled (+ headphone amp), EAPD on
 *    (external amplifier power-down pin: many Realtek laptop codecs are
 *    silent without it), input pins enabled with a mic bias (VRef 80%).
 * Hardware realities not handled here yet (see core/drivers/audio/README.md):
 * vendor-specific coefficient fixups (Realtek processing widget 0x20),
 * GPIO-controlled amplifiers (sound gpio MASK sets them by hand), BIOS pin
 * configs that are wrong (Linux keeps a per-model quirk table), HDMI/DP
 * codecs (digital pins are skipped), multichannel (surround) output.
 */
#include "audio.h"

/* ---- commands --------------------------------------------------------------- */
u32 hda_cmd(int cad, int nid, u32 verb, u32 payload)
{
    u32 c = (u32)(cad & 15) << 28 | (u32)(nid & 0xFF) << 20;
    if (verb < 0x10) return c | verb << 16 | (payload & 0xFFFF);     /* 4-bit verb, 16-bit payload */
    return c | (verb & 0xFFF) << 8 | (payload & 0xFF);              /* 12-bit verb, 8-bit payload */
}

u32 hda_verb(hda_codec_t *c, int nid, u32 verb, u32 payload)
{
    u32 cmd = hda_cmd(c->cad, nid, verb, payload);
    u32 r = c->verb(c->ctx, cmd);
    if (c->log && c->nlog < c->maxlog) { c->log[2 * c->nlog] = cmd; c->log[2 * c->nlog + 1] = r; c->nlog++; }
    return r;
}

static u32 param(hda_codec_t *c, int nid, int p) { return hda_verb(c, nid, 0xF00, (u32)p); }

#define AMP_OUT 0x8000
#define AMP_IN  0x4000
static void set_amp(hda_codec_t *c, int nid, int out, int idx, int mute, u32 caps)
{
    u32 off = caps & 0x7F, steps = (caps >> 8) & 0x7F;
    u32 gain = off <= steps ? off : steps;                  /* the 0 dB step */
    hda_verb(c, nid, 0x3, (out ? AMP_OUT : AMP_IN) | 0x3000 | (u32)(idx & 15) << 8 | (mute ? 0x80 : 0) | gain);
}

/* ---- names ---------------------------------------------------------------------- */
const char *hda_type_name(int t)
{
    static const char *n[16] = { "DAC", "ADC", "mixer", "selector", "pin", "power", "knob", "beep",
                                 "?8", "?9", "?10", "?11", "?12", "?13", "?14", "vendor" };
    return n[t & 15];
}

const char *hda_dev_name(int d)
{
    static const char *n[16] = { "line out", "speaker", "headphone", "CD", "S/PDIF out", "digital out",
                                 "modem line", "modem handset", "line in", "aux", "mic", "telephony",
                                 "S/PDIF in", "digital in", "reserved", "other" };
    return n[d & 15];
}

static void codec_name(hda_codec_t *c)
{
    u16 v = (u16)(c->vendor >> 16), d = (u16)c->vendor;
    const char *vn = NULL;
    switch (v) {
    case 0x10EC: fmt_snprintf(c->name, sizeof c->name, "Realtek ALC%x", d); return;
    case 0x1AF4: vn = "QEMU"; break;
    case 0x8384: vn = "SigmaTel/IDT"; break;
    case 0x111D: vn = "IDT"; break;
    case 0x14F1: vn = "Conexant"; break;
    case 0x1106: vn = "VIA"; break;
    case 0x11D4: vn = "Analog Devices"; break;
    case 0x1013: vn = "Cirrus Logic"; break;
    case 0x8086: vn = "Intel"; break;
    case 0x10DE: vn = "NVIDIA"; break;
    case 0x1002: vn = "AMD"; break;
    case 0x434D: vn = "C-Media"; break;
    case 0x1102: vn = "Creative"; break;
    }
    if (vn) fmt_snprintf(c->name, sizeof c->name, "%s codec %04x", vn, d);
    else fmt_snprintf(c->name, sizeof c->name, "codec %08x", c->vendor);
}

/* ---- parsing ------------------------------------------------------------------------- */
static void read_conns(hda_codec_t *c, int nid, hda_widget_t *w)
{
    u32 len = param(c, nid, 0x0E);
    int lng = (len & 0x80) != 0, n = (int)(len & 0x7F), per = lng ? 2 : 4;
    int prev = -1;
    w->nconn = 0;
    for (int i = 0; i < n; i += per) {
        u32 r = hda_verb(c, nid, 0xF02, (u32)i);
        for (int j = 0; j < per && i + j < n; j++) {
            u32 e = lng ? (r >> (16 * j)) & 0xFFFF : (r >> (8 * j)) & 0xFF;
            int range = lng ? (e & 0x8000) != 0 : (e & 0x80) != 0;
            int v = (int)(e & (lng ? 0x7FFF : 0x7F));
            if (range && prev >= 0 && v > prev) {
                for (int k = prev + 1; k <= v && w->nconn < HDA_MAX_CONN; k++) w->conn[w->nconn++] = (u8)k;
            } else if (w->nconn < HDA_MAX_CONN && v < 256) w->conn[w->nconn++] = (u8)v;
            prev = v;
        }
    }
}

static int is_digital(const hda_widget_t *w) { return (w->caps >> 9) & 1; }

/* Depth-first search from nid along connection lists to a widget that is
 * either the given target nid, or (target 0) an unused analog DAC (or any
 * analog DAC when allow_used). Passes only through mixers and selectors. */
static int find_path(hda_codec_t *c, int nid, int target, int want_type, const u8 *used, int allow_used,
                     hda_path_t *p, int depth, u8 *visited)
{
    hda_widget_t *w = &c->w[nid];
    p->nid[depth] = (u8)nid;
    if (depth > 0) {
        int hit = target ? nid == target
                         : (w->type == want_type && !is_digital(w) && (allow_used || !used[nid]));
        if (hit) { p->n = (u8)(depth + 1); return 1; }
        if (w->type != HDA_W_MIXER && w->type != HDA_W_SELECT) return 0;
    }
    if (depth + 1 >= HDA_MAX_PATH) return 0;
    for (int i = 0; i < w->nconn; i++) {
        int nx = w->conn[i];
        if (nx >= HDA_MAX_NID || !c->w[nx].present || visited[nx]) continue;
        visited[nx] = 1;
        p->idx[depth] = (u8)i;
        if (find_path(c, nx, target, want_type, used, allow_used, p, depth + 1, visited)) return 1;
        visited[nx] = 0;
    }
    return 0;
}

static int path_to(hda_codec_t *c, int from, int target, int want_type, const u8 *used, hda_path_t *p)
{
    for (int allow = 0; allow < 2; allow++) {
        u8 visited[HDA_MAX_NID];
        memset(visited, 0, sizeof visited);
        visited[from] = 1;
        memset(p, 0, sizeof *p);
        if (find_path(c, from, target, want_type, used, allow, p, 0, visited)) return 1;
        if (target) break;
    }
    return 0;
}

static int out_rank(const hda_widget_t *w)
{
    int dev = (w->config >> 20) & 15;
    int assoc = (w->config >> 4) & 15, seq = w->config & 15;
    int d = dev == HDA_DEV_LINEOUT ? 0 : dev == HDA_DEV_HP ? 1 : 2;
    return d << 16 | assoc << 8 | seq;
}

static int in_rank(const hda_widget_t *w)
{
    int dev = (w->config >> 20) & 15, jack = (w->config >> 30) != 2;
    switch (dev) {
    case HDA_DEV_MIC:    return jack ? 0 : 1;
    case HDA_DEV_LINEIN: return 2;
    case HDA_DEV_AUX:    return 3;
    case HDA_DEV_CD:     return 4;
    }
    return 5;
}

static int jack_sense_ok(const hda_widget_t *w)
{
    u32 conn = w->config >> 30;
    return (w->pincaps & 4) && !(w->config & 0x100) && (conn == 0 || conn == 3);
}

static void choose_ports(hda_codec_t *c)
{
    int cand[HDA_MAX_NID], n = 0, any_cfg = 0;
    for (int nid = c->first; nid < c->first + c->count; nid++) {
        hda_widget_t *w = &c->w[nid];
        if (w->present && w->type == HDA_W_PIN && (w->config >> 30) != 1) any_cfg = 1;
    }
    /* outputs */
    for (int nid = c->first; nid < c->first + c->count; nid++) {
        hda_widget_t *w = &c->w[nid];
        if (!w->present || w->type != HDA_W_PIN || !(w->pincaps & 0x10) || is_digital(w)) continue;
        int dev = (w->config >> 20) & 15;
        if (any_cfg) {
            if ((w->config >> 30) == 1) continue;           /* "no physical connection" */
            if (dev != HDA_DEV_LINEOUT && dev != HDA_DEV_SPEAKER && dev != HDA_DEV_HP) continue;
        }
        cand[n++] = nid;
    }
    for (int i = 1; i < n; i++)                             /* sort by device, association, sequence */
        for (int j = i; j > 0 && out_rank(&c->w[cand[j]]) < out_rank(&c->w[cand[j - 1]]); j--) {
            int t = cand[j]; cand[j] = cand[j - 1]; cand[j - 1] = t;
        }
    u8 used[HDA_MAX_NID];
    memset(used, 0, sizeof used);
    int lineout_assoc_seen[16] = { 0 };
    c->nout = 0;
    for (int i = 0; i < n && c->nout < HDA_MAX_OUT; i++) {
        hda_widget_t *w = &c->w[cand[i]];
        int dev = any_cfg ? (int)((w->config >> 20) & 15) : HDA_DEV_LINEOUT;
        int assoc = (w->config >> 4) & 15;
        if (any_cfg && dev == HDA_DEV_LINEOUT && assoc != 15) {
            if (lineout_assoc_seen[assoc]) continue;        /* surround jacks of the same group */
            lineout_assoc_seen[assoc] = 1;
        }
        hda_port_t *p = &c->out[c->nout];
        memset(p, 0, sizeof *p);
        if (!path_to(c, cand[i], 0, HDA_W_DAC, used, &p->path)) continue;
        p->pin = (u8)cand[i];
        p->conv = p->path.nid[p->path.n - 1];
        p->dev = (u8)dev;
        p->jack = (w->config >> 30) != 2;
        p->sense = (u8)jack_sense_ok(w);
        p->enabled = 1;
        used[p->conv] = 1;
        c->nout++;
    }
    /* inputs: pins by preference, each with an ADC that reaches it */
    n = 0;
    for (int nid = c->first; nid < c->first + c->count; nid++) {
        hda_widget_t *w = &c->w[nid];
        if (!w->present || w->type != HDA_W_PIN || !(w->pincaps & 0x20) || is_digital(w)) continue;
        if (any_cfg && (w->config >> 30) == 1) continue;
        int dev = (w->config >> 20) & 15;
        if (any_cfg && dev != HDA_DEV_MIC && dev != HDA_DEV_LINEIN && dev != HDA_DEV_AUX && dev != HDA_DEV_CD) continue;
        cand[n++] = nid;
    }
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && in_rank(&c->w[cand[j]]) < in_rank(&c->w[cand[j - 1]]); j--) {
            int t = cand[j]; cand[j] = cand[j - 1]; cand[j - 1] = t;
        }
    memset(used, 0, sizeof used);
    c->nin = 0;
    for (int i = 0; i < n && c->nin < HDA_MAX_IN; i++) {
        hda_port_t *p = &c->in[c->nin];
        memset(p, 0, sizeof *p);
        int found = 0;
        for (int pass = 0; pass < 2 && !found; pass++)
            for (int adc = c->first; adc < c->first + c->count && !found; adc++) {
                hda_widget_t *a = &c->w[adc];
                if (!a->present || a->type != HDA_W_ADC || is_digital(a) || (pass == 0 && used[adc])) continue;
                if (path_to(c, adc, cand[i], 0, used, &p->path)) { found = 1; p->conv = (u8)adc; }
            }
        if (!found) continue;
        hda_widget_t *w = &c->w[cand[i]];
        p->pin = (u8)cand[i];
        p->dev = (u8)(any_cfg ? (w->config >> 20) & 15 : HDA_DEV_LINEIN);
        p->jack = (w->config >> 30) != 2;
        p->sense = (u8)jack_sense_ok(w);
        used[p->conv] = 1;
        c->nin++;
    }
}

int hda_codec_parse(hda_codec_t *c)
{
    memset(c->w, 0, sizeof c->w);
    c->afg = 0; c->nout = c->nin = 0;
    c->vendor = param(c, 0, 0x00);
    if (c->vendor == 0 || c->vendor == ~0u) return -1;
    c->revision = param(c, 0, 0x02);
    codec_name(c);
    u32 sub = param(c, 0, 0x04);
    int start = (sub >> 16) & 0xFF, cnt = sub & 0xFF;
    for (int nid = start; nid < start + cnt; nid++)
        if ((param(c, nid, 0x05) & 0xFF) == 1) { c->afg = nid; break; }
    if (!c->afg) return -1;                                 /* a modem codec */
    hda_verb(c, c->afg, 0x705, 0);                          /* power state D0 */
    c->subsys = hda_verb(c, c->afg, 0xF20, 0);
    c->afg_pcm = param(c, c->afg, 0x0A);
    c->afg_formats = param(c, c->afg, 0x0B);
    c->afg_inamp = param(c, c->afg, 0x0D);
    c->afg_outamp = param(c, c->afg, 0x12);
    c->afg_power = param(c, c->afg, 0x0F);
    c->gpio_count = (int)(param(c, c->afg, 0x11) & 0xFF);
    sub = param(c, c->afg, 0x04);
    c->first = (sub >> 16) & 0xFF;
    c->count = sub & 0xFF;
    if (c->first >= HDA_MAX_NID) c->count = 0;
    else if (c->first + c->count > HDA_MAX_NID) c->count = HDA_MAX_NID - c->first;
    for (int nid = c->first; nid < c->first + c->count; nid++) {
        hda_widget_t *w = &c->w[nid];
        w->caps = param(c, nid, 0x09);
        if (w->caps == ~0u) continue;
        w->present = 1;
        w->type = (u8)((w->caps >> 20) & 15);
        if (w->caps & 8) { w->inamp = param(c, nid, 0x0D); w->outamp = param(c, nid, 0x12); }
        else { w->inamp = c->afg_inamp; w->outamp = c->afg_outamp; }
        if (w->type == HDA_W_DAC || w->type == HDA_W_ADC) {
            if (w->caps & 0x10) { w->pcm = param(c, nid, 0x0A); w->formats = param(c, nid, 0x0B); }
            else { w->pcm = c->afg_pcm; w->formats = c->afg_formats; }
        }
        if (w->type == HDA_W_PIN) {
            w->pincaps = param(c, nid, 0x0C);
            w->config = hda_verb(c, nid, 0xF1C, 0);
        }
        if (w->caps & 0x100) read_conns(c, nid, w);
    }
    choose_ports(c);
    return 0;
}

/* ---- set-up ------------------------------------------------------------------------------- */
static void route(hda_codec_t *c, const hda_path_t *p)
{
    for (int i = 0; i < p->n; i++) {
        int nid = p->nid[i];
        hda_widget_t *w = &c->w[nid];
        if (w->caps & 0x400) hda_verb(c, nid, 0x705, 0);    /* widget power D0 */
        if (i < p->n - 1) {
            if (w->nconn > 1 && w->type != HDA_W_MIXER) { hda_verb(c, nid, 0x701, p->idx[i]); w->sel = p->idx[i]; }
            if (w->caps & 2) {                              /* input amplifier(s) */
                if (w->type == HDA_W_MIXER)
                    for (int j = 0; j < w->nconn && j < 16; j++) set_amp(c, nid, 0, j, j != p->idx[i], w->inamp);
                else set_amp(c, nid, 0, p->idx[i], 0, w->inamp);
            }
        }
        if (w->caps & 4) set_amp(c, nid, 1, 0, 0, w->outamp);
    }
}

static void pin_out(hda_codec_t *c, hda_port_t *p, int on)
{
    hda_widget_t *w = &c->w[p->pin];
    u32 v = on ? 0x40 : 0;
    if (on && p->dev == HDA_DEV_HP && (w->pincaps & 8)) v |= 0x80;
    hda_verb(c, p->pin, 0x707, v);
    p->enabled = (u8)on;
}

void hda_codec_setup(hda_codec_t *c)
{
    if (!c->afg) return;
    hda_codec_power(c, 0);
    for (int i = 0; i < c->nout; i++) {
        hda_port_t *p = &c->out[i];
        hda_widget_t *w = &c->w[p->pin];
        route(c, &p->path);
        pin_out(c, p, 1);
        if (w->pincaps & 0x10000) {                         /* EAPD: external amplifier on */
            u32 e = hda_verb(c, p->pin, 0xF0C, 0);
            hda_verb(c, p->pin, 0x70C, (e & 0xFF) | 2);
        }
    }
    for (int i = c->nin - 1; i >= 0; i--) {                /* in[0] (the one recorded) last: shared selectors end up on it */
        hda_port_t *p = &c->in[i];
        hda_widget_t *w = &c->w[p->pin];
        route(c, &p->path);
        u32 v = 0x20;
        if (p->dev == HDA_DEV_MIC) v |= (w->pincaps & 0x1000) ? 4 : (w->pincaps & 0x200) ? 1 : 0;
        hda_verb(c, p->pin, 0x707, v);
        if (w->caps & 2) set_amp(c, p->pin, 0, 0, 0, w->inamp);
    }
    if (c->gpio_mask) hda_codec_gpio(c, c->gpio_mask);
    c->muted = 0;
    hda_codec_jack_poll(c);
}

void hda_codec_stream(hda_codec_t *c, int dir, int tag, u16 fmt)
{
    u8 done[HDA_MAX_NID];
    memset(done, 0, sizeof done);
    int n = dir ? (c->nin ? 1 : 0) : c->nout;
    for (int i = 0; i < n; i++) {
        int conv = dir ? c->in[i].conv : c->out[i].conv;
        if (done[conv]) continue;
        done[conv] = 1;
        hda_verb(c, conv, 0x706, (u32)(tag & 15) << 4);     /* stream tag, first channel 0 */
        if (tag) hda_verb(c, conv, 0x2, fmt);
    }
}

void hda_codec_mute(hda_codec_t *c, int mute)
{
    for (int i = 0; i < c->nout; i++) {
        hda_path_t *p = &c->out[i].path;
        for (int k = 0; k < p->n; k++) {
            hda_widget_t *w = &c->w[p->nid[k]];
            if (w->caps & 4) set_amp(c, p->nid[k], 1, 0, mute, w->outamp);
        }
    }
    c->muted = mute;
}

int hda_codec_jack_poll(hda_codec_t *c)
{
    int hp_sense = 0, hp_in = 0, changed = 0;
    for (int i = 0; i < c->nout; i++) {
        hda_port_t *p = &c->out[i];
        if (!p->sense) continue;
        if (c->w[p->pin].pincaps & 2) hda_verb(c, p->pin, 0x709, 0);   /* trigger required */
        u32 r = hda_verb(c, p->pin, 0xF09, 0);
        u8 now = r != ~0u && (r >> 31);
        if (now != p->present) changed = 1;
        p->present = now;
        if (p->dev == HDA_DEV_HP) { hp_sense = 1; if (now) hp_in = 1; }
    }
    if (!hp_sense) return 0;
    for (int i = 0; i < c->nout; i++) {
        hda_port_t *p = &c->out[i];
        if (p->dev != HDA_DEV_SPEAKER) continue;
        if (p->enabled != !hp_in) { pin_out(c, p, !hp_in); changed = 1; }
    }
    return changed;
}

void hda_codec_power(hda_codec_t *c, int d)
{
    if (!c->afg) return;
    hda_verb(c, c->afg, 0x705, (u32)d);
    for (int nid = c->first; nid < c->first + c->count; nid++)
        if (c->w[nid].present && (c->w[nid].caps & 0x400)) hda_verb(c, nid, 0x705, (u32)d);
}

void hda_codec_gpio(hda_codec_t *c, u32 mask)
{
    if (!c->afg || !c->gpio_count) return;
    mask &= (1u << c->gpio_count) - 1;
    hda_verb(c, c->afg, 0x716, mask);                       /* enable */
    hda_verb(c, c->afg, 0x717, mask);                       /* direction: output */
    hda_verb(c, c->afg, 0x715, mask);                       /* data: high */
    c->gpio_mask = mask;
}

/* ---- formats ------------------------------------------------------------------------------- */
u16 hda_fmt_word(u32 rate, int bits, int channels)
{
    u32 base44 = rate % 11025 == 0, base = base44 ? 44100 : 48000;
    u32 mult = 1, div = 1;
    for (u32 m = 1; m <= 4; m++)
        for (u32 d = 1; d <= 8; d++)
            if (base * m / d == rate && base * m % d == 0) { mult = m; div = d; goto found; }
found:;
    u32 b = bits == 8 ? 0 : bits == 20 ? 2 : bits == 24 ? 3 : bits == 32 ? 4 : 1;
    return (u16)(base44 << 14 | (mult - 1) << 11 | (div - 1) << 8 | b << 4 | (u32)((channels - 1) & 15));
}

int hda_rate_ok(u32 pcm, u32 rate)
{
    static const u32 r[12] = { 8000, 11025, 16000, 22050, 32000, 44100, 48000, 88200, 96000, 176400, 192000, 384000 };
    for (int i = 0; i < 12; i++) if (r[i] == rate) return (pcm >> i) & 1;
    return 0;
}

/* ---- description (shell "sound widgets") ---------------------------------------------------- */
static void path_text(hda_codec_t *c, const hda_path_t *p, char *b, int n)
{
    int k = 0;
    for (int i = 0; i < p->n && k < n - 16; i++)
        k += fmt_snprintf(b + k, (size_t)(n - k), "%s0x%02x %s", i ? " <- " : "", p->nid[i], hda_type_name(c->w[p->nid[i]].type));
}

void hda_codec_describe(hda_codec_t *c, void (*out)(void *ctx, const char *line), void *ctx)
{
    char l[200], pt[120];
    fmt_snprintf(l, sizeof l, "codec %d: %s (vendor %08x rev %08x subsystem %08x), AFG node 0x%02x, widgets 0x%02x-0x%02x, %d GPIOs",
                 c->cad, c->name, c->vendor, c->revision, c->subsys, c->afg, c->first, c->first + c->count - 1, c->gpio_count);
    out(ctx, l);
    for (int nid = c->first; nid < c->first + c->count; nid++) {
        hda_widget_t *w = &c->w[nid];
        if (!w->present) continue;
        int k = fmt_snprintf(l, sizeof l, "  0x%02x %-8s %s%s%s%s", nid, hda_type_name(w->type),
                             (w->caps & 1) ? "stereo" : "mono", (w->caps & 0x200) ? " digital" : "",
                             (w->caps & 2) ? " in-amp" : "", (w->caps & 4) ? " out-amp" : "");
        if (w->type == HDA_W_PIN)
            k += fmt_snprintf(l + k, sizeof l - (size_t)k, " [%s, %s%s%s%s] cfg %08x", hda_dev_name((int)(w->config >> 20)),
                              (w->config >> 30) == 1 ? "none" : (w->config >> 30) == 2 ? "fixed" : "jack",
                              (w->pincaps & 0x10) ? " out" : "", (w->pincaps & 0x20) ? " in" : "",
                              (w->pincaps & 0x10000) ? " eapd" : "", w->config);
        if (w->type == HDA_W_DAC || w->type == HDA_W_ADC)
            k += fmt_snprintf(l + k, sizeof l - (size_t)k, " rates %03x", w->pcm & 0xFFF);
        if (w->nconn) {
            k += fmt_snprintf(l + k, sizeof l - (size_t)k, " <-");
            for (int i = 0; i < w->nconn && k < (int)sizeof l - 8; i++)
                k += fmt_snprintf(l + k, sizeof l - (size_t)k, " %02x", w->conn[i]);
        }
        out(ctx, l);
    }
    for (int i = 0; i < c->nout; i++) {
        hda_port_t *p = &c->out[i];
        path_text(c, &p->path, pt, sizeof pt);
        fmt_snprintf(l, sizeof l, "  output %d: %s (%s)%s%s: %s", i, hda_dev_name(p->dev), p->jack ? "jack" : "internal",
                     p->sense ? (p->present ? ", plugged in" : ", empty") : "", p->enabled ? "" : ", off", pt);
        out(ctx, l);
    }
    for (int i = c->nin - 1; i >= 0; i--) {                /* in[0] (the one recorded) last: shared selectors end up on it */
        hda_port_t *p = &c->in[i];
        path_text(c, &p->path, pt, sizeof pt);
        fmt_snprintf(l, sizeof l, "  input %d: %s (%s)%s: %s", i, hda_dev_name(p->dev), p->jack ? "jack" : "internal",
                     i == 0 ? ", recording" : "", pt);
        out(ctx, l);
    }
    if (!c->nout) out(ctx, "  (no analog output path)");
}
