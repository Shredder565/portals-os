/*
 * test_host.c - host-side unit tests of Portals' sound code (run by
 * tests/audio/run-host.sh): the mixer maths and resampler (dsp.c) and the
 * HD Audio codec widget-graph parser and path choice (hda_codec.c), built
 * with -DAUDIO_HOST.
 *
 *   test_host                 all built-in tests
 *   test_host FILE.verbs ...  also parse codecs from captured verb dumps
 *                             ("sound dump" output: VERB <command> <response>)
 *                             and print the paths found (with --expect TEXT:
 *                             compare to the expected summary)
 * Codec models: a laptop codec laid out like a Realtek ALC269 (headphone
 * jack + internal speaker with EAPD, mic jack + internal mic, an analog
 * loopback mixer, a digital S/PDIF pin and DAC that must be ignored, a
 * connection list with a range entry) and a desktop codec (rear line outs
 * of one association = front/surround/center, a front headphone jack).
 */
#include <math.h>
#include <stdlib.h>
#include "audio.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- dsp ------------------------------------------------------------------- */
static void test_sin(void)
{
    double worst = 0;
    for (u64 p = 0; p < (1ull << 32); p += 9973 * 1024 + 7) {
        double want = sin(2 * M_PI * (double)p / 4294967296.0) * 32767;
        double e = fabs(dsp_sin((u32)p) - want);
        if (e > worst) worst = e;
    }
    CHECK(worst <= 1.0, "dsp_sin max error %.3f", worst);
    CHECK(dsp_sin(0) == 0 && dsp_sin(1u << 30) == 32767 && dsp_sin(3u << 30) == -32767, "dsp_sin quarter points");
}

static void test_formats(void)
{
    audio_fmt_t u8m = { 11025, 1, 8, 0, 1 }, s16s = { 48000, 2, 16, 0, 4 }, s24s = { 48000, 2, 24, 0, 6 },
                f32s = { 48000, 2, 32, 1, 8 }, s32m = { 96000, 1, 32, 0, 4 }, bad = { 48000, 2, 16, 0, 3 };
    CHECK(dsp_fmt_ok(&u8m) && dsp_fmt_ok(&s16s) && dsp_fmt_ok(&s24s) && dsp_fmt_ok(&f32s) && dsp_fmt_ok(&s32m), "formats ok");
    CHECK(!dsp_fmt_ok(&bad), "bad block align refused");
    s32 out[8];
    u8 b8[3] = { 0x80, 0xFF, 0x00 };
    dsp_decode(&u8m, b8, 3, out);
    CHECK(out[0] == 0 && out[1] == 0 && out[2] == 127 * 256 && out[3] == out[2] && out[4] == -32768, "8-bit unsigned mono");
    u8 b24[6] = { 0x00, 0x34, 0x12, 0x00, 0x00, 0x80 };
    dsp_decode(&s24s, b24, 1, out);
    CHECK(out[0] == 0x1234 && out[1] == -32768, "24-bit: %d %d", out[0], out[1]);
    float fl[2] = { 0.5f, -2.0f };
    dsp_decode(&f32s, (u8 *)fl, 1, out);
    CHECK(out[0] == 16383 && out[1] == -32768, "float: %d %d", out[0], out[1]);
    s16 pcm[4] = { 1000, -2000, 32767, -32768 }, back[4];
    dsp_decode(&s16s, (u8 *)pcm, 2, out);
    dsp_encode(&s16s, out, 2, (u8 *)back);
    CHECK(!memcmp(pcm, back, sizeof pcm), "16-bit round trip");
    s32 st[2] = { 1000, 3000 };
    s16 mono;
    audio_fmt_t s16m = { 16000, 1, 16, 0, 2 };
    dsp_encode(&s16m, st, 1, (u8 *)&mono);
    CHECK(mono == 2000, "stereo to mono %d", mono);
}

