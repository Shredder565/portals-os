/*
 * srcreader.c - mfreadwrite.dll: the Media Foundation source reader
 * (IMFSourceReader, synchronous mode) for the formats Portals decodes
 * itself:
 *
 *   containers  AVI (also OpenDML), WAV, MP3 files (ID3v2 skipped)
 *   audio       PCM 8/16/24/32-bit and float (as they are, or converted to
 *               16-bit PCM / 32-bit float), MP3 (mp3dec.c) -> PCM or float
 *   video       Motion JPEG (jpegdec.c) -> RGB32 / ARGB32, top-down
 *               (MF_MT_DEFAULT_STRIDE = width * 4); other video codecs only
 *               as their compressed samples (their native type).
 *
 * H.264, HEVC, AV1, VP9 are not decoded: such decoders are large and want
 * the GPU's video engine (DXVA / D3D11 video), which Portals' display
 * drivers do not offer yet; SetCurrentMediaType(RGB32) on such a stream
 * answers MF_E_TOPO_CODEC_NOT_FOUND and logs it. MP4/MKV/ASF containers:
 * MF_E_UNSUPPORTED_BYTESTREAM_TYPE.
 *
 * MFCreateSourceReaderFromURL takes a path or a file:/// URL. ReadSample
 * delivers audio in samples of about 0.1 s and one video frame per sample,
 * with presentation times (100 ns) from the stream's own clock (AVI
 * rate/scale, audio sample count). SetCurrentPosition seeks (VT_I8, 100 ns).
 * Not here: the asynchronous mode (MF_SOURCE_READER_ASYNC_CALLBACK), byte
 * streams, the sink writer, Media Session / topologies.
 */
#include "mfint.h"
#include "codec.h"

#define FIRST_VIDEO 0xFFFFFFFCu
#define FIRST_AUDIO 0xFFFFFFFDu
#define ANY_STREAM  0xFFFFFFFEu
#define MEDIASOURCE 0xFFFFFFFFu
#define RF_ERROR 1
#define RF_ENDOFSTREAM 2
#define RF_CURRENTMEDIATYPECHANGED 0x20
DEFINE_GUID_(MF_SOURCE_READER_ASYNC_CALLBACK_, 0x1e3dbeac, 0xbb43, 0x4c35, 0xb5, 0x07, 0xcd, 0x64, 0x44, 0x64, 0xc9, 0x65);
#define FCC(a, b, c, d) ((u32)(a) | (u32)(b) << 8 | (u32)(c) << 16 | (u32)(d) << 24)

enum { K_AVI = 1, K_WAV, K_MP3 };
enum { C_PCM = 1, C_MP3, C_MJPEG, C_OTHER };

/* ---- the file, through kernel32, with a 64 KB read cache ---- */
#define CACHE 65536
typedef struct { HANDLE h; u64 size; u8 *cache; u64 cpos; u32 clen; } mfile;
static int file_read(void *ctx, u64 off, void *buf, u32 n)
{
    mfile *f = ctx;
    DLLFN(sfp, "kernel32.dll", "SetFilePointerEx", k_SetFilePointerEx);
    DLLFN(rf, "kernel32.dll", "ReadFile", k_ReadFile);
    if (off >= f->size) return 0;
    if (off + n > f->size) n = (u32)(f->size - off);
    if (off >= f->cpos && off + n <= f->cpos + f->clen) { memcpy(buf, f->cache + (off - f->cpos), n); return (int)n; }
    if (n > CACHE / 2) {                                       /* big reads go straight to the file */
        u32 got = 0;
        if (!sfp(f->h, (s64)off, NULL, 0) || !rf(f->h, buf, n, &got, NULL)) return 0;
        return (int)got;
    }
    u32 got = 0;
    if (!sfp(f->h, (s64)off, NULL, 0) || !rf(f->h, f->cache, CACHE, &got, NULL)) { f->clen = 0; return 0; }
    f->cpos = off; f->clen = got;
    if (n > got) n = got;
    memcpy(buf, f->cache, n);
    return (int)n;
}

typedef struct srs {
    int type, codec, selected;
    int out_native, out_float, out_rgb, out_argb;
    /* audio */
    u32 rate, channels, bits, block, avgbytes;
    int src_float;
    u32 chunk, chunk_off;                  /* AVI: next chunk and bytes taken from it */
    u64 pos, end;                          /* WAV/MP3 files: byte range */
    u64 frames_out;                        /* audio frames delivered (timestamps) */
    mp3dec_t *mp3;
    u8 *q; u32 qlen, qcap;                 /* compressed bytes waiting for a whole frame */
    s16 *pcm;
    int eos, started;
    /* video */
    int width, height;
    u32 vrate, vscale, frame;
    u32 handler;
    u8 *vbuf; u32 vcap;
    avi_stream_t *as;
} srs;

typedef struct sr {
    const void *vtbl;
    volatile u32 refs;
    ulock_t lk;
    mfile f;
    int kind, n;
    avi_t avi;
    wav_t wav;
    srs s[AVI_MAX_STREAMS];
    s64 duration;
} sr;

