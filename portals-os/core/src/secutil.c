/*
 * secutil.c - SIDs, ACLs, security descriptors, SDDL, the access check,
 * inheritance and SHA-256/PBKDF2. See secutil.h. Built into the kernel,
 * into portals.dll (build.sh) and into the host unit tests.
 */
#include "secutil.h"
#ifndef NULL
#define NULL ((void *)0)
#endif

#ifdef SE_HOST
#include <string.h>
#else
void  *memcpy(void *d, const void *s, unsigned long long n);
void  *memmove(void *d, const void *s, unsigned long long n);
void  *memset(void *d, int c, unsigned long long n);
int    memcmp(const void *a, const void *b, unsigned long long n);
unsigned long long strlen(const char *s);
#endif

/* ---- generic mappings ---------------------------------------------------------- */
const se_mapping se_map_file    = { 0x120089, 0x120116, 0x1200A0, 0x1F01FF };
const se_mapping se_map_key     = { 0x20019, 0x20006, 0x20019, 0xF003F };
const se_mapping se_map_process = { 0x20410, 0x20BEA, 0x121001, 0x1FFFFF };
const se_mapping se_map_thread  = { 0x20048, 0x20037, 0x121800, 0x1FFFFF };
const se_mapping se_map_event   = { 0x20001, 0x20002, 0x100000, 0x1F0003 };
const se_mapping se_map_mutex   = { 0x20001, 0x20000, 0x100000, 0x1F0001 };
const se_mapping se_map_sem     = { 0x20001, 0x20002, 0x100000, 0x1F0003 };
const se_mapping se_map_token   = { 0x20008, 0x200E0, 0x20000, 0xF01FF };
const se_mapping se_map_scm     = { 0x20014, 0x20002, 0x20009, 0xF003F };
const se_mapping se_map_service = { 0x2008D, 0x20002, 0x20170, 0xF01FF };
const se_mapping se_map_section = { 0x20005, 0x20002, 0x20008, 0xF001F };

/* ---- well-known SIDs --------------------------------------------------------------- */
#define SID1(a, s0) { 1, 1, 0, 0, 0, 0, 0, a, (s0) & 0xFF, ((s0) >> 8) & 0xFF, 0, 0 }
const u8 se_sid_everyone[]     = SID1(1, 0);
const u8 se_sid_creator_owner[] = SID1(3, 0);
const u8 se_sid_system[]       = SID1(5, 18);
const u8 se_sid_local_service[] = SID1(5, 19);
const u8 se_sid_network_service[] = SID1(5, 20);
const u8 se_sid_auth_users[]   = SID1(5, 11);
const u8 se_sid_interactive[]  = SID1(5, 4);
const u8 se_sid_service[]      = SID1(5, 6);
const u8 se_sid_admins[]       = { 1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x20, 2, 0, 0 };
const u8 se_sid_users[]        = { 1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x21, 2, 0, 0 };

static const struct { const char *alias; const char *sid; } aliases[] = {
    { "SY", "S-1-5-18" }, { "BA", "S-1-5-32-544" }, { "BU", "S-1-5-32-545" }, { "BG", "S-1-5-32-546" },
    { "PU", "S-1-5-32-547" }, { "WD", "S-1-1-0" }, { "AU", "S-1-5-11" }, { "IU", "S-1-5-4" }, { "LS", "S-1-5-19" },
    { "NS", "S-1-5-20" }, { "CO", "S-1-3-0" }, { "CG", "S-1-3-1" }, { "AN", "S-1-5-7" }, { "PS", "S-1-5-10" },
    { "SU", "S-1-5-6" }, { "RC", "S-1-5-12" }, { "NU", "S-1-5-2" }, { "BO", "S-1-5-32-551" }, { "SO", "S-1-5-32-549" },
    { "LW", "S-1-16-4096" }, { "ME", "S-1-16-8192" }, { "MH", "S-1-16-12288" }, { "SI", "S-1-16-16384" },
    { "OW", "S-1-3-4" },
};

u32 se_sid_len(const void *sid) { return 8u + 4u * ((const u8 *)sid)[1]; }
int se_sid_valid(const void *sid, u32 maxlen)
{
    const u8 *s = sid;
    return s && maxlen >= 8 && s[0] == 1 && s[1] <= 15 && se_sid_len(s) <= maxlen;
}
int se_sid_eq(const void *a, const void *b)
{
    if (!a || !b) return 0;
    u32 la = se_sid_len(a);
    return la == se_sid_len(b) && !memcmp(a, b, la);
}

static int is_digit(char c) { return c >= '0' && c <= '9'; }
static u64 num(const char **p, int *ok)
{
    const char *s = *p;
    u64 v = 0;
    int hex = s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
    if (hex) s += 2;
    const char *st = s;
    for (;; s++) {
        char c = *s;
        int d = is_digit(c) ? c - '0' : hex && c >= 'a' && c <= 'f' ? c - 'a' + 10 : hex && c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) break;
        v = v * (hex ? 16 : 10) + (u64)d;
    }
    *ok = s != st;
    *p = s;
    return v;
}