static void test_mix(void)
{
    s32 acc[8] = { 0 }, a[8] = { 20000, -20000, 100, -100, 30000, 0, 0, 0 }, b[8] = { 20000, -20000, 100, 100, 30000, 0, 0, 0 };
    dsp_mix(acc, a, 4, 65536, 65536);
    dsp_mix(acc, b, 4, dsp_gain(0x8000), dsp_gain(0xFFFF));
    CHECK(acc[0] == 30000 && acc[1] == -40000 && acc[2] == 150 && acc[3] == 0, "mix with gain: %d %d %d %d", acc[0], acc[1], acc[2], acc[3]);
    s16 o[8];
    int c = dsp_clip16(acc, o, 4);
    CHECK(c == 2 && o[1] == -32768 && o[4] == 32767 && o[0] == 30000, "clip: %d %d %d", c, o[1], o[4]);
    CHECK(dsp_gain(0) == 0 && dsp_gain(0xFFFF) == 65536, "gain ends");
}

/* sine through the resampler in uneven chunks, as the mixer feeds it */
static double measure(const s32 *x, int n, int rate, double f, double *freq_out)
{
    double re = 0, im = 0;
    int start = n / 10, len = n - 2 * start;
    for (int i = start; i < start + len; i++) { re += x[2 * i] * cos(2 * M_PI * f * i / rate); im += x[2 * i] * sin(2 * M_PI * f * i / rate); }
    int zc = 0, first = -1, last = -1;
    for (int i = start + 1; i < start + len; i++)
        if (x[2 * i - 2] < 0 && x[2 * i] >= 0) { if (first < 0) first = i; last = i; zc++; }
    *freq_out = zc > 1 ? (double)(zc - 1) * rate / (last - first) : 0;
    return 2 * sqrt(re * re + im * im) / len;
}

static void test_resampler(u32 in_rate, u32 out_rate, double f)
{
    int n_in = (int)in_rate;                        /* 1 s */
    s32 *in = malloc(sizeof(s32) * 2 * (size_t)n_in);
    int n_out_max = (int)((u64)n_in * out_rate / in_rate) + 16;
    s32 *out = malloc(sizeof(s32) * 2 * (size_t)n_out_max), *out1 = malloc(sizeof(s32) * 2 * (size_t)n_out_max);
    for (int i = 0; i < n_in; i++) in[2 * i] = in[2 * i + 1] = (s32)lrint(16000 * sin(2 * M_PI * f * i / in_rate));
    /* in chunks of 1..512 output frames, taking only what dsp_rs_need says */
    dsp_rs_t r;
    dsp_rs_init(&r, in_rate, out_rate);
    int pos = 0, made = 0, seed = 1;
    while (made < n_out_max - 4) {
        seed = seed * 1103515245 + 12345;
        int want = 1 + ((seed >> 16) & 511);
        int need = dsp_rs_need(&r, want), take = need < n_in - pos ? need : n_in - pos, used = 0;
        int got = dsp_rs_run(&r, in + 2 * pos, take, &used, out + 2 * made, want);
        CHECK(used == take, "%u->%u: used %d of %d", in_rate, out_rate, used, take);
        pos += used; made += got;
        if (got < want) break;
    }
    /* one pass */
    dsp_rs_t r1;
    dsp_rs_init(&r1, in_rate, out_rate);
    int used1 = 0, made1 = dsp_rs_run(&r1, in, n_in, &used1, out1, n_out_max);
    CHECK(made == made1 && !memcmp(out, out1, sizeof(s32) * 2 * (size_t)made), "%u->%u: chunked == one pass (%d / %d)", in_rate, out_rate, made, made1);
    double expect = (double)n_in * out_rate / in_rate;
    CHECK(fabs(made - expect) <= 2, "%u->%u: %d frames out of %d (expected %.1f)", in_rate, out_rate, made, n_in, expect);
    double fr, a = measure(out, made, (int)out_rate, f, &fr);
    CHECK(fabs(fr - f) < 1.0, "%u->%u: frequency %.2f Hz (want %.0f)", in_rate, out_rate, fr, f);
    /* linear interpolation: the response of a triangle filter, sinc^2(f / input rate) */
    double x = M_PI * f / in_rate, h = in_rate == out_rate ? 1 : (sin(x) / x) * (sin(x) / x);
    CHECK(a > 16000 * h - 150 && a < 16100, "%u->%u: amplitude %.0f (16000 x %.4f)", in_rate, out_rate, a, h);
    printf("     resample %6u -> %6u Hz, %4.0f Hz sine: %d frames, %.2f Hz, amplitude %.0f\n", in_rate, out_rate, f, made, fr, a);
    free(in); free(out); free(out1);
}