/* ---- reading compressed / PCM bytes of an audio stream ---- */
static u32 src_bytes(sr *r, srs *s, u8 *buf, u32 max)
{
    if (r->kind == K_AVI) {
        u32 done = 0;
        while (done < max && s->chunk < s->as->nchunks) {
            avi_chunk_t *c = &s->as->chunks[s->chunk];
            u32 left = c->size - s->chunk_off, k = max - done < left ? max - done : left;
            if (k) {
                int got = file_read(&r->f, c->off + s->chunk_off, buf + done, k);
                if (got <= 0) { s->chunk = s->as->nchunks; break; }
                done += (u32)got; s->chunk_off += (u32)got;
            }
            if (s->chunk_off >= c->size) { s->chunk++; s->chunk_off = 0; }
        }
        return done;
    }
    if (s->pos >= s->end) return 0;
    u32 k = s->end - s->pos < max ? (u32)(s->end - s->pos) : max;
    int got = file_read(&r->f, s->pos, buf, k);
    if (got <= 0) { s->pos = s->end; return 0; }
    s->pos += (u32)got;
    return (u32)got;
}

/* next MP3 frame into s->pcm; returns samples per channel, 0 at the end */
static int mp3_next(sr *r, srs *s)
{
    for (;;) {
        if (s->qlen < 4096 + 1441) {                             /* keep two frames' worth so sync can check the next header */
            if (s->qcap < 16384) { u8 *n = proc_alloc(16384); if (!n) return 0; if (s->q) { memcpy(n, s->q, s->qlen); proc_free(s->q); } s->q = n; s->qcap = 16384; }
            s->qlen += src_bytes(r, s, s->q + s->qlen, s->qcap - s->qlen);
        }
        if (s->qlen < 4) return 0;
        mp3_hdr_t h;
        int k = mp3_sync(s->q, (int)s->qlen, &h);
        if (k < 0) {                                             /* no frame here: keep the last 3 bytes, read on */
            memmove(s->q, s->q + s->qlen - 3, 3);
            s->qlen = 3;
            u32 more = src_bytes(r, s, s->q + s->qlen, s->qcap - s->qlen);
            if (!more) return 0;
            s->qlen += more;
            continue;
        }
        if ((u32)k + (u32)h.bytes > s->qlen) {                    /* the last frame is cut off */
            u32 more = src_bytes(r, s, s->q + s->qlen, s->qcap - s->qlen);
            if (more) { s->qlen += more; continue; }
            return 0;
        }
        int n = mp3_decode(s->mp3, s->q + k, (int)(s->qlen - (u32)k), s->pcm, &h);
        u32 used = (u32)k + (n ? (u32)h.bytes : 1u);
        memmove(s->q, s->q + used, s->qlen - used);
        s->qlen -= used;
        if (!n) continue;
        if ((u32)h.channels != s->channels || h.rate != s->rate) continue;    /* a stray frame of another stream */
        return n;
    }
}

