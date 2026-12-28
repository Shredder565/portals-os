/*
 * keys.c - private keys of the user, and the part of ncrypt.dll that uses them.
 *
 * A key is one file, %APPDATA%\Microsoft\Crypto\Keys\<name>: PKCS #8 (DER), with
 * a security descriptor of its own that lets in this user and SYSTEM and nobody
 * else, administrators included. It is NOT encrypted (there is no DPAPI yet):
 * who starts another system on this computer, or takes the disk out, can read
 * it, and on a FAT system volume the descriptor lives in the registry.
 *
 *   ncrypt.dll: NCryptOpenStorageProvider, OpenKey, SignHash (RSA PKCS #1 v1.5
 *   and PSS, ECDSA as r || s), GetProperty (Algorithm Group, Algorithm Name,
 *   Length, Unique Name), DeleteKey, FreeObject, IsKeyHandle. Private keys are
 *   never exported. No key generation, no decryption.
 */
#include "keys.h"

W32_IMPORT("kernel32.dll", BOOL, CreateDirectoryW, (const wchar *, void *))
W32_IMPORT("kernel32.dll", BOOL, MoveFileExW, (const wchar *, const wchar *, u32))
W32_IMPORT("kernel32.dll", void *, LocalFree, (void *))
W32_IMPORT("advapi32.dll", BOOL, OpenProcessToken, (HANDLE, u32, HANDLE *))
W32_IMPORT("advapi32.dll", BOOL, GetTokenInformation, (HANDLE, u32, void *, u32, u32 *))
W32_IMPORT("advapi32.dll", BOOL, ConvertSidToStringSidW, (const void *, wchar **))
W32_IMPORT("advapi32.dll", BOOL, ConvertStringSecurityDescriptorToSecurityDescriptorW, (const wchar *, u32, void **, u32 *))

const char *env_get(const char *name);           /* src/user/kernel32.c */
typedef struct { u32 nLength; void *lpSecurityDescriptor; BOOL bInheritHandle; } SECATTR;

/* only this user and SYSTEM; inherited by what is made in the folder */
static void *only_me(void)
{
    HANDLE t;
    u8 buf[256];
    u32 n;
    wchar *sid = NULL, s[300];
    void *sd = NULL;
    if (!imp_OpenProcessToken()((HANDLE)~0ull, 8, &t)) return NULL;               /* TOKEN_QUERY */
    if (imp_GetTokenInformation()(t, 1, buf, sizeof buf, &n) && imp_ConvertSidToStringSidW()(*(void **)buf, &sid)) {
        static const char a[] = "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;";
        size_t o = 0;
        for (; a[o]; o++) s[o] = (u8)a[o];
        for (size_t i = 0; sid[i] && o < 290; i++) s[o++] = sid[i];
        s[o++] = ')'; s[o] = 0;
        if (!imp_ConvertStringSecurityDescriptorToSecurityDescriptorW()(s, 1, &sd, NULL)) sd = NULL;
        imp_LocalFree()(sid);
    }
    imp_CloseHandle()(t);
    return sd;
}