static void test_fmt_words(void)
{
    CHECK(hda_fmt_word(48000, 16, 2) == 0x0011, "48k %04x", hda_fmt_word(48000, 16, 2));
    CHECK(hda_fmt_word(44100, 16, 2) == 0x4011, "44.1k %04x", hda_fmt_word(44100, 16, 2));
    CHECK(hda_fmt_word(96000, 24, 2) == 0x0831, "96k/24 %04x", hda_fmt_word(96000, 24, 2));
    CHECK(hda_fmt_word(22050, 16, 1) == 0x4110, "22.05k mono %04x", hda_fmt_word(22050, 16, 1));
    CHECK(hda_fmt_word(8000, 16, 2) == 0x0511, "8k %04x", hda_fmt_word(8000, 16, 2));
    CHECK(hda_rate_ok(0x1fc, 48000) && hda_rate_ok(0x1fc, 44100) && !hda_rate_ok(0x1fc, 8000), "rate bits");
}

/* ---- codec models ------------------------------------------------------------- */
typedef struct mw { int nid; u32 caps, pincaps, config; int n; u8 raw[16]; } mw;
typedef struct model {
    u32 vendor, subsys, gpio;
    int first, count;
    const mw *w;
    u8 present[128];                /* jack sense */
    u32 pinctl[128], eapd[128], sel[128], power[128], amp_sets, gpio_data;
    u32 amp_in_mute[128][16];       /* 1 muted, 2 unmuted, 0 untouched */
} model;

static const mw *find_w(model *m, int nid)
{
    for (const mw *w = m->w; w->nid; w++) if (w->nid == nid) return w;
    return NULL;
}

#define AMPCAP 0x80052727u          /* mute, step 0x05, 0x27 steps, offset 0x27 */
static u32 model_verb(void *ctx, u32 cmd)
{
    model *m = ctx;
    int nid = (cmd >> 20) & 0xFF;
    u32 v4 = (cmd >> 16) & 0xF, verb, pl;
    if (v4 == 7 || v4 == 0xF) { verb = (cmd >> 8) & 0xFFF; pl = cmd & 0xFF; } else { verb = v4; pl = cmd & 0xFFFF; }
    const mw *w = find_w(m, nid);
    if (verb == 0xF00) {
        if (nid == 0) return pl == 0 ? m->vendor : pl == 2 ? 0x100004 : pl == 4 ? (1u << 16 | 1) : 0;
        if (nid == 1) switch (pl) {
            case 0x04: return (u32)m->first << 16 | (u32)m->count;
            case 0x05: return 1;
            case 0x0A: return 0x000E07E0;              /* 16/20/24-bit, 32k..192k */
            case 0x0B: return 1;
            case 0x0D: case 0x12: return AMPCAP;
            case 0x0F: return 0x0F;
            case 0x11: return m->gpio;
            default: return 0;
        }
        if (!w) return 0;
        switch (pl) {
        case 0x09: return w->caps;
        case 0x0C: return w->pincaps;
        case 0x0E: return (u32)w->n;
        case 0x0D: case 0x12: return AMPCAP;
        case 0x0A: return 0x000E07E0;
        }
        return 0;
    }
    switch (verb) {
    case 0xF02: { u32 r = 0; for (int j = 0; j < 4 && (int)pl + j < (w ? w->n : 0); j++) r |= (u32)w->raw[pl + j] << (8 * j); return r; }
    case 0xF1C: return w ? w->config : 0;
    case 0xF20: return m->subsys;
    case 0xF09: return m->present[nid] ? 0x80000000u : 0;
    case 0xF0C: return m->eapd[nid];
    case 0x70C: m->eapd[nid] = pl; return 0;
    case 0x707: m->pinctl[nid] = pl; return 0;
    case 0x701: m->sel[nid] = pl; return 0;
    case 0x705: m->power[nid] = pl; return 0;
    case 0x715: m->gpio_data = pl; return 0;
    case 0x3:
        m->amp_sets++;
        if (pl & 0x4000) m->amp_in_mute[nid][(pl >> 8) & 15] = (pl & 0x80) ? 1 : 2;
        return 0;
    }
    return 0;
}