static float sample_to_float(const u8 *p, u32 bits, int is_float)
{
    if (is_float) { float v; memcpy(&v, p, 4); return v; }
    switch (bits) {
    case 8: return ((int)p[0] - 128) / 128.0f;
    case 16: return (s16)(p[0] | p[1] << 8) / 32768.0f;
    case 24: return (float)((s32)((u32)p[0] << 8 | (u32)p[1] << 16 | (u32)p[2] << 24) >> 8) / 8388608.0f;
    default: return (float)(s32)((u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24) / 2147483648.0f;
    }
}

/* an audio sample of about 0.1 s; NULL at the end */
static HRESULT read_audio(sr *r, srs *s, mfobj **out, s64 *ts)
{
    *out = NULL;
    *ts = (s64)(s->frames_out * 10000000ull / s->rate);
    u32 want = s->rate / 10, ob = s->out_float ? 4 : 2;
    if (want < 1152) want = 1152;
    void *buf = NULL;
    u32 frames = 0;
    HRESULT hr;
    if (s->codec == C_MP3 && !s->out_native) {
        hr = mf_new_buffer((want + 1152) * s->channels * ob, &buf);
        if (FAILED(hr)) return hr;
        u8 *d = mf_buffer_data(buf);
        while (frames < want) {
            int n = mp3_next(r, s);
            if (!n) break;
            u32 cnt = (u32)n * s->channels;
            if (s->out_float) { float *f = (float *)(d + frames * s->channels * 4); for (u32 i = 0; i < cnt; i++) f[i] = s->pcm[i] / 32768.0f; }
            else memcpy(d + frames * s->channels * 2, s->pcm, cnt * 2);
            frames += (u32)n;
        }
        mf_buffer_setlen(buf, frames * s->channels * ob);
    } else if (s->out_native) {                                  /* the stream's own bytes (PCM as it is, or MP3 frames) */
        u32 bytes = s->codec == C_PCM ? want * s->block : 4096;
        hr = mf_new_buffer(bytes, &buf);
        if (FAILED(hr)) return hr;
        u32 got = src_bytes(r, s, mf_buffer_data(buf), bytes);
        if (s->codec == C_PCM) got -= got % s->block;
        mf_buffer_setlen(buf, got);
        frames = s->codec == C_PCM ? got / s->block : got ? (u32)((u64)got * 8 * s->rate / (s->avgbytes ? s->avgbytes * 8 : 1)) : 0;
        if (!got) frames = 0;
    } else {                                                     /* PCM converted to 16-bit or float */
        u8 *raw = proc_alloc(want * s->block);
        if (!raw) return E_OUTOFMEMORY;
        u32 got = src_bytes(r, s, raw, want * s->block);
        frames = got / s->block;
        hr = mf_new_buffer(frames * s->channels * ob + 4, &buf);
        if (FAILED(hr)) { proc_free(raw); return hr; }
        u8 *d = mf_buffer_data(buf);
        u32 bps = s->bits / 8;
        for (u32 i = 0; i < frames * s->channels; i++) {
            float v = sample_to_float(raw + (i / s->channels) * s->block + (i % s->channels) * bps, s->bits, s->src_float);
            if (s->out_float) ((float *)d)[i] = v;
            else { int x = (int)(v * 32768.0f); ((s16 *)d)[i] = (s16)(x > 32767 ? 32767 : x < -32768 ? -32768 : x); }
        }
        proc_free(raw);
        mf_buffer_setlen(buf, frames * s->channels * ob);
    }
    if (!frames) { COM_RELEASE(buf); s->eos = 1; return S_OK; }
    mfobj *smp;
    hr = mf_new_sample(&smp);
    if (FAILED(hr)) { COM_RELEASE(buf); return hr; }
    mf_sample_add(smp, buf, *ts, (s64)((u64)frames * 10000000ull / s->rate));
    COM_RELEASE(buf);
    s->frames_out += frames;
    *out = smp;
    return S_OK;
}

static int warned_jpeg;
static HRESULT read_video(sr *r, srs *s, mfobj **out, s64 *ts)
{
    *out = NULL;
    *ts = (s64)((u64)s->frame * s->vscale * 10000000ull / s->vrate);
    if (s->frame >= s->as->nchunks) { s->eos = 1; return S_OK; }
    avi_chunk_t *c = &s->as->chunks[s->frame];
    u32 size = c->size;
    /* an empty chunk repeats the previous frame: deliver the last non-empty one again */
    u32 fi = s->frame;
    while (!size && fi > 0) { fi--; size = s->as->chunks[fi].size; c = &s->as->chunks[fi]; }
    void *buf = NULL;
    HRESULT hr;
    if (s->out_rgb) {
        u32 stride = (u32)s->width * 4;
        hr = mf_new_buffer(stride * (u32)s->height, &buf);
        if (FAILED(hr)) return hr;
        u8 *d = mf_buffer_data(buf);
        memset(d, 0, stride * (u32)s->height);
        if (size) {
            if (s->vcap < size + 16) { if (s->vbuf) proc_free(s->vbuf); s->vcap = size + 65536; s->vbuf = proc_alloc(s->vcap); if (!s->vbuf) { s->vcap = 0; COM_RELEASE(buf); return E_OUTOFMEMORY; } }
            int got = file_read(&r->f, c->off, s->vbuf, size);
            jpeg_info_t ji;
            int e = got > 0 ? jpeg_decode(s->vbuf, got, d, (int)stride, s->width, s->height, &ji) : -1;
            if (e && !warned_jpeg) { warned_jpeg = 1; m_log("[mf] frame %u: JPEG decode error %d (shown black)\n", s->frame, e); }
        }
        mf_buffer_setlen(buf, stride * (u32)s->height);
    } else {
        hr = mf_new_buffer(size ? size : 1, &buf);
        if (FAILED(hr)) return hr;
        int got = size ? file_read(&r->f, c->off, mf_buffer_data(buf), size) : 0;
        mf_buffer_setlen(buf, got > 0 ? (u32)got : 0);
    }
    mfobj *smp;
    hr = mf_new_sample(&smp);
    if (FAILED(hr)) { COM_RELEASE(buf); return hr; }
    mf_sample_add(smp, buf, *ts, (s64)((u64)s->vscale * 10000000ull / s->vrate));
    COM_RELEASE(buf);
    s->frame++;
    *out = smp;
    return S_OK;
}

static s64 next_time(srs *s)
{
    if (s->type == 'v') return (s64)((u64)s->frame * s->vscale * 10000000ull / s->vrate);
    return (s64)(s->frames_out * 10000000ull / s->rate);
}

/* ---- media types ---- */
static HRESULT make_type(srs *s, int native, mfobj **out)
{
    mfobj *t;
    HRESULT hr = mf_new_type(&t);
    if (FAILED(hr)) return hr;
    if (s->type == 'a') {
        mf_set_guid(t, &MF_MT_MAJOR_TYPE_, &MFMediaType_Audio_);
        mf_set_u32(t, &MF_MT_AUDIO_NUM_CHANNELS_, s->channels);
        mf_set_u32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND_, s->rate);
        if (s->codec == C_MP3 && (native || s->out_native)) {
            mf_set_guid(t, &MF_MT_SUBTYPE_, &MFAudioFormat_MP3_);
            mf_set_u32(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND_, s->avgbytes);
            mf_set_u32(t, &MF_MT_AUDIO_BLOCK_ALIGNMENT_, 1);
        } else {
            int fl = native || s->out_native ? s->src_float : s->out_float;
            u32 bits = native || s->out_native ? s->bits : s->out_float ? 32 : 16;
            u32 block = s->channels * bits / 8;
            mf_set_guid(t, &MF_MT_SUBTYPE_, fl ? &MFAudioFormat_Float_ : &MFAudioFormat_PCM_);
            mf_set_u32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE_, bits);
            mf_set_u32(t, &MF_MT_AUDIO_BLOCK_ALIGNMENT_, block);
            mf_set_u32(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND_, block * s->rate);
            mf_set_u32(t, &MF_MT_ALL_SAMPLES_INDEPENDENT_, 1);
        }
    } else {
        mf_set_guid(t, &MF_MT_MAJOR_TYPE_, &MFMediaType_Video_);
        if (!native && s->out_rgb) {
            mf_set_guid(t, &MF_MT_SUBTYPE_, s->out_argb ? &MFVideoFormat_ARGB32_ : &MFVideoFormat_RGB32_);
            mf_set_u32(t, &MF_MT_DEFAULT_STRIDE_, (u32)s->width * 4);
            mf_set_u32(t, &MF_MT_SAMPLE_SIZE_, (u32)s->width * 4 * (u32)s->height);
            mf_set_u32(t, &MF_MT_FIXED_SIZE_SAMPLES_, 1);
        } else {
            GUID sub = MFVideoFormat_MJPG_;
            if (s->codec != C_MJPEG) sub.Data1 = s->handler;
            mf_set_guid(t, &MF_MT_SUBTYPE_, &sub);
        }
        mf_set_u64(t, &MF_MT_FRAME_SIZE_, (u64)(u32)s->width << 32 | (u32)s->height);
        mf_set_u64(t, &MF_MT_FRAME_RATE_, (u64)s->vrate << 32 | s->vscale);
        mf_set_u64(t, &MF_MT_PIXEL_ASPECT_RATIO_, 1ull << 32 | 1);
        mf_set_u32(t, &MF_MT_INTERLACE_MODE_, 2);                 /* MFVideoInterlace_Progressive */
        mf_set_u32(t, &MF_MT_ALL_SAMPLES_INDEPENDENT_, 1);
    }
    *out = t;
    return S_OK;
}