int se_sid_parse(const char *s, se_sid *out, const char **end, int use_aliases)
{
    memset(out, 0, sizeof *out);
    if ((s[0] == 'S' || s[0] == 's') && s[1] == '-') {
        const char *p = s + 2;
        int ok;
        u64 rev = num(&p, &ok);
        if (!ok || rev != 1 || *p != '-') return -1;
        p++;
        u64 auth = num(&p, &ok);
        if (!ok || auth >> 48) return -1;
        out->rev = 1;
        for (int i = 0; i < 6; i++) out->auth[5 - i] = (u8)(auth >> (8 * i));
        while (*p == '-' && is_digit(p[1])) {
            if (out->count >= 15) return -1;
            p++;
            u64 v = num(&p, &ok);
            if (!ok || v > 0xFFFFFFFFull) return -1;
            out->sub[out->count++] = (u32)v;
        }
        if (end) *end = p;
        return 0;
    }
    if (use_aliases && s[0] && s[1]) {
        for (unsigned i = 0; i < sizeof aliases / sizeof aliases[0]; i++)
            if (aliases[i].alias[0] == s[0] && aliases[i].alias[1] == s[1]) {
                se_sid_parse(aliases[i].sid, out, NULL, 0);
                if (end) *end = s + 2;
                return 0;
            }
    }
    return -1;
}

static int put_u64(char *out, u32 max, u32 at, u64 v)
{
    char t[24];
    int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n--) { if (at + 1 < max) out[at] = t[n]; at++; }
    return (int)at;
}
int se_sid_format(const void *sid, char *out, u32 max)
{
    const u8 *s = sid;
    u64 auth = 0;
    for (int i = 0; i < 6; i++) auth = auth << 8 | s[2 + i];
    u32 n = 0;
    const char *pre = "S-1-";
    for (int i = 0; pre[i]; i++) { if (n + 1 < max) out[n] = pre[i]; n++; }
    n = (u32)put_u64(out, max, n, auth);
    for (int i = 0; i < s[1]; i++) {
        u32 v;
        memcpy(&v, s + 8 + 4 * i, 4);
        if (n + 1 < max) out[n] = '-';
        n++;
        n = (u32)put_u64(out, max, n, v);
    }
    if (max) out[n < max ? n : max - 1] = 0;
    return (int)n;
}

int se_sid_build(se_sid *out, u64 authority, int n, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, n);
    memset(out, 0, sizeof *out);
    out->rev = 1;
    out->count = (u8)n;
    for (int i = 0; i < 6; i++) out->auth[5 - i] = (u8)(authority >> (8 * i));
    for (int i = 0; i < n && i < 15; i++) out->sub[i] = __builtin_va_arg(ap, u32);
    __builtin_va_end(ap);
    return 0;
}

const char *se_sid_alias(const void *sid)
{
    char b[96];
    se_sid_format(sid, b, sizeof b);
    for (unsigned i = 0; i < sizeof aliases / sizeof aliases[0]; i++) {
        const char *a = aliases[i].sid, *c = b;
        while (*a && *a == *c) { a++; c++; }
        if (!*a && !*c && aliases[i].alias[0] != 'O') return aliases[i].alias;
    }
    return 0;
}

/* ---- ACLs ---------------------------------------------------------------------------- */
static u16 rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static void wr16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void wr32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

int se_acl_init(void *acl, u32 size)
{
    if (size < 8 || size > 0xFFFF) return -1;
    u8 *a = acl;
    memset(a, 0, 8);
    a[0] = 2;
    wr16(a + 2, (u16)size);
    return 0;
}
u32 se_acl_size(const void *acl) { return rd16((const u8 *)acl + 2); }
int se_acl_count(const void *acl) { return rd16((const u8 *)acl + 4); }
u32 se_acl_used(const void *acl)
{
    const u8 *a = acl;
    u32 off = 8;
    for (int i = 0; i < se_acl_count(a); i++) off += rd16(a + off + 2);
    return off;
}
const u8 *se_acl_ace(const void *acl, int i)
{
    const u8 *a = acl;
    u32 off = 8;
    for (int k = 0; k < i; k++) off += rd16(a + off + 2);
    return a + off;
}
int se_acl_valid(const void *acl, u32 maxlen)
{
    const u8 *a = acl;
    if (!a || maxlen < 8 || (a[0] != 2 && a[0] != 4)) return 0;
    u32 size = se_acl_size(a), off = 8;
    if (size < 8 || size > maxlen) return 0;
    for (int i = 0; i < se_acl_count(a); i++) {
        if (off + 8 > size) return 0;
        u32 as = rd16(a + off + 2);
        if (as < 8 || off + as > size || (as & 3)) return 0;
        u8 t = a[off];
        if ((t == SE_ACE_ALLOWED || t == SE_ACE_DENIED || t == SE_ACE_AUDIT || t == SE_ACE_LABEL) &&
            (as < 16 || !se_sid_valid(a + off + 8, as - 8))) return 0;
        off += as;
    }
    return 1;
}
int se_acl_add(void *acl, u8 type, u8 flags, u32 mask, const void *sid)
{
    u8 *a = acl;
    u32 used = se_acl_used(a), as = 8 + se_sid_len(sid);
    if (used + as > se_acl_size(a)) return -1;
    u8 *e = a + used;
    e[0] = type; e[1] = flags; wr16(e + 2, (u16)as); wr32(e + 4, mask);
    memcpy(e + 8, sid, se_sid_len(sid));
    wr16(a + 4, (u16)(se_acl_count(a) + 1));
    return 0;
}