/* widget caps: type << 20 | flags. 1 stereo, 2 in-amp, 4 out-amp, 8 amp override, 0x100 conn list, 0x200 digital, 0x400 power ctl */
#define WC(t, f) ((u32)(t) << 20 | (f))
static const mw laptop[] = {        /* like a Realtek ALC269 in a laptop */
    { 0x02, WC(0, 0x405), 0, 0, 0, { 0 } },
    { 0x03, WC(0, 0x405), 0, 0, 0, { 0 } },
    { 0x06, WC(0, 0x601), 0, 0, 0, { 0 } },                                  /* S/PDIF DAC (digital) */
    { 0x07, WC(1, 0x503), 0, 0, 1, { 0x24 } },
    { 0x08, WC(1, 0x503), 0, 0, 1, { 0x23 } },
    { 0x0b, WC(2, 0x103), 0, 0, 3, { 0x18, 0x80 | 0x1b, 0x1d } },            /* loopback mixer: 18, range ..1b, 1d */
    { 0x0c, WC(2, 0x107), 0, 0, 2, { 0x02, 0x0b } },
    { 0x0d, WC(2, 0x107), 0, 0, 2, { 0x03, 0x0b } },
    { 0x14, WC(4, 0x505), 0x10014, 0x90170110, 2, { 0x0c, 0x0d } },          /* speaker, fixed, EAPD */
    { 0x15, WC(4, 0x505), 0x1001c, 0x0221101f, 2, { 0x0c, 0x0d } },          /* headphone jack, presence detect, HP drive */
    { 0x18, WC(4, 0x507), 0x1737, 0x02a11030, 2, { 0x0c, 0x0d } },           /* mic jack (VRef 80%) */
    { 0x19, WC(4, 0x503), 0x1724, 0x99a30920, 0, { 0 } },                    /* internal mic */
    { 0x1a, WC(4, 0x503), 0x1724, 0x411111f0, 0, { 0 } },                    /* not connected */
    { 0x1b, WC(4, 0x507), 0x0037, 0x411111f0, 2, { 0x0c, 0x0d } },           /* not connected */
    { 0x1d, WC(4, 0x400), 0x0020, 0x40000001, 0, { 0 } },                    /* PC beep in, not connected */
    { 0x1e, WC(4, 0x701), 0x0010, 0x01441120, 1, { 0x06 } },                 /* S/PDIF out (digital) */
    { 0x20, WC(15, 0x40), 0, 0, 0, { 0 } },                                   /* vendor (coefficients) */
    { 0x23, WC(2, 0x10b), 0, 0, 4, { 0x18, 0x19, 0x1a, 0x0b } },
    { 0x24, WC(2, 0x10b), 0, 0, 2, { 0x18, 0x19 } },
    { 0, 0, 0, 0, 0, { 0 } }
};
static const mw desktop[] = {       /* rear: front/surround/center line outs (assoc 1), front panel HP (assoc 2) */
    { 0x02, WC(0, 0x405), 0, 0, 0, { 0 } },
    { 0x03, WC(0, 0x405), 0, 0, 0, { 0 } },
    { 0x04, WC(0, 0x405), 0, 0, 0, { 0 } },
    { 0x05, WC(0, 0x405), 0, 0, 0, { 0 } },
    { 0x09, WC(1, 0x503), 0, 0, 1, { 0x22 } },
    { 0x14, WC(4, 0x505), 0x10014, 0x01014010, 1, { 0x02 } },                /* rear green: line out, assoc 1 seq 0 */
    { 0x15, WC(4, 0x505), 0x10014, 0x01011012, 1, { 0x03 } },                /* rear black: surround, seq 2 */
    { 0x16, WC(4, 0x505), 0x10014, 0x01016011, 1, { 0x04 } },                /* rear orange: center/LFE, seq 1 */
    { 0x1b, WC(4, 0x505), 0x1001c, 0x02214020, 1, { 0x05 } },                /* front HP, assoc 2 */
    { 0x18, WC(4, 0x503), 0x1724, 0x01a19040, 0, { 0 } },                    /* rear mic */
    { 0x1a, WC(4, 0x503), 0x0024, 0x0181304f, 0, { 0 } },                    /* rear line in */
    { 0x22, WC(3, 0x10b), 0, 0, 2, { 0x1a, 0x18 } },                         /* capture selector */
    { 0, 0, 0, 0, 0, { 0 } }
};