/* ---- seeking ---- */
static void seek_stream(sr *r, srs *s, s64 t)
{
    s->eos = 0;
    if (t < 0) t = 0;
    if (s->type == 'v') { s->frame = (u32)((u64)t * s->vrate / ((u64)s->vscale * 10000000ull)); return; }
    if (s->mp3) mp3_reset(s->mp3);
    s->qlen = 0;
    u64 frames = (u64)t * s->rate / 10000000ull;
    u64 byte = s->codec == C_PCM ? frames * s->block : (u64)t * s->avgbytes / 10000000ull;
    if (r->kind == K_AVI) {
        u64 acc = 0;
        s->chunk = 0; s->chunk_off = 0;
        while (s->chunk < s->as->nchunks && acc + s->as->chunks[s->chunk].size <= byte) acc += s->as->chunks[s->chunk++].size;
        if (s->chunk < s->as->nchunks) s->chunk_off = (u32)(byte - acc);
        if (s->codec == C_PCM) s->chunk_off -= s->chunk_off % s->block;
    } else {
        u64 base = r->kind == K_WAV ? r->wav.data_off : (u64)s->started;
        s->pos = base + byte;
        if (s->pos > s->end) s->pos = s->end;
    }
    s->frames_out = frames;
}

/* ==== IMFSourceReader ========================================================================= */
static HRESULT WINAPI sr_qi(sr *r, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IMFSourceReader_)) { m_inc(&r->refs); *out = r; return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static u32 WINAPI sr_addref(sr *r) { return m_inc(&r->refs); }
static u32 WINAPI sr_release(sr *r)
{
    u32 n = m_dec(&r->refs);
    if (n) return n;
    for (int i = 0; i < r->n; i++) {
        srs *s = &r->s[i];
        if (s->mp3) mp3_free(s->mp3);
        if (s->q) proc_free(s->q);
        if (s->pcm) proc_free(s->pcm);
        if (s->vbuf) proc_free(s->vbuf);
    }
    if (r->kind == K_AVI) avi_close(&r->avi);
    if (r->f.cache) proc_free(r->f.cache);
    m_close(r->f.h);
    proc_free(r);
    return 0;
}
static int stream_index(sr *r, u32 idx)
{
    if (idx == FIRST_VIDEO || idx == FIRST_AUDIO) {
        for (int i = 0; i < r->n; i++) if (r->s[i].type == (idx == FIRST_VIDEO ? 'v' : 'a')) return i;
        return -1;
    }
    return idx < (u32)r->n ? (int)idx : -1;
}
static HRESULT WINAPI sr_getsel(sr *r, u32 idx, BOOL *sel)
{
    if (!sel) return E_POINTER;
    int i = stream_index(r, idx);
    if (i < 0) return MF_E_INVALIDSTREAMNUMBER;
    *sel = r->s[i].selected;
    return S_OK;
}
static HRESULT WINAPI sr_setsel(sr *r, u32 idx, BOOL sel)
{
    if (idx == ANY_STREAM) { for (int i = 0; i < r->n; i++) r->s[i].selected = sel != 0; return S_OK; }
    int i = stream_index(r, idx);
    if (i < 0) return MF_E_INVALIDSTREAMNUMBER;
    r->s[i].selected = sel != 0;
    return S_OK;
}
static HRESULT WINAPI sr_getnative(sr *r, u32 idx, u32 type_index, mfobj **out)
{
    if (!out) return E_POINTER;
    int i = stream_index(r, idx);
    if (i < 0) return MF_E_INVALIDSTREAMNUMBER;
    if (type_index != 0 && type_index != 0xFFFFFFFFu) return MF_E_NO_MORE_TYPES;   /* one native type; MF_SOURCE_READER_CURRENT_TYPE_INDEX too */
    return make_type(&r->s[i], 1, out);
}
static HRESULT WINAPI sr_getcurrent(sr *r, u32 idx, mfobj **out)
{
    if (!out) return E_POINTER;
    int i = stream_index(r, idx);
    if (i < 0) return MF_E_INVALIDSTREAMNUMBER;
    return make_type(&r->s[i], 0, out);
}
static HRESULT WINAPI sr_setcurrent(sr *r, u32 idx, u32 *reserved, void *type)
{
    (void)reserved;
    if (!type) return E_POINTER;
    int i = stream_index(r, idx);
    if (i < 0) return MF_E_INVALIDSTREAMNUMBER;
    srs *s = &r->s[i];
    GUID major, sub;
    if (!mf_attr_guid(type, &MF_MT_MAJOR_TYPE_, &major) || !mf_attr_guid(type, &MF_MT_SUBTYPE_, &sub)) return MF_E_INVALIDMEDIATYPE;
    ulock(&r->lk);
    HRESULT hr = S_OK;
    if (s->type == 'a') {
        u32 v;
        if (!guid_eq(&major, &MFMediaType_Audio_)) hr = MF_E_INVALIDMEDIATYPE;
        else if ((mf_attr_u32(type, &MF_MT_AUDIO_SAMPLES_PER_SECOND_, &v) && v != s->rate) ||
                 (mf_attr_u32(type, &MF_MT_AUDIO_NUM_CHANNELS_, &v) && v != s->channels)) hr = MF_E_INVALIDMEDIATYPE;   /* no resampling here */
        else if (guid_eq(&sub, &MFAudioFormat_MP3_)) { if (s->codec == C_MP3) s->out_native = 1; else hr = MF_E_INVALIDMEDIATYPE; }
        else if (guid_eq(&sub, &MFAudioFormat_PCM_)) {
            if (mf_attr_u32(type, &MF_MT_AUDIO_BITS_PER_SAMPLE_, &v) && v != 16 && !(s->codec == C_PCM && !s->src_float && v == s->bits)) hr = MF_E_INVALIDMEDIATYPE;
            else { s->out_float = 0; s->out_native = s->codec == C_PCM && !s->src_float && s->bits == 16; }
            if (hr == S_OK && s->codec == C_PCM && !s->src_float && mf_attr_u32(type, &MF_MT_AUDIO_BITS_PER_SAMPLE_, &v) && v == s->bits) s->out_native = 1;
        } else if (guid_eq(&sub, &MFAudioFormat_Float_)) { s->out_float = 1; s->out_native = s->codec == C_PCM && s->src_float; }
        else hr = MF_E_INVALIDMEDIATYPE;
    } else {
        u64 fs;
        if (!guid_eq(&major, &MFMediaType_Video_)) hr = MF_E_INVALIDMEDIATYPE;
        else if (mf_attr_u64(type, &MF_MT_FRAME_SIZE_, &fs) && fs != ((u64)(u32)s->width << 32 | (u32)s->height)) hr = MF_E_INVALIDMEDIATYPE;   /* no scaling */
        else if (guid_eq(&sub, &MFVideoFormat_RGB32_) || guid_eq(&sub, &MFVideoFormat_ARGB32_)) {
            if (s->codec != C_MJPEG) {
                char fc[5] = { (char)s->handler, (char)(s->handler >> 8), (char)(s->handler >> 16), (char)(s->handler >> 24), 0 };
                m_log("[mf] no decoder for '%s' video (Portals decodes Motion JPEG; H.264/HEVC/AV1 need a GPU video decoder, not there yet)\n", fc);
                hr = MF_E_TOPO_CODEC_NOT_FOUND;
            } else { s->out_rgb = 1; s->out_argb = guid_eq(&sub, &MFVideoFormat_ARGB32_); }
        } else {
            GUID nat = MFVideoFormat_MJPG_;
            if (s->codec != C_MJPEG) nat.Data1 = s->handler;
            if (guid_eq(&sub, &nat)) s->out_rgb = 0; else hr = MF_E_INVALIDMEDIATYPE;
        }
    }
    uunlock(&r->lk);
    return hr;
}
static HRESULT WINAPI sr_setpos(sr *r, const GUID *fmt, const PROPVARIANT_M *pv)
{
    if (!fmt || !pv) return E_POINTER;
    if (!guid_eq(fmt, &GUID_NULL_)) return MF_E_UNSUPPORTED_TIME_FORMAT;
    if (pv->vt != VT_I8_) return MF_E_UNSUPPORTED_TIME_FORMAT;
    s64 t = (s64)pv->v.uh;
    ulock(&r->lk);
    for (int i = 0; i < r->n; i++) seek_stream(r, &r->s[i], t);
    uunlock(&r->lk);
    return S_OK;
}
static HRESULT WINAPI sr_read(sr *r, u32 idx, u32 flags, u32 *actual, u32 *sflags, s64 *ts, mfobj **sample)
{
    (void)flags;
    if (!sample) return E_POINTER;                               /* synchronous mode needs it */
    *sample = NULL;
    if (sflags) *sflags = 0;
    ulock(&r->lk);
    int i;
    if (idx == ANY_STREAM) {
        i = -1;
        s64 best = 0;
        for (int k = 0; k < r->n; k++) {
            srs *s = &r->s[k];
            if (!s->selected || s->eos || !s->type) continue;
            s64 t = next_time(s);
            if (i < 0 || t < best) { i = k; best = t; }
        }
        if (i < 0) {                                             /* everything has ended */
            for (int k = 0; k < r->n; k++) if (r->s[k].selected) { i = k; break; }
            if (actual) *actual = (u32)(i < 0 ? 0 : i);
            if (sflags) *sflags = RF_ENDOFSTREAM;
            if (ts) *ts = 0;
            uunlock(&r->lk);
            return S_OK;
        }
    } else {
        i = stream_index(r, idx);
        if (i < 0) { uunlock(&r->lk); return MF_E_INVALIDSTREAMNUMBER; }
        if (!r->s[i].selected) { uunlock(&r->lk); return MF_E_INVALIDREQUEST; }
    }
    srs *s = &r->s[i];
    if (actual) *actual = (u32)i;
    s64 t = 0;
    HRESULT hr = S_OK;
    if (!s->eos) hr = s->type == 'v' ? read_video(r, s, sample, &t) : read_audio(r, s, sample, &t);
    else t = next_time(s);
    if (ts) *ts = t;
    if (FAILED(hr) && sflags) *sflags = RF_ERROR;
    else if (!*sample && sflags) *sflags = RF_ENDOFSTREAM;
    uunlock(&r->lk);
    return hr;
}
static HRESULT WINAPI sr_flush(sr *r, u32 idx) { (void)r; (void)idx; return S_OK; }      /* synchronous: nothing is pending */
static HRESULT WINAPI sr_service(sr *r, u32 idx, const GUID *svc, const IID *iid, void **out) { (void)r; (void)idx; (void)svc; (void)iid; if (out) *out = NULL; return E_NOINTERFACE; }
static HRESULT WINAPI sr_presattr(sr *r, u32 idx, const GUID *key, PROPVARIANT_M *pv)
{
    if (!key || !pv) return E_POINTER;
    memset(pv, 0, sizeof *pv);
    if (idx == MEDIASOURCE) {
        if (guid_eq(key, &MF_PD_DURATION_)) { pv->vt = VT_UI8_; pv->v.uh = (u64)r->duration; return S_OK; }
        if (guid_eq(key, &MF_PD_MIME_TYPE_)) {
            pv->vt = VT_LPWSTR_;
            pv->v.pwsz = m_wdup(r->kind == K_AVI ? "video/avi" : r->kind == K_WAV ? "audio/wav" : "audio/mpeg");
            return S_OK;
        }
        return MF_E_ATTRIBUTENOTFOUND;
    }
    if (stream_index(r, idx) < 0) return MF_E_INVALIDSTREAMNUMBER;
    return MF_E_ATTRIBUTENOTFOUND;
}
static const void *const sr_vtbl[] = {
    sr_qi, sr_addref, sr_release, sr_getsel, sr_setsel, sr_getnative, sr_getcurrent, sr_setcurrent, sr_setpos, sr_read,
    sr_flush, sr_service, sr_presattr,
};

/* ---- opening ---- */
static int is_mjpeg(u32 f)
{
    static const u32 t[] = { FCC('M', 'J', 'P', 'G'), FCC('m', 'j', 'p', 'g'), FCC('A', 'V', 'R', 'n'), FCC('A', 'V', 'D', 'J'),
                             FCC('d', 'm', 'b', '1'), FCC('J', 'P', 'E', 'G'), FCC('j', 'p', 'e', 'g'), FCC('M', 'J', 'P', 'A') };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) if (f == t[i]) return 1;
    return 0;
}