/* ---- security descriptors ---------------------------------------------------------- */
int se_sd_parse(const void *sd, u32 len, se_sd_view *v)
{
    const u8 *s = sd;
    memset(v, 0, sizeof *v);
    if (!s || len < 20 || s[0] != 1) return -1;
    v->control = rd16(s + 2);
    u32 o = rd32(s + 4), g = rd32(s + 8), sa = rd32(s + 12), da = rd32(s + 16);
    if (o) { if (o >= len || !se_sid_valid(s + o, len - o)) return -1; v->owner = s + o; }
    if (g) { if (g >= len || !se_sid_valid(s + g, len - g)) return -1; v->group = s + g; }
    if ((v->control & SE_SACL_PRESENT) && sa) { if (sa >= len || !se_acl_valid(s + sa, len - sa)) return -1; v->sacl = s + sa; }
    if ((v->control & SE_DACL_PRESENT) && da) { if (da >= len || !se_acl_valid(s + da, len - da)) return -1; v->dacl = s + da; }
    return 0;
}
u32 se_sd_len(const void *sd, u32 maxlen)
{
    se_sd_view v;
    if (se_sd_parse(sd, maxlen, &v)) return 0;
    const u8 *s = sd;
    u32 end = 20;
    if (v.owner && (u32)(v.owner - s) + se_sid_len(v.owner) > end) end = (u32)(v.owner - s) + se_sid_len(v.owner);
    if (v.group && (u32)(v.group - s) + se_sid_len(v.group) > end) end = (u32)(v.group - s) + se_sid_len(v.group);
    if (v.sacl && (u32)(v.sacl - s) + se_acl_size(v.sacl) > end) end = (u32)(v.sacl - s) + se_acl_size(v.sacl);
    if (v.dacl && (u32)(v.dacl - s) + se_acl_size(v.dacl) > end) end = (u32)(v.dacl - s) + se_acl_size(v.dacl);
    return end;
}
u32 se_sd_build(void *out, u32 max, u16 control, const void *owner, const void *group, const void *sacl, const void *dacl)
{
    u32 need = 20, oo = 0, og = 0, os = 0, od = 0;
    if (sacl) { os = need; need += se_acl_used(sacl); }
    if (dacl) { od = need; need += se_acl_used(dacl); }
    if (owner) { oo = need; need += se_sid_len(owner); }
    if (group) { og = need; need += se_sid_len(group); }
    if (need > max || !out) return need;
    u8 *s = out;
    memset(s, 0, 20);
    s[0] = 1;
    control |= SE_SELF_RELATIVE;
    if (sacl) control |= SE_SACL_PRESENT;
    if (dacl) control |= SE_DACL_PRESENT;
    wr16(s + 2, control);
    wr32(s + 4, oo); wr32(s + 8, og); wr32(s + 12, os); wr32(s + 16, od);
    if (sacl) { u32 n = se_acl_used(sacl); memmove(s + os, sacl, n); wr16(s + os + 2, (u16)n); }
    if (dacl) { u32 n = se_acl_used(dacl); memmove(s + od, dacl, n); wr16(s + od + 2, (u16)n); }
    if (owner) memmove(s + oo, owner, se_sid_len(owner));
    if (group) memmove(s + og, group, se_sid_len(group));
    return need;
}
u32 se_sd_merge(const void *old, u32 oldlen, const void *nsd, u32 nlen, u32 info, void *out, u32 max)
{
    se_sd_view a, b;
    if (!old || se_sd_parse(old, oldlen, &a)) memset(&a, 0, sizeof a);
    if (se_sd_parse(nsd, nlen, &b)) return 0;
    const void *owner = info & SE_INFO_OWNER ? b.owner : a.owner;
    const void *group = info & SE_INFO_GROUP ? b.group : a.group;
    const void *dacl = info & SE_INFO_DACL ? b.dacl : a.dacl;
    const void *sacl = info & (SE_INFO_SACL | SE_INFO_LABEL) ? b.sacl : a.sacl;
    u16 c = 0;
    if (info & SE_INFO_DACL) c |= b.control & (SE_DACL_PROTECTED | SE_DACL_AUTO_INHERITED | SE_DACL_DEFAULTED);
    else c |= a.control & (SE_DACL_PROTECTED | SE_DACL_AUTO_INHERITED | SE_DACL_DEFAULTED);
    int dacl_present = info & SE_INFO_DACL ? (b.control & SE_DACL_PRESENT) != 0 : (a.control & SE_DACL_PRESENT) != 0;
    /* a present-but-NULL DACL (everyone allowed) is kept as an empty "present" flag with offset 0 */
    u8 tmp[2048];
    u32 need = se_sd_build(tmp, sizeof tmp, c, owner, group, sacl, dacl);
    if (need > sizeof tmp) return 0;
    if (dacl_present && !dacl) tmp[2] |= SE_DACL_PRESENT;
    if (need <= max && out) memcpy(out, tmp, need);
    return need;
}
u32 se_sd_label(const void *sd, u32 len, u32 *policy)
{
    se_sd_view v;
    if (policy) *policy = SE_LABEL_NW;
    if (!sd || se_sd_parse(sd, len, &v) || !v.sacl) return SE_IL_MEDIUM;
    for (int i = 0; i < se_acl_count(v.sacl); i++) {
        const u8 *e = se_acl_ace(v.sacl, i);
        if (e[0] != SE_ACE_LABEL || (e[1] & SE_IO)) continue;
        const u8 *sid = e + 8;
        if (sid[1] != 1 || sid[7] != 16) continue;
        if (policy) *policy = rd32(e + 4);
        return rd32(sid + 8);
    }
    return SE_IL_MEDIUM;
}