static int name_ok(const wchar *n)               /* names come from certificates' properties, too: no paths */
{
    size_t l = w_len(n);
    if (!l || l >= KEY_NAME_MAX) return 0;
    for (size_t i = 0; i < l; i++) if (!((n[i] >= '0' && n[i] <= '9') || (n[i] >= 'A' && n[i] <= 'Z') || (n[i] >= 'a' && n[i] <= 'z') || n[i] == '-')) return 0;
    return 1;
}
/* the path of a key; make: with its folders */
static int key_path(const wchar *name, const char *tail, wchar *out, size_t max, void *sa)
{
    const char *base = env_get("APPDATA");
    char p[400];
    if (!name_ok(name)) return -1;
    if (!base || !*base) base = "C:\\Windows\\ServiceProfiles";                     /* (a process without a user's variables) */
    static const char *const sub[] = { "", "\\Microsoft", "\\Crypto", "\\Keys" };
    int n = 0;
    for (int i = 0; i < 4; i++) {
        n += fmt_snprintf(p + n, sizeof p - (size_t)n, "%s", i ? sub[i] : base);
        if (n >= 330) return -1;
        size_t k = utf8_to_utf16(p, (size_t)n, out, max - 1);
        out[k] = 0;
        if (sa) imp_CreateDirectoryW()(out, i == 3 ? sa : NULL);
    }
    size_t k = w_len(out);
    if (k + w_len(name) + strlen(tail) + 2 > max) return -1;
    out[k++] = '\\';
    for (; *name; name++) out[k++] = *name;
    for (; *tail; tail++) out[k++] = (u8)*tail;
    out[k] = 0;
    return 0;
}

int key_store(const u8 *pkcs8, size_t n, const x509 *cert, wchar name[KEY_NAME_MAX])
{
    u8 h[32];
    char hex[3];
    wchar path[420], tmp[420];
    hash_once(hash_get(HASH_SHA256), cert->spki.p, cert->spki.n, h);
    for (int i = 0; i < 20; i++) { fmt_snprintf(hex, 3, "%02x", h[i]); name[2 * i] = (u8)hex[0]; name[2 * i + 1] = (u8)hex[1]; }
    name[40] = 0;
    void *sd = only_me();
    if (!sd) return -1;                          /* rather no key than one that anybody can read */
    SECATTR sa = { sizeof sa, sd, FALSE };
    int r = -1;
    if (!key_path(name, "", path, 420, &sa) && !key_path(name, "-new", tmp, 420, &sa)) {
        imp_DeleteFileW()(tmp);
        HANDLE f = imp_CreateFileW()(tmp, 0x40000000u, 0, &sa, 1, 0x80, NULL);     /* CREATE_NEW: with our descriptor from the start */
        u32 w = 0;
        if (f && f != INVALID_HANDLE_VALUE) {
            int ok = imp_WriteFile()(f, pkcs8, (u32)n, &w, NULL) && w == n;
            imp_CloseHandle()(f);
            if (ok && imp_MoveFileExW()(tmp, path, 1 | 8)) r = 0;                   /* REPLACE_EXISTING | WRITE_THROUGH */
            else imp_DeleteFileW()(tmp);
        }
    }
    imp_LocalFree()(sd);
    return r;
}

tls_privkey *key_load(const wchar *name)
{
    wchar path[420];
    u8 b[8192];
    u32 n = 0;
    if (key_path(name, "", path, 420, NULL)) return NULL;
    HANDLE f = imp_CreateFileW()(path, 0x80000000u, 1, NULL, 3, 0x80, NULL);
    if (!f || f == INVALID_HANDLE_VALUE) return NULL;
    BOOL ok = imp_ReadFile()(f, b, sizeof b, &n, NULL);
    imp_CloseHandle()(f);
    tls_privkey *k = ok && n < sizeof b ? proc_alloc(sizeof *k) : NULL;
    if (k) { memset(k, 0, sizeof *k); if (privkey_parse(k, b, n)) { proc_free(k); k = NULL; } }
    tls_wipe(b, sizeof b);
    return k;
}
int key_delete(const wchar *name)
{
    wchar path[420];
    return !key_path(name, "", path, 420, NULL) && imp_DeleteFileW()(path) ? 0 : -1;
}