static void setup_audio(srs *s, u16 tag, u32 ch, u32 rate, u32 bits, u32 block, u32 avg)
{
    s->type = 'a';
    s->channels = ch; s->rate = rate; s->bits = bits; s->block = block; s->avgbytes = avg;
    if (tag == 0x55) {
        s->codec = C_MP3;
        s->mp3 = mp3_new();
        s->pcm = proc_alloc(sizeof(s16) * 1152 * 2);
    } else if (tag == 1 || tag == 3) {
        s->codec = C_PCM;
        s->src_float = tag == 3;
        if (!s->block) s->block = ch * bits / 8;
        s->out_native = 1;                                       /* until SetCurrentMediaType asks for something else */
        s->out_float = s->src_float;
    } else s->codec = C_OTHER;
    if (!s->rate) s->rate = 44100;
    if (!s->channels) s->channels = 2;
}

static HRESULT open_reader(const wchar *path, sr **out)
{
    DLLFN(cf, "kernel32.dll", "CreateFileW", k_CreateFileW);
    DLLFN(gs, "kernel32.dll", "GetFileSizeEx", k_GetFileSizeEx);
    if (!cf || !gs) return E_FAIL;
    HANDLE h = cf(path, 0x80000000u /* GENERIC_READ */, 1 /* FILE_SHARE_READ */, NULL, 3 /* OPEN_EXISTING */, 0x80, NULL);
    if (h == INVALID_HANDLE_ || !h) return HRESULT_FROM_WIN32(2);
    sr *r = proc_alloc(sizeof *r);
    if (!r) { m_close(h); return E_OUTOFMEMORY; }
    memset(r, 0, sizeof *r);
    r->vtbl = sr_vtbl; r->refs = 1;
    r->f.h = h;
    s64 size = 0;
    gs(h, &size);
    r->f.size = (u64)size;
    r->f.cache = proc_alloc(CACHE);
    if (!r->f.cache) { sr_release(r); return E_OUTOFMEMORY; }
    u8 hd[16];
    memset(hd, 0, sizeof hd);
    file_read(&r->f, 0, hd, 16);
    if (!memcmp(hd, "RIFF", 4) && !memcmp(hd + 8, "AVI ", 4)) {
        if (avi_open(&r->avi, file_read, &r->f, r->f.size)) { sr_release(r); return MF_E_INVALID_FILE_FORMAT; }
        r->kind = K_AVI;
        int have_v = 0, have_a = 0;
        for (int i = 0; i < r->avi.nstreams; i++) {
            avi_stream_t *a = &r->avi.s[i];
            srs *s = &r->s[i];
            s->as = a;
            if (a->type == 'v') {
                s->type = 'v';
                s->handler = a->compression ? a->compression : a->handler;
                s->codec = is_mjpeg(a->compression) || is_mjpeg(a->handler) ? C_MJPEG : C_OTHER;
                s->width = a->width; s->height = a->height < 0 ? -a->height : a->height;
                s->vrate = a->rate; s->vscale = a->scale;
                if (!have_v) { s->selected = 1; have_v = 1; }
                s64 d = (s64)((u64)a->nchunks * a->scale * 10000000ull / a->rate);
                if (d > r->duration) r->duration = d;
            } else if (a->type == 'a') {
                setup_audio(s, a->tag, a->channels, a->srate, a->bits, a->block, a->avgbytes);
                if (!have_a) { s->selected = 1; have_a = 1; }
                s64 d = s->avgbytes ? (s64)(a->bytes * 10000000ull / s->avgbytes) : 0;
                if (d > r->duration) r->duration = d;
            }
        }
        r->n = r->avi.nstreams;
    } else if (!memcmp(hd, "RIFF", 4) && !memcmp(hd + 8, "WAVE", 4)) {
        if (wav_open(&r->wav, file_read, &r->f, r->f.size)) { sr_release(r); return MF_E_INVALID_FILE_FORMAT; }
        r->kind = K_WAV;
        r->n = 1;
        srs *s = &r->s[0];
        setup_audio(s, r->wav.tag == 0xFFFE ? 1 : r->wav.tag, r->wav.channels, r->wav.rate, r->wav.bits, r->wav.block, r->wav.avgbytes);
        if (r->wav.is_float) { s->src_float = 1; s->out_float = 1; }
        s->pos = r->wav.data_off; s->end = r->wav.data_off + r->wav.data_size;
        s->selected = 1;
        r->duration = s->avgbytes ? (s64)(r->wav.data_size * 10000000ull / s->avgbytes) : 0;
    } else {
        /* an MP3 file? skip an ID3v2 tag, then two frames in a row */
        u64 start = 0;
        if (!memcmp(hd, "ID3", 3)) start = 10 + ((u64)(hd[6] & 127) << 21 | (u64)(hd[7] & 127) << 14 | (u64)(hd[8] & 127) << 7 | (hd[9] & 127));
        u8 *b = proc_alloc(8192);
        int n = b ? file_read(&r->f, start, b, 8192) : 0;
        mp3_hdr_t mh;
        int k = n > 0 ? mp3_sync(b, n, &mh) : -1;
        if (k < 0) {
            if (b) proc_free(b);
            m_log("[mf] not a format Portals can read (AVI with MJPEG/MP3/PCM, WAV, MP3)\n");
            sr_release(r);
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        }
        r->kind = K_MP3;
        r->n = 1;
        srs *s = &r->s[0];
        setup_audio(s, 0x55, (u32)mh.channels, mh.rate, 0, 1, mh.bitrate / 8);
        s->pos = start + (u64)k; s->end = r->f.size;
        s->started = (int)(start + (u64)k);
        s->selected = 1;
        /* duration: a Xing/Info header's frame count, else the size at this bit rate */
        u64 frames = 0;
        int side = mh.lsf ? (mh.channels == 1 ? 9 : 17) : (mh.channels == 1 ? 17 : 32);
        int x = k + 4 + side;
        if (x + 12 <= n && (!memcmp(b + x, "Xing", 4) || !memcmp(b + x, "Info", 4)) && (b[x + 7] & 1))
            frames = (u64)b[x + 8] << 24 | (u64)b[x + 9] << 16 | (u64)b[x + 10] << 8 | b[x + 11];
        r->duration = frames ? (s64)(frames * (u64)mh.samples * 10000000ull / mh.rate) : (s64)((s->end - s->pos) * 10000000ull / (s->avgbytes ? s->avgbytes : 16000));
        proc_free(b);
    }
    *out = r;
    return S_OK;
}