/* ---- SDDL ------------------------------------------------------------------------------ */
static const struct { const char *s; u32 m; } rights[] = {
    { "GA", SE_GENERIC_ALL }, { "GR", SE_GENERIC_READ }, { "GW", SE_GENERIC_WRITE }, { "GX", SE_GENERIC_EXECUTE },
    { "RC", SE_READ_CONTROL }, { "SD", SE_DELETE }, { "WD", SE_WRITE_DAC }, { "WO", SE_WRITE_OWNER },
    { "FA", 0x1F01FF }, { "FR", 0x120089 }, { "FW", 0x120116 }, { "FX", 0x1200A0 },
    { "KA", 0xF003F }, { "KR", 0x20019 }, { "KW", 0x20006 }, { "KX", 0x20019 },
    { "CC", 0x1 }, { "DC", 0x2 }, { "LC", 0x4 }, { "SW", 0x8 }, { "RP", 0x10 }, { "WP", 0x20 }, { "DT", 0x40 },
    { "LO", 0x80 }, { "CR", 0x100 }, { "NW", SE_LABEL_NW }, { "NR", SE_LABEL_NR }, { "NX", SE_LABEL_NX },
};
static const struct { const char *s; u8 f; } aflags[] = {
    { "OI", SE_OI }, { "CI", SE_CI }, { "NP", SE_NP }, { "IO", SE_IO }, { "ID", SE_ID },
};

static int sddl_acl(const char **pp, void *acl, u32 size, const void *owner, u16 *control, int dacl)
{
    const char *p = *pp;
    while (*p == 'P' || *p == 'A' || (p[0] == 'A' && p[1] == 'I') || p[0] == 'A') {
        if (*p == 'P') { *control |= dacl ? SE_DACL_PROTECTED : SE_SACL_PROTECTED; p++; }
        else if (p[0] == 'A' && p[1] == 'R') p += 2;
        else if (p[0] == 'A' && p[1] == 'I') { *control |= dacl ? SE_DACL_AUTO_INHERITED : 0; p += 2; }
        else break;
    }
    if (p[0] == 'N' && p[1] == 'O' && p[2] == '_') {         /* "NO_ACCESS_CONTROL": a NULL DACL */
        while (*p && *p != ':' && *p != '(') p++;
        *pp = p;
        return 1;
    }
    se_acl_init(acl, size);
    while (*p == '(') {
        p++;
        u8 type;
        if (p[0] == 'A' && p[1] == ';') { type = SE_ACE_ALLOWED; p += 1; }
        else if (p[0] == 'D' && p[1] == ';') { type = SE_ACE_DENIED; p += 1; }
        else if (p[0] == 'A' && p[1] == 'U') { type = SE_ACE_AUDIT; p += 2; }
        else if (p[0] == 'M' && p[1] == 'L') { type = SE_ACE_LABEL; p += 2; }
        else return -1;
        if (*p++ != ';') return -1;
        u8 fl = 0;
        while (*p && *p != ';') {
            int hit = 0;
            for (unsigned i = 0; i < sizeof aflags / sizeof aflags[0]; i++)
                if (p[0] == aflags[i].s[0] && p[1] == aflags[i].s[1]) { fl |= aflags[i].f; p += 2; hit = 1; break; }
            if (!hit) {
                if (p[0] == 'S' && p[1] == 'A') { fl |= 0x40; p += 2; }
                else if (p[0] == 'F' && p[1] == 'A') { fl |= 0x80; p += 2; }
                else return -1;
            }
        }
        if (*p++ != ';') return -1;
        u32 mask = 0;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { int ok; mask = (u32)num(&p, &ok); if (!ok) return -1; }
        else if (is_digit(*p)) { int ok; mask = (u32)num(&p, &ok); }
        else while (*p && *p != ';') {
            int hit = 0;
            for (unsigned i = 0; i < sizeof rights / sizeof rights[0]; i++)
                if (p[0] == rights[i].s[0] && p[1] == rights[i].s[1]) { mask |= rights[i].m; p += 2; hit = 1; break; }
            if (!hit) return -1;
        }
        if (*p++ != ';') return -1;
        while (*p && *p != ';') p++;                        /* object GUID: not used */
        if (*p++ != ';') return -1;
        while (*p && *p != ';') p++;                        /* inherited object GUID */
        if (*p++ != ';') return -1;
        se_sid sid;
        const char *e;
        if (p[0] == 'O' && p[1] == 'W' && owner) { memcpy(&sid, owner, se_sid_len(owner)); e = p + 2; }
        else if (se_sid_parse(p, &sid, &e, 1)) return -1;
        p = e;
        if (*p++ != ')') return -1;
        if (se_acl_add(acl, type, fl, mask, &sid)) return -1;
    }
    *pp = p;
    return 0;
}