/* ---- ncrypt.dll ---- */
#define NTE_BAD_FLAGS 0x80090009
#define NTE_BAD_KEYSET 0x80090016
#define NTE_BAD_DATA 0x80090005
#define NTE_NO_MEMORY 0x8009000E
#define NTE_INVALID_HANDLE 0x80090026
#define NTE_INVALID_PARAMETER 0x80090027
#define NTE_BUFFER_TOO_SMALL 0x80090028
#define NTE_NOT_SUPPORTED 0x80090029
#define NPROV_MAGIC 0x4E505256u
#define NKEY_MAGIC 0x4E4B4559u
typedef struct { u32 magic; tls_privkey *k; wchar name[KEY_NAME_MAX]; } nobj;
static nobj *obj(u64 h, u32 magic) { nobj *o = (nobj *)h; return h > 0xFFFF && !(h & 7) && o->magic == magic ? o : NULL; }
static u64 new_obj(u32 magic, tls_privkey *k)
{
    nobj *o = proc_alloc(sizeof *o);
    if (!o) return 0;
    memset(o, 0, sizeof *o);
    o->magic = magic; o->k = k;
    return (uptr)o;
}
u64 key_handle(tls_privkey *k) { return new_obj(NKEY_MAGIC, k); }

static u32 WINAPI NCryptFreeObject(uptr h)
{
    nobj *o = obj(h, NKEY_MAGIC);
    if (!o) o = obj(h, NPROV_MAGIC);
    if (!o) return NTE_INVALID_HANDLE;
    o->magic = 0;
    if (o->k) { privkey_free(o->k); proc_free(o->k); }
    proc_free(o);
    return 0;
}
static u32 WINAPI NCryptOpenStorageProvider(uptr *h, const wchar *name, u32 flags)
{
    (void)flags;
    if (!h) return NTE_INVALID_PARAMETER;
    *h = 0;
    if (name && !w_ieq(name, "Microsoft Software Key Storage Provider")) return 0x80090013;        /* NTE_BAD_PROVIDER: smart cards, TPM */
    return (*h = new_obj(NPROV_MAGIC, NULL)) ? 0 : NTE_NO_MEMORY;
}
static u32 WINAPI NCryptOpenKey(uptr prov, uptr *h, const wchar *name, u32 spec, u32 flags)
{
    (void)spec; (void)flags;
    if (!obj(prov, NPROV_MAGIC)) return NTE_INVALID_HANDLE;
    if (!h || !name) return NTE_INVALID_PARAMETER;
    *h = 0;
    tls_privkey *k = key_load(name);
    if (!k) return NTE_BAD_KEYSET;
    if (!(*h = key_handle(k))) { privkey_free(k); proc_free(k); return NTE_NO_MEMORY; }
    memcpy(((nobj *)*h)->name, name, (w_len(name) + 1) * 2);
    return 0;
}
static u32 WINAPI NCryptDeleteKey(uptr h, u32 flags)
{
    (void)flags;
    nobj *o = obj(h, NKEY_MAGIC);
    if (!o) return NTE_INVALID_HANDLE;
    if (!o->name[0] || key_delete(o->name)) return NTE_BAD_KEYSET;
    return NCryptFreeObject(h);
}
static BOOL WINAPI NCryptIsKeyHandle(uptr h) { return obj(h, NKEY_MAGIC) != NULL; }

