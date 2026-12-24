/*
 * ccmp.c - the symmetric side of 802.11 security, on AES from core/net/tls:
 *   AES-CCM (RFC 3610) and CCMP-128 framing (IEEE 802.11 12.5.3),
 *   AES-CMAC (RFC 4493) and BIP-CMAC-128 (12.5.4),
 *   the AES key wrap (RFC 3394) that carries the GTK in EAPOL-Key frames.
 */
#include "ieee80211.h"

static void xor16(u8 *d, const u8 *s) { for (int i = 0; i < 16; i++) d[i] ^= s[i]; }

/* CBC-MAC over B0, the encoded AAD and the message (each zero-padded) */
static void ccm_mac(const aes_key *k, const u8 *nonce, int nl, const u8 *aad, int al, const u8 *m, int len, int M, u8 t[16])
{
    int L = 15 - nl;
    u8 b[16];
    b[0] = (u8)((al ? 0x40 : 0) | ((M - 2) / 2) << 3 | (L - 1));
    memcpy(b + 1, nonce, (size_t)nl);
    for (int i = 0; i < L; i++) b[15 - i] = (u8)((u32)len >> (8 * i));
    aes_encrypt(k, b, t);
    if (al) {
        memset(b, 0, 16);
        b[0] = (u8)(al >> 8); b[1] = (u8)al;                  /* al < 0xFF00 always here */
        int pos = 2;
        for (int i = 0; i < al; i++) {
            b[pos++] = aad[i];
            if (pos == 16) { xor16(t, b); aes_encrypt(k, t, t); memset(b, 0, 16); pos = 0; }
        }
        if (pos) { xor16(t, b); aes_encrypt(k, t, t); }
    }
    for (int i = 0; i < len; i += 16) {
        int n = len - i < 16 ? len - i : 16;
        for (int j = 0; j < n; j++) t[j] ^= m[i + j];
        aes_encrypt(k, t, t);
    }
}

static void ccm_ctr(const aes_key *k, const u8 *nonce, int nl, u32 ctr, u8 s[16])
{
    int L = 15 - nl;
    u8 a[16];
    a[0] = (u8)(L - 1);
    memcpy(a + 1, nonce, (size_t)nl);
    for (int i = 0; i < L; i++) a[15 - i] = (u8)(i < 4 ? ctr >> (8 * i) : 0);
    aes_encrypt(k, a, s);
}

void aes_ccm_seal(const aes_key *k, const u8 *nonce, int nl, const u8 *aad, int al, const u8 *in, int len, u8 *out, int M)
{
    u8 t[16], s[16];
    ccm_mac(k, nonce, nl, aad, al, in, len, M, t);
    for (int i = 0; i < len; i += 16) {
        ccm_ctr(k, nonce, nl, (u32)(i / 16 + 1), s);
        int n = len - i < 16 ? len - i : 16;
        for (int j = 0; j < n; j++) out[i + j] = in[i + j] ^ s[j];
    }
    ccm_ctr(k, nonce, nl, 0, s);
    for (int j = 0; j < M; j++) out[len + j] = t[j] ^ s[j];
}

int aes_ccm_open(const aes_key *k, const u8 *nonce, int nl, const u8 *aad, int al, const u8 *in, int len, u8 *out, int M)
{
    u8 t[16], s[16], d = 0;
    if (len < M) return -1;
    len -= M;
    for (int i = 0; i < len; i += 16) {
        ccm_ctr(k, nonce, nl, (u32)(i / 16 + 1), s);
        int n = len - i < 16 ? len - i : 16;
        for (int j = 0; j < n; j++) out[i + j] = in[i + j] ^ s[j];
    }
    ccm_mac(k, nonce, nl, aad, al, out, len, M, t);
    ccm_ctr(k, nonce, nl, 0, s);
    for (int j = 0; j < M; j++) d |= (u8)(in[len + j] ^ t[j] ^ s[j]);
    if (d) { memset(out, 0, (size_t)len); return -1; }
    return len;
}

/* ---- CMAC -------------------------------------------------------------------- */
static void dbl(u8 *o, const u8 *i)
{
    u8 c = i[0] >> 7;
    for (int k = 0; k < 15; k++) o[k] = (u8)(i[k] << 1 | i[k + 1] >> 7);
    o[15] = (u8)(i[15] << 1) ^ (u8)(c ? 0x87 : 0);
}