int se_sddl_to_sd(const char *sddl, const void *owner, void *out, u32 max, u32 *len)
{
    se_sid o, g;
    int have_o = 0, have_g = 0, have_d = 0, have_s = 0, null_dacl = 0;
    u16 control = 0;
    u8 dacl[1024], sacl[256];
    const char *p = sddl;
    while (*p == ' ') p++;
    while (*p) {
        char k = *p;
        if (p[1] != ':') return -1;
        p += 2;
        const char *e;
        switch (k) {
        case 'O':
            if (p[0] == 'O' && p[1] == 'W' && owner) { memcpy(&o, owner, se_sid_len(owner)); p += 2; }
            else { if (se_sid_parse(p, &o, &e, 1)) return -1; p = e; }
            have_o = 1;
            break;
        case 'G':
            if (se_sid_parse(p, &g, &e, 1)) return -1;
            p = e;
            have_g = 1;
            break;
        case 'D': {
            int r = sddl_acl(&p, dacl, sizeof dacl, owner, &control, 1);
            if (r < 0) return -1;
            if (r == 1) null_dacl = 1; else have_d = 1;
            break;
        }
        case 'S':
            if (sddl_acl(&p, sacl, sizeof sacl, owner, &control, 0) < 0) return -1;
            have_s = 1;
            break;
        default: return -1;
        }
        while (*p == ' ') p++;
    }
    u8 tmp[2048];
    u32 need = se_sd_build(tmp, sizeof tmp, control, have_o ? &o : 0, have_g ? &g : 0, have_s ? sacl : 0, have_d ? dacl : 0);
    if (need > sizeof tmp) return -1;
    if (null_dacl) tmp[2] |= SE_DACL_PRESENT;
    if (len) *len = need;
    if (out && need <= max) memcpy(out, tmp, need);
    return 0;
}