static void test_laptop(void)
{
    static model m;
    memset(&m, 0, sizeof m);
    m.vendor = 0x10ec0269; m.subsys = 0x1025047c; m.gpio = 2; m.first = 2; m.count = 0x23; m.w = laptop;
    static hda_codec_t c;
    memset(&c, 0, sizeof c);
    c.verb = model_verb; c.ctx = &m;
    CHECK(hda_codec_parse(&c) == 0, "laptop parse");
    CHECK(!strcmp(c.name, "Realtek ALC269"), "name %s", c.name);
    hda_widget_t *lb = &c.w[0x0b];
    CHECK(lb->nconn == 5 && lb->conn[1] == 0x19 && lb->conn[3] == 0x1b && lb->conn[4] == 0x1d, "connection range expanded (%d)", lb->nconn);
    CHECK(c.nout == 2, "laptop outputs %d", c.nout);
    if (c.nout == 2) {
        CHECK(c.out[0].pin == 0x15 && c.out[0].dev == HDA_DEV_HP && c.out[0].conv == 0x02 && c.out[0].sense, "headphone first, DAC 02");
        CHECK(c.out[1].pin == 0x14 && c.out[1].dev == HDA_DEV_SPEAKER && c.out[1].conv == 0x03 && !c.out[1].jack, "speaker gets the other DAC (03)");
        CHECK(c.out[0].path.n == 3 && c.out[0].path.nid[1] == 0x0c && c.out[0].path.idx[1] == 0, "HP path 15 <- 0c <- 02");
    }
    CHECK(c.nin == 2 && c.in[0].pin == 0x18 && c.in[0].conv == 0x07 && c.in[1].pin == 0x19 && c.in[1].conv == 0x08,
          "inputs: mic jack via ADC 07, internal mic via ADC 08 (%d: %02x/%02x)", c.nin, c.in[0].pin, c.in[0].conv);
    hda_codec_setup(&c);
    CHECK(m.pinctl[0x15] == 0xC0 && m.pinctl[0x14] == 0x40, "pin controls HP %02x speaker %02x", m.pinctl[0x15], m.pinctl[0x14]);
    CHECK(m.eapd[0x14] == 2 && m.eapd[0x15] == 2, "EAPD on");
    CHECK(m.pinctl[0x18] == 0x24 && m.pinctl[0x19] == 0x24, "mic pins: input + VRef 80%% (%02x)", m.pinctl[0x18]);
    CHECK(m.amp_in_mute[0x0c][0] == 2 && m.amp_in_mute[0x0c][1] == 1, "output mixer: DAC unmuted, loopback muted");
    CHECK(m.amp_in_mute[0x24][0] == 2 && m.amp_in_mute[0x24][1] == 1, "capture mixer 24: mic jack only");
    CHECK(m.amp_in_mute[0x23][1] == 2 && m.amp_in_mute[0x23][0] == 1 && m.amp_in_mute[0x23][3] == 1, "capture mixer 23: internal mic only");
    CHECK(m.power[0x01] == 0 && m.power[0x02] == 0, "D0");
    CHECK(m.pinctl[0x1e] == 0 && m.pinctl[0x1a] == 0, "digital and unconnected pins untouched");
    /* headphones: speaker off, then back on */
    m.present[0x15] = 1;
    CHECK(hda_codec_jack_poll(&c) == 1 && m.pinctl[0x14] == 0 && c.out[0].present, "headphones in: speaker off");
    CHECK(hda_codec_jack_poll(&c) == 0, "no change");
    m.present[0x15] = 0;
    CHECK(hda_codec_jack_poll(&c) == 1 && m.pinctl[0x14] == 0x40, "headphones out: speaker on");
    hda_codec_gpio(&c, 1);
    CHECK(m.gpio_data == 1 && c.gpio_mask == 1, "GPIO");
    hda_codec_mute(&c, 1);
    CHECK(c.muted == 1, "mute");
    char buf[4096]; int k = 0;
    void out(void *ctx, const char *l) { (void)ctx; k += snprintf(buf + k, sizeof buf - (size_t)k, "%s\n", l); }
    hda_codec_describe(&c, out, NULL);
    CHECK(strstr(buf, "output 0: headphone (jack), empty: 0x15 pin <- 0x0c mixer <- 0x02 DAC") != NULL, "describe:\n%s", buf);
}