void aes_cmac(const aes_key *k, const u8 *data, size_t len, u8 mac[16])
{
    u8 k1[16], k2[16], x[16] = { 0 }, last[16] = { 0 };
    aes_encrypt(k, x, k1);
    dbl(k1, k1);
    dbl(k2, k1);
    size_t n = len ? (len + 15) / 16 : 1;
    int complete = len && len % 16 == 0;
    for (size_t i = 0; i + 1 < n; i++) { xor16(x, data + 16 * i); aes_encrypt(k, x, x); }
    size_t rem = len - 16 * (n - 1);
    if (complete) { memcpy(last, data + 16 * (n - 1), 16); xor16(last, k1); }
    else { if (rem) memcpy(last, data + 16 * (n - 1), rem); last[rem] = 0x80; xor16(last, k2); }
    xor16(x, last);
    aes_encrypt(k, x, mac);
}

/* ---- key wrap ------------------------------------------------------------------- */
int aes_wrap(const aes_key *kek, const u8 *in, int len, u8 *out)
{
    if (len < 16 || len % 8) return -1;
    int n = len / 8;
    u8 b[16];
    memset(out, 0xA6, 8);
    memmove(out + 8, in, (size_t)len);
    for (int j = 0; j < 6; j++)
        for (int i = 1; i <= n; i++) {
            memcpy(b, out, 8);
            memcpy(b + 8, out + 8 * i, 8);
            aes_encrypt(kek, b, b);
            u32 t = (u32)(n * j + i);
            b[7] ^= (u8)t; b[6] ^= (u8)(t >> 8); b[5] ^= (u8)(t >> 16);
            memcpy(out, b, 8);
            memcpy(out + 8 * i, b + 8, 8);
        }
    return len + 8;
}

int aes_unwrap(const aes_key *kek, const u8 *in, int len, u8 *out)
{
    if (len < 24 || len % 8) return -1;
    int n = len / 8 - 1;
    u8 a[8], b[16], d = 0;
    memcpy(a, in, 8);
    memmove(out, in + 8, (size_t)n * 8);
    for (int j = 5; j >= 0; j--)
        for (int i = n; i >= 1; i--) {
            u32 t = (u32)(n * j + i);
            memcpy(b, a, 8);
            b[7] ^= (u8)t; b[6] ^= (u8)(t >> 8); b[5] ^= (u8)(t >> 16);
            memcpy(b + 8, out + 8 * (i - 1), 8);
            aes_decrypt(kek, b, b);
            memcpy(a, b, 8);
            memcpy(out + 8 * (i - 1), b + 8, 8);
        }
    for (int i = 0; i < 8; i++) d |= (u8)(a[i] ^ 0xA6);
    if (d) { memset(out, 0, (size_t)n * 8); return -1; }
    return 0;
}

/* ---- CCMP ------------------------------------------------------------------------ */
/* Additional authenticated data and nonce of a frame (802.11 header at f). */
static int ccmp_aad_nonce(const u8 *f, int hdrlen, u64 pn, u8 *aad, u8 nonce[13])
{
    u16 fc = le16(f);
    int mgmt = (fc & FC_TYPE_MASK) == FC_TYPE_MGMT;
    int qos = !mgmt && (fc & 0x0080);
    int a4 = !mgmt && (fc & (FC_TODS | FC_FROMDS)) == (FC_TODS | FC_FROMDS);
    u16 afc = fc & (u16)~(FC_RETRY | FC_PM | FC_MOREDATA);
    if (!mgmt) afc &= (u16)~0x0070;
    if (qos) afc &= (u16)~FC_ORDER;
    afc |= FC_PROTECTED;
    int n = 0;
    wle16(aad, afc); n = 2;
    memcpy(aad + n, f + 4, 18); n += 18;
    aad[n++] = f[22] & 0x0F; aad[n++] = 0;                    /* fragment number only */
    if (a4) { memcpy(aad + n, f + 24, 6); n += 6; }
    u8 tid = 0;
    if (qos) { tid = f[24 + (a4 ? 6 : 0)] & 0x0F; aad[n++] = tid; aad[n++] = 0; }
    (void)hdrlen;
    nonce[0] = (u8)(tid | (mgmt ? 0x10 : 0));
    memcpy(nonce + 1, f + 10, 6);                             /* A2 */
    for (int i = 0; i < 6; i++) nonce[7 + i] = (u8)(pn >> (8 * (5 - i)));
    return n;
}