typedef struct { char *o; u32 n, max; } sbuf;
static void sb_c(sbuf *b, char c) { if (b->n + 1 < b->max) b->o[b->n] = c; b->n++; }
static void sb_s(sbuf *b, const char *s) { while (*s) sb_c(b, *s++); }
static void sb_hex(sbuf *b, u32 v)
{
    sb_s(b, "0x");
    int started = 0;
    for (int i = 28; i >= 0; i -= 4) {
        int d = (v >> i) & 15;
        if (d || started || i == 0) { sb_c(b, (char)(d < 10 ? '0' + d : 'a' + d - 10)); started = 1; }
    }
}
static void sb_sid(sbuf *b, const void *sid)
{
    const char *a = se_sid_alias(sid);
    if (a) { sb_s(b, a); return; }
    char t[96];
    se_sid_format(sid, t, sizeof t);
    sb_s(b, t);
}
static void sb_acl(sbuf *b, const void *acl, u16 control, int dacl)
{
    if (control & (dacl ? SE_DACL_PROTECTED : SE_SACL_PROTECTED)) sb_c(b, 'P');
    if (dacl && (control & SE_DACL_AUTO_INHERITED)) sb_s(b, "AI");
    if (!acl) { if (dacl) sb_s(b, "NO_ACCESS_CONTROL"); return; }
    for (int i = 0; i < se_acl_count(acl); i++) {
        const u8 *e = se_acl_ace(acl, i);
        sb_c(b, '(');
        sb_s(b, e[0] == SE_ACE_ALLOWED ? "A" : e[0] == SE_ACE_DENIED ? "D" : e[0] == SE_ACE_AUDIT ? "AU" : e[0] == SE_ACE_LABEL ? "ML" : "?");
        sb_c(b, ';');
        for (unsigned k = 0; k < sizeof aflags / sizeof aflags[0]; k++) if (e[1] & aflags[k].f) sb_s(b, aflags[k].s);
        sb_c(b, ';');
        u32 m = rd32(e + 4);
        const char *named = 0;
        static const struct { u32 m; const char *s; } whole[] = {
            { SE_GENERIC_ALL, "GA" }, { SE_GENERIC_READ, "GR" }, { 0x1F01FF, "FA" }, { 0x120089, "FR" }, { 0x120116, "FW" },
            { 0x1200A0, "FX" }, { 0xF003F, "KA" }, { 0x20019, "KR" }, { 0x20006, "KW" }, { SE_GENERIC_READ | SE_GENERIC_EXECUTE, "GRGX" },
        };
        for (unsigned k = 0; k < sizeof whole / sizeof whole[0]; k++) if (whole[k].m == m) named = whole[k].s;
        if (e[0] == SE_ACE_LABEL) { if (m & SE_LABEL_NW) sb_s(b, "NW"); if (m & SE_LABEL_NR) sb_s(b, "NR"); if (m & SE_LABEL_NX) sb_s(b, "NX"); }
        else if (named) sb_s(b, named);
        else sb_hex(b, m);
        sb_s(b, ";;;");
        sb_sid(b, e + 8);
        sb_c(b, ')');
    }
}
int se_sd_to_sddl(const void *sd, u32 len, u32 info, char *out, u32 max)
{
    se_sd_view v;
    if (se_sd_parse(sd, len, &v)) return -1;
    sbuf b = { out, 0, max };
    if ((info & SE_INFO_OWNER) && v.owner) { sb_s(&b, "O:"); sb_sid(&b, v.owner); }
    if ((info & SE_INFO_GROUP) && v.group) { sb_s(&b, "G:"); sb_sid(&b, v.group); }
    if ((info & SE_INFO_DACL) && (v.control & SE_DACL_PRESENT)) { sb_s(&b, "D:"); sb_acl(&b, v.dacl, v.control, 1); }
    if ((info & (SE_INFO_SACL | SE_INFO_LABEL)) && v.sacl) { sb_s(&b, "S:"); sb_acl(&b, v.sacl, v.control, 0); }
    if (max) out[b.n < max ? b.n : max - 1] = 0;
    return (int)b.n;
}

/* ---- the access check ---------------------------------------------------------------- */
u32 se_map_generic(u32 mask, const se_mapping *m)
{
    if (mask & SE_GENERIC_READ) mask |= m->read;
    if (mask & SE_GENERIC_WRITE) mask |= m->write;
    if (mask & SE_GENERIC_EXECUTE) mask |= m->execute;
    if (mask & SE_GENERIC_ALL) mask |= m->all;
    return mask & ~(SE_GENERIC_READ | SE_GENERIC_WRITE | SE_GENERIC_EXECUTE | SE_GENERIC_ALL);
}

int se_token_has(const se_token_view *t, const void *sid, int for_deny)
{
    if (se_sid_eq(t->user, sid)) return 1;
    for (int i = 0; i < t->ngroups; i++) {
        u32 a = t->groups[i].attr;
        if (a & SE_GROUP_INTEGRITY) continue;
        if (!(a & SE_GROUP_ENABLED) && !((a & SE_GROUP_DENY_ONLY) && for_deny)) continue;
        if ((a & SE_GROUP_DENY_ONLY) && !for_deny) continue;
        if (se_sid_eq(t->groups[i].sid, sid)) return 1;
    }
    return 0;
}