static void url_to_path(const wchar *url, wchar *out, int n)
{
    const wchar *p = url;
    static const char pre[] = "file:";
    int k = 0;
    while (k < 5 && p[k] && (p[k] | 0x20) == pre[k]) k++;
    if (k == 5) { p += 5; while (*p == '/') p++; }
    int i = 0;
    for (; *p && i < n - 1; p++) {
        wchar c = *p;
        if (k == 5 && c == '/') c = '\\';
        if (k == 5 && c == '%' && p[1] && p[2]) {
            int v = 0, ok = 1;
            for (int j = 1; j <= 2; j++) {
                wchar h = p[j];
                v <<= 4;
                if (h >= '0' && h <= '9') v |= h - '0'; else if ((h | 0x20) >= 'a' && (h | 0x20) <= 'f') v |= (h | 0x20) - 'a' + 10; else ok = 0;
            }
            if (ok) { c = (wchar)v; p += 2; }
        }
        out[i++] = c;
    }
    out[i] = 0;
}

static HRESULT WINAPI MFCreateSourceReaderFromURL(const wchar *url, void *attrs, sr **out)
{
    if (!url || !out) return E_POINTER;
    *out = NULL;
    if (!mf_started()) return MF_E_PLATFORM_NOT_INITIALIZED;
    if (attrs) {
        IUnknown *cb = NULL;
        typedef HRESULT (WINAPI *getunk_fn)(void *, const GUID *, const IID *, void **);
        if (SUCCEEDED(((getunk_fn)((*(void *const *const *)attrs)[17]))(attrs, &MF_SOURCE_READER_ASYNC_CALLBACK_, &IID_IUnknown_, (void **)&cb)) && cb) {
            cb->lpVtbl->Release(cb);
            m_log("[mf] the asynchronous source reader is not supported yet\n");
            return E_NOTIMPL;
        }
    }
    wchar path[520];
    url_to_path(url, path, 520);
    sr *r = NULL;
    HRESULT hr = open_reader(path, &r);
    if (FAILED(hr)) { char a[300]; w2a_(path, a, sizeof a); m_log("[mf] MFCreateSourceReaderFromURL(%s): 0x%08x\n", a, (u32)hr); return hr; }
    *out = r;
    return S_OK;
}
static HRESULT WINAPI MFCreateSourceReaderFromByteStream(void *bs, void *attrs, void **out)
{
    (void)bs; (void)attrs;
    if (out) *out = NULL;
    m_log("[mf] MFCreateSourceReaderFromByteStream is not supported yet (use a file URL)\n");
    return E_NOTIMPL;
}
static HRESULT WINAPI MFCreateSourceReaderFromMediaSource(void *src, void *attrs, void **out)
{
    (void)src; (void)attrs;
    if (out) *out = NULL;
    return E_NOTIMPL;
}

#define E(n) { #n, (void *)n }
static const export_t mfreadwrite_exports[] = {
    E(MFCreateSourceReaderFromByteStream), E(MFCreateSourceReaderFromMediaSource), E(MFCreateSourceReaderFromURL), { NULL, NULL }
};
USER_DLL(mfreadwrite, "mfreadwrite.dll", mfreadwrite_exports);