static int hash_named(const wchar *a) { return !a ? HASH_NONE : w_ieq(a, "SHA1") ? HASH_SHA1 : w_ieq(a, "SHA256") ? HASH_SHA256 : w_ieq(a, "SHA384") ? HASH_SHA384 : w_ieq(a, "SHA512") ? HASH_SHA512 : HASH_NONE; }
static u32 WINAPI NCryptSignHash(uptr h, void *pad, const u8 *hash, u32 hl, u8 *out, u32 cb, u32 *res, u32 flags)
{
    nobj *o = obj(h, NKEY_MAGIC);
    if (!o) return NTE_INVALID_HANDLE;
    if (!hash || !res) return NTE_INVALID_PARAMETER;
    const tls_privkey *k = o->k;
    u32 need = k->type == KEY_EC ? 2 * (u32)ec_size(k->curve) : (u32)k->rsa->bytes;
    *res = need;
    if (!out) return 0;
    if (cb < need) return NTE_BUFFER_TOO_SMALL;
    if (k->type == KEY_EC) {
        if (hl > HASH_MAX) return NTE_INVALID_PARAMETER;
        int id = hl == 48 ? HASH_SHA384 : hl == 64 ? HASH_SHA512 : HASH_SHA256;      /* (for the nonce of RFC 6979) */
        return ecdsa_sign(k->curve, k->ec_priv, hash, hl, id, out, out + need / 2) ? NTE_BAD_DATA : 0;
    }
    if (!pad) return NTE_INVALID_PARAMETER;
    int id = hash_named(*(const wchar *const *)pad);                               /* BCRYPT_PKCS1_PADDING_INFO, BCRYPT_PSS_PADDING_INFO */
    if (id == HASH_NONE) return NTE_NOT_SUPPORTED;
    if (hash_get(id)->size != hl) return NTE_INVALID_PARAMETER;
    if (flags & 2) return rsa_pkcs1_sign(k->rsa, id, hash, out) ? NTE_BAD_DATA : 0;
    if (!(flags & 8)) return NTE_BAD_FLAGS;
    if (*(const u32 *)((const u8 *)pad + 8) != hl) return NTE_NOT_SUPPORTED;         /* a salt as long as the hash */
    return rsa_pss_sign(k->rsa, id, hash, out) ? NTE_BAD_DATA : 0;
}
static u32 WINAPI NCryptGetProperty(uptr h, const wchar *prop, u8 *out, u32 cb, u32 *res, u32 flags)
{
    (void)flags;
    nobj *o = obj(h, NKEY_MAGIC);
    if (!o) return obj(h, NPROV_MAGIC) ? NTE_NOT_SUPPORTED : NTE_INVALID_HANDLE;
    if (!prop || !res) return NTE_INVALID_PARAMETER;
    int ec = o->k->type == KEY_EC, p384 = o->k->curve == EC_P384;
    wchar t[KEY_NAME_MAX];
    const char *s = NULL;
    u32 v, n;
    const void *src;
    if (w_ieq(prop, "Length")) { v = ec ? (p384 ? 384 : 256) : (u32)o->k->rsa->bytes * 8; src = &v; n = 4; }
    else {
        if (w_ieq(prop, "Algorithm Group")) s = ec ? "ECDSA" : "RSA";
        else if (w_ieq(prop, "Algorithm Name")) s = !ec ? "RSA" : p384 ? "ECDSA_P384" : "ECDSA_P256";
        else if ((w_ieq(prop, "Unique Name") || w_ieq(prop, "Name")) && o->name[0]) memcpy(t, o->name, sizeof t);
        else return NTE_NOT_SUPPORTED;
        if (s) { size_t i = 0; for (; s[i]; i++) t[i] = (u8)s[i]; t[i] = 0; }
        src = t; n = (u32)(w_len(t) + 1) * 2;
    }
    *res = n;
    if (!out) return 0;
    if (cb < n) return NTE_BUFFER_TOO_SMALL;
    memcpy(out, src, n);
    return 0;
}
static u32 WINAPI NCryptExportKey(uptr h, uptr key, const wchar *type, void *params, u8 *out, u32 cb, u32 *res, u32 fl) { (void)key; (void)type; (void)params; (void)out; (void)cb; (void)res; (void)fl; return obj(h, NKEY_MAGIC) ? NTE_NOT_SUPPORTED : NTE_INVALID_HANDLE; }

#define E(n) { #n, (void *)n }
static const export_t ncrypt_exports[] = {
    E(NCryptOpenStorageProvider), E(NCryptOpenKey), E(NCryptFreeObject), E(NCryptDeleteKey), E(NCryptIsKeyHandle), E(NCryptSignHash),
    E(NCryptGetProperty), E(NCryptExportKey),
    { NULL, NULL }
};
USER_DLL(ncrypt, "ncrypt.dll", ncrypt_exports);