u32 se_access_check(const void *sd, u32 sdlen, const se_token_view *t, u32 desired, const se_mapping *m, u32 *granted)
{
    u32 want = se_map_generic(desired, m), all = m->all | SE_ACCESS_SYSTEM_SECURITY;
    int maximum = (want & SE_MAXIMUM_ALLOWED) != 0;
    want &= ~SE_MAXIMUM_ALLOWED;
    u32 got = 0, denied = 0;
    if ((want & SE_ACCESS_SYSTEM_SECURITY) && !(t->privs & (1ull << SE_PRIV_SECURITY))) { if (granted) *granted = 0; return 1314; }
    if (want & SE_ACCESS_SYSTEM_SECURITY) got |= SE_ACCESS_SYSTEM_SECURITY;
    se_sd_view v;
    if (!sd || se_sd_parse(sd, sdlen, &v)) { if (granted) *granted = maximum ? all : want; return sd ? 5 : 0; }
    /* mandatory integrity control: a lower caller may not write (read, execute) up */
    u32 policy, il = se_sd_label(sd, sdlen, &policy), il_block = 0;
    if (t->integrity < il) {
        if (policy & SE_LABEL_NW) il_block |= (m->write & ~m->read & ~m->execute) | SE_WRITE_DAC | SE_WRITE_OWNER | SE_DELETE;
        if (policy & SE_LABEL_NR) il_block |= m->read & ~SE_READ_CONTROL & ~SE_SYNCHRONIZE;
        if (policy & SE_LABEL_NX) il_block |= m->execute & ~SE_READ_CONTROL & ~SE_SYNCHRONIZE;
    }
    if (t->privs & (1ull << SE_PRIV_TAKE_OWNERSHIP)) got |= SE_WRITE_OWNER;
    if (v.owner && se_token_has(t, v.owner, 0)) got |= SE_READ_CONTROL | SE_WRITE_DAC;
    if (!(v.control & SE_DACL_PRESENT) || !v.dacl) got = all;                      /* no DACL: everyone */
    else {
        for (int i = 0; i < se_acl_count(v.dacl); i++) {
            const u8 *e = se_acl_ace(v.dacl, i);
            if (e[1] & SE_IO) continue;
            u32 mask = se_map_generic(rd32(e + 4), m);
            if (e[0] == SE_ACE_ALLOWED) {
                if (se_token_has(t, e + 8, 0)) got |= mask & ~denied;
            } else if (e[0] == SE_ACE_DENIED) {
                if (se_token_has(t, e + 8, 1)) denied |= mask & ~got;
            }
            if (!maximum && (want & ~got) == 0) break;
        }
    }
    got &= ~il_block;
    if (maximum) {
        u32 res = got | want;
        if ((want & ~got) || !got) { if (granted) *granted = 0; return 5; }
        if (granted) *granted = res & got;
        return 0;
    }
    if (want & ~got) { if (granted) *granted = 0; return 5; }
    if (granted) *granted = want;
    return 0;
}

/* ---- inheritance ----------------------------------------------------------------------- */
u32 se_inherit(const void *parent, u32 plen, const void *ex, u32 elen, int is_container, void *out, u32 max)
{
    se_sd_view p, e;
    int have_p = parent && !se_sd_parse(parent, plen, &p);
    int have_e = ex && !se_sd_parse(ex, elen, &e);
    if (!have_p) memset(&p, 0, sizeof p);
    if (!have_e) memset(&e, 0, sizeof e);
    u8 dacl[1536], sacl[256];
    se_acl_init(dacl, sizeof dacl);
    se_acl_init(sacl, sizeof sacl);
    const void *owner = have_e && e.owner ? e.owner : p.owner;
    const void *group = have_e && e.group ? e.group : p.group;
    u16 control = 0;
    int protect = have_e && (e.control & SE_DACL_PROTECTED);
    int null_dacl = 0;
    if (have_e && (e.control & SE_DACL_PRESENT)) {
        if (!e.dacl) null_dacl = 1;
        else for (int i = 0; i < se_acl_count(e.dacl); i++) {
            const u8 *a = se_acl_ace(e.dacl, i);
            if (a[1] & SE_ID) continue;                     /* inherited ones are recomputed */
            if (a[0] == SE_ACE_ALLOWED || a[0] == SE_ACE_DENIED) se_acl_add(dacl, a[0], a[1], rd32(a + 4), a + 8);
        }
        if (protect) control |= SE_DACL_PROTECTED;
    }
    if (!protect && !null_dacl && have_p && p.dacl) {
        for (int i = 0; i < se_acl_count(p.dacl); i++) {
            const u8 *a = se_acl_ace(p.dacl, i);
            u8 f = a[1];
            if (a[0] != SE_ACE_ALLOWED && a[0] != SE_ACE_DENIED) continue;
            if (!(f & (SE_OI | SE_CI))) continue;
            u8 nf;
            if (is_container) {
                if (f & SE_CI) nf = (f & SE_NP) ? 0 : (f & (SE_OI | SE_CI));
                else if (!(f & SE_NP)) nf = SE_IO | SE_OI;      /* OI only: passed on to files */
                else continue;
            } else {
                if (!(f & SE_OI)) continue;
                nf = 0;
            }
            const void *sid = a + 8;
            if (se_sid_eq(sid, se_sid_creator_owner) && owner) {
                if (!(nf & SE_IO)) se_acl_add(dacl, a[0], (u8)((nf & ~(SE_OI | SE_CI)) | SE_ID), rd32(a + 4), owner);
                if (is_container && (nf & (SE_OI | SE_CI))) se_acl_add(dacl, a[0], (u8)(nf | SE_IO | SE_ID), rd32(a + 4), sid);
                continue;
            }
            se_acl_add(dacl, a[0], (u8)(nf | SE_ID), rd32(a + 4), sid);
        }
        control |= SE_DACL_AUTO_INHERITED;
    }
    const void *sacl_src = have_e && e.sacl ? e.sacl : NULL;
    if (sacl_src) for (int i = 0; i < se_acl_count(sacl_src); i++) {
        const u8 *a = se_acl_ace(sacl_src, i);
        se_acl_add(sacl, a[0], a[1], rd32(a + 4), a + 8);
    }
    if (!sacl_src && have_p && p.sacl) for (int i = 0; i < se_acl_count(p.sacl); i++) {     /* inheritable labels */
        const u8 *a = se_acl_ace(p.sacl, i);
        if (a[0] == SE_ACE_LABEL && (a[1] & (is_container ? SE_CI : SE_OI)))
            se_acl_add(sacl, a[0], (u8)((a[1] & (SE_OI | SE_CI)) | SE_ID), rd32(a + 4), a + 8);
    }
    int have_dacl = null_dacl ? 0 : (have_p && (p.control & SE_DACL_PRESENT)) || (have_e && (e.control & SE_DACL_PRESENT));
    u32 need = se_sd_build(out, max, control, owner, group, se_acl_count(sacl) ? sacl : 0, have_dacl ? dacl : 0);
    if (null_dacl && out && need <= max) ((u8 *)out)[2] |= SE_DACL_PRESENT;
    return need;
}