static void test_desktop(void)
{
    static model m;
    memset(&m, 0, sizeof m);
    m.vendor = 0x10ec0887; m.first = 2; m.count = 0x21; m.w = desktop;
    static hda_codec_t c;
    memset(&c, 0, sizeof c);
    c.verb = model_verb; c.ctx = &m;
    CHECK(hda_codec_parse(&c) == 0, "desktop parse");
    CHECK(c.nout == 2 && c.out[0].pin == 0x14 && c.out[0].dev == HDA_DEV_LINEOUT && c.out[1].pin == 0x1b && c.out[1].dev == HDA_DEV_HP,
          "desktop: front line out + front-panel headphone, no surround jacks (%d)", c.nout);
    CHECK(c.nin == 2 && c.in[0].pin == 0x18 && c.in[1].pin == 0x1a, "desktop: rear mic, then line in");
    hda_codec_setup(&c);
    CHECK(m.sel[0x22] == 1, "capture selector points at the mic (%u)", m.sel[0x22]);
}

/* ---- captured verb dumps ("sound dump") ------------------------------------------ */
typedef struct { u32 *cmd, *resp; int n, pos; } dump;
static u32 dump_verb(void *ctx, u32 cmd)
{
    dump *d = ctx;
    for (int k = 0; k < d->n; k++) { int i = (d->pos + k) % d->n; if (d->cmd[i] == cmd) { d->pos = i + 1; return d->resp[i]; } }
    return 0;                                       /* set verbs (not in the dump): 0 like a codec */
}

static int test_dump(const char *path, const char *expect)
{
    FILE *f = fopen(path, "r");
    if (!f) { printf("FAIL cannot open %s\n", path); fails++; return 1; }
    static u32 cmd[4096], resp[4096];
    dump d = { cmd, resp, 0, 0 };
    char line[256];
    while (fgets(line, sizeof line, f) && d.n < 4096) {
        char *p = strstr(line, "VERB ");
        unsigned a, b;
        if (p && sscanf(p + 5, "%x %x", &a, &b) == 2) { cmd[d.n] = a; resp[d.n] = b; d.n++; }
    }
    fclose(f);
    static hda_codec_t c;
    memset(&c, 0, sizeof c);
    c.verb = dump_verb; c.ctx = &d;
    c.cad = d.n ? (int)(cmd[0] >> 28) : 0;
    int r = hda_codec_parse(&c);
    char sum[512]; int k = 0;
    k += snprintf(sum + k, sizeof sum - (size_t)k, "%s:", c.name);
    for (int i = 0; i < c.nout; i++) k += snprintf(sum + k, sizeof sum - (size_t)k, " out=%s:%02x<-%02x", hda_dev_name(c.out[i].dev), c.out[i].pin, c.out[i].conv);
    for (int i = 0; i < c.nin; i++) k += snprintf(sum + k, sizeof sum - (size_t)k, " in=%s:%02x->%02x", hda_dev_name(c.in[i].dev), c.in[i].pin, c.in[i].conv);
    CHECK(r == 0 && d.n > 10, "%s: parse (%d verbs)", path, d.n);
    if (expect) CHECK(!strcmp(sum, expect), "%s: got \"%s\", expected \"%s\"", path, sum, expect);
    printf("     %s: %d verbs -> %s\n", path, d.n, sum);
    return 0;
}

int main(int argc, char **argv)
{
    test_sin();
    test_formats();
    test_mix();
    test_fmt_words();
    test_resampler(44100, 48000, 440);
    test_resampler(22050, 48000, 1000);
    test_resampler(8000, 48000, 1000);
    test_resampler(48000, 44100, 3000);
    test_resampler(48000, 16000, 1000);
    test_resampler(96000, 48000, 5000);
    test_resampler(48000, 48000, 1000);
    test_laptop();
    test_desktop();
    for (int i = 1; i < argc; i++) {
        const char *exp = NULL;
        if (i + 2 < argc && !strcmp(argv[i + 1], "--expect")) exp = argv[i + 2];
        test_dump(argv[i], exp);
        if (exp) i += 2;
    }
    printf("%s audio host tests: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}