int ccmp_encrypt(const aes_key *tk, u8 *f, int len, int hdrlen, u64 pn, int keyid)
{
    u8 aad[32], nonce[13];
    if (len < hdrlen) return -1;
    wle16(f, le16(f) | FC_PROTECTED);
    int al = ccmp_aad_nonce(f, hdrlen, pn, aad, nonce);
    int plen = len - hdrlen;
    memmove(f + hdrlen + 8, f + hdrlen, (size_t)plen);
    u8 *h = f + hdrlen;
    h[0] = (u8)pn; h[1] = (u8)(pn >> 8); h[2] = 0; h[3] = (u8)(0x20 | keyid << 6);
    h[4] = (u8)(pn >> 16); h[5] = (u8)(pn >> 24); h[6] = (u8)(pn >> 32); h[7] = (u8)(pn >> 40);
    aes_ccm_seal(tk, nonce, 13, aad, al, h + 8, plen, h + 8, 8);
    return len + 16;
}

int ccmp_decrypt(const aes_key *tk, u8 *f, int len, int hdrlen, u64 *pn_out)
{
    u8 aad[32], nonce[13];
    if (len < hdrlen + 16) return -1;
    const u8 *h = f + hdrlen;
    if (!(h[3] & 0x20)) return -1;                            /* ExtIV must be set */
    u64 pn = (u64)h[0] | (u64)h[1] << 8 | (u64)h[4] << 16 | (u64)h[5] << 24 | (u64)h[6] << 32 | (u64)h[7] << 40;
    int al = ccmp_aad_nonce(f, hdrlen, pn, aad, nonce);
    int clen = len - hdrlen - 8;
    if (aes_ccm_open(tk, nonce, 13, aad, al, f + hdrlen + 8, clen, f + hdrlen + 8, 8) < 0) return -1;
    memmove(f + hdrlen, f + hdrlen + 8, (size_t)clen - 8);
    if (pn_out) *pn_out = pn;
    return len - 16;
}

/* ---- BIP ------------------------------------------------------------------------- */
static void bip_mic(const aes_key *igtk, const u8 *f, int len, u8 mic[8])
{
    u8 buf[20 + 512], m[16];
    int body = len - 24;
    if (body < 18 || body > 512) { memset(mic, 0, 8); return; }
    wle16(buf, le16(f) & (u16)~(FC_RETRY | FC_PM | FC_MOREDATA));
    memcpy(buf + 2, f + 4, 18);
    memcpy(buf + 20, f + 24, (size_t)body);
    memset(buf + 20 + body - 8, 0, 8);                        /* the MIC field counts as zero */
    aes_cmac(igtk, buf, (size_t)(20 + body), m);
    memcpy(mic, m, 8);
}

int bip_verify(const aes_key *igtk, const u8 *f, int len, u64 *ipn, int *keyid)
{
    if (len < 24 + 18) return 0;
    const u8 *mm = f + len - 18;
    if (mm[0] != IE_MMIE || mm[1] != 16) return 0;
    u8 mic[8];
    bip_mic(igtk, f, len, mic);
    if (keyid) *keyid = le16(mm + 2);
    if (ipn) { *ipn = 0; for (int i = 0; i < 6; i++) *ipn |= (u64)mm[4 + i] << (8 * i); }
    return ct_memeq(mic, mm + 10, 8);
}

void bip_protect(const aes_key *igtk, u8 *f, int *len, u64 ipn, int keyid)
{
    u8 *mm = f + *len;
    mm[0] = IE_MMIE; mm[1] = 16;
    wle16(mm + 2, (u16)keyid);
    for (int i = 0; i < 6; i++) mm[4 + i] = (u8)(ipn >> (8 * i));
    memset(mm + 10, 0, 8);
    *len += 18;
    bip_mic(igtk, f, *len, mm + 10);
}