/* ---- SHA-256, HMAC, PBKDF2 --------------------------------------------------------------- */
static const u32 K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(se_sha256 *s, const u8 *b)
{
    u32 w[64], a, bb, c, d, e, f, g, h;
    for (int i = 0; i < 16; i++) w[i] = (u32)b[4 * i] << 24 | (u32)b[4 * i + 1] << 16 | (u32)b[4 * i + 2] << 8 | b[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        u32 s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0]; bb = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (int i = 0; i < 64; i++) {
        u32 t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        u32 t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += bb; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}
void se_sha256_init(se_sha256 *s)
{
    static const u32 iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(s->h, iv, sizeof iv);
    s->len = 0; s->n = 0;
}
void se_sha256_update(se_sha256 *s, const void *d, u32 n)
{
    const u8 *p = d;
    s->len += n;
    while (n) {
        u32 k = 64 - s->n < n ? 64 - s->n : n;
        memcpy(s->buf + s->n, p, k);
        s->n += k; p += k; n -= k;
        if (s->n == 64) { sha_block(s, s->buf); s->n = 0; }
    }
}
void se_sha256_final(se_sha256 *s, u8 out[32])
{
    u64 bits = s->len * 8;
    u8 pad = 0x80, z = 0;
    se_sha256_update(s, &pad, 1);
    while (s->n != 56) se_sha256_update(s, &z, 1);
    u8 l[8];
    for (int i = 0; i < 8; i++) l[i] = (u8)(bits >> (56 - 8 * i));
    se_sha256_update(s, l, 8);
    for (int i = 0; i < 8; i++) { out[4 * i] = (u8)(s->h[i] >> 24); out[4 * i + 1] = (u8)(s->h[i] >> 16); out[4 * i + 2] = (u8)(s->h[i] >> 8); out[4 * i + 3] = (u8)s->h[i]; }
}
void se_hmac_sha256(const u8 *key, u32 klen, const u8 *msg, u32 mlen, u8 out[32])
{
    u8 k[64], t[32];
    se_sha256 s;
    memset(k, 0, 64);
    if (klen > 64) { se_sha256_init(&s); se_sha256_update(&s, key, klen); se_sha256_final(&s, k); }
    else memcpy(k, key, klen);
    for (int i = 0; i < 64; i++) k[i] ^= 0x36;
    se_sha256_init(&s); se_sha256_update(&s, k, 64); se_sha256_update(&s, msg, mlen); se_sha256_final(&s, t);
    for (int i = 0; i < 64; i++) k[i] ^= 0x36 ^ 0x5C;
    se_sha256_init(&s); se_sha256_update(&s, k, 64); se_sha256_update(&s, t, 32); se_sha256_final(&s, out);
}
void se_pbkdf2_sha256(const u8 *pw, u32 pwlen, const u8 *salt, u32 slen, u32 iter, u8 *out, u32 outlen)
{
    u8 msg[128], u[32], acc[32];
    if (slen > 120) slen = 120;
    for (u32 blk = 1; outlen; blk++) {
        memcpy(msg, salt, slen);
        msg[slen] = (u8)(blk >> 24); msg[slen + 1] = (u8)(blk >> 16); msg[slen + 2] = (u8)(blk >> 8); msg[slen + 3] = (u8)blk;
        se_hmac_sha256(pw, pwlen, msg, slen + 4, u);
        memcpy(acc, u, 32);
        for (u32 i = 1; i < iter; i++) {
            se_hmac_sha256(pw, pwlen, u, 32, u);
            for (int k = 0; k < 32; k++) acc[k] ^= u[k];
        }
        u32 n = outlen < 32 ? outlen : 32;
        memcpy(out, acc, n);
        out += n; outlen -= n;
    }
}
