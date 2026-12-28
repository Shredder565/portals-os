/*
 * w32int.h - shared by the network security DLLs of portals.dll
 * (win32/{crypt32,secur32,bcrypt,winhttp,wininet,urlmon}/user): Win32 types,
 * access to kernel32/advapi32/ws2_32 functions by name (they live in the same
 * portals.dll, but in other files with static functions), wide strings, and
 * the internal interface of crypt32 (root store, certificate contexts) that
 * Schannel and WinHTTP use. Not a Windows header: our own.
 */
#ifndef PORTALS_W32INT_H
#define PORTALS_W32INT_H
#include "../../../net/tls/tls.h"            /* user.h, crypto, x509, tls */

typedef int BOOL;
typedef u32 DWORD;
typedef int LONG;
typedef u16 WORD;
typedef u8 BYTE;
typedef khandle HANDLE;
typedef wchar WCHAR;
typedef uptr ULONG_PTR, DWORD_PTR, SIZE_T;
typedef long HRESULT;
typedef DWORD SECURITY_STATUS;
#define TRUE 1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(s64)-1)

#define ERROR_SUCCESS 0
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_INVALID_DATA 13
#define ERROR_OUTOFMEMORY 14
#define ERROR_NOT_SUPPORTED 50
#define ERROR_INVALID_PARAMETER 87
#define ERROR_CALL_NOT_IMPLEMENTED 120
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_MORE_DATA 234
#define ERROR_NO_MORE_ITEMS 259
#define ERROR_IO_PENDING 997
#define ERROR_NOT_FOUND 1168

static inline void w32_set_error(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static inline u32 w32_get_error(void) { return TEB_LAST_ERROR(teb()); }

/* functions of other built-in DLLs, looked up once */
#define W32_IMPORT(dll, ret, name, args) \
    typedef ret (WINAPI *name##_fn) args; \
    static inline name##_fn imp_##name(void) { \
        static name##_fn f; \
        if (!f) f = (name##_fn)find_export(find_dll(dll), #name); \
        return f; }
W32_IMPORT("kernel32.dll", HANDLE, CreateFileW, (const wchar *, u32, u32, void *, u32, u32, HANDLE))
W32_IMPORT("kernel32.dll", BOOL, ReadFile, (HANDLE, void *, u32, u32 *, void *))
W32_IMPORT("kernel32.dll", BOOL, WriteFile, (HANDLE, const void *, u32, u32 *, void *))
W32_IMPORT("kernel32.dll", u32, GetFileSize, (HANDLE, u32 *))
W32_IMPORT("kernel32.dll", BOOL, CloseHandle, (HANDLE))
W32_IMPORT("kernel32.dll", HANDLE, CreateThread, (void *, size_t, u32 (WINAPI *)(void *), void *, u32, u32 *))
W32_IMPORT("kernel32.dll", u32, WaitForSingleObject, (HANDLE, u32))
W32_IMPORT("kernel32.dll", void, Sleep, (u32))
W32_IMPORT("kernel32.dll", HANDLE, CreateEventW, (void *, BOOL, BOOL, const wchar *))
W32_IMPORT("kernel32.dll", BOOL, SetEvent, (HANDLE))
W32_IMPORT("kernel32.dll", u32, GetTempPathW, (u32, wchar *))
W32_IMPORT("kernel32.dll", BOOL, DeleteFileW, (const wchar *))
W32_IMPORT("advapi32.dll", LONG, RegOpenKeyExW, (HANDLE, const wchar *, u32, u32, HANDLE *))
W32_IMPORT("advapi32.dll", LONG, RegCreateKeyExW, (HANDLE, const wchar *, u32, wchar *, u32, u32, void *, HANDLE *, u32 *))
W32_IMPORT("advapi32.dll", LONG, RegQueryValueExW, (HANDLE, const wchar *, u32 *, u32 *, void *, u32 *))
W32_IMPORT("advapi32.dll", LONG, RegSetValueExW, (HANDLE, const wchar *, u32, u32, const void *, u32))
W32_IMPORT("advapi32.dll", LONG, RegEnumKeyExW, (HANDLE, u32, wchar *, u32 *, u32 *, wchar *, u32 *, void *))
W32_IMPORT("advapi32.dll", LONG, RegEnumValueW, (HANDLE, u32, wchar *, u32 *, u32 *, u32 *, void *, u32 *))
W32_IMPORT("advapi32.dll", LONG, RegDeleteTreeW, (HANDLE, const wchar *))
W32_IMPORT("advapi32.dll", LONG, RegDeleteValueW, (HANDLE, const wchar *))
W32_IMPORT("advapi32.dll", LONG, RegCloseKey, (HANDLE))
#define HKEY_CURRENT_USER  ((HANDLE)(u64)0x80000001)
#define HKEY_LOCAL_MACHINE ((HANDLE)(u64)0x80000002)
#define KEY_READ 0x20019
#define KEY_ALL_ACCESS 0xF003F
#define REG_SZ 1
#define REG_BINARY 3
#define REG_DWORD 4

/* ---- small string helpers ---- */
static inline size_t w_len(const wchar *s) { size_t n = 0; while (s && s[n]) n++; return n; }
static inline int w_ieq(const wchar *a, const char *b)       /* case-insensitive, b ASCII */
{
    for (; *a && *b; a++, b++) {
        int x = *a < 128 ? tolower_(*a) : *a, y = tolower_((u8)*b);
        if (x != y) return 0;
    }
    return !*a && !*b;
}
static inline int w_ieq_n(const wchar *a, const char *b, size_t n)   /* first n characters, case-insensitive */
{
    for (size_t i = 0; i < n; i++) {
        int x = a[i] < 128 ? tolower_(a[i]) : a[i], y = tolower_((u8)b[i]);
        if (x != y) return 0;
    }
    return 1;
}
static inline char *w_to_utf8(const wchar *w, size_t n)      /* allocated; n = (size_t)-1: up to NUL */
{
    if (!w) return NULL;
    if (n == (size_t)-1) n = w_len(w);
    char *s = proc_alloc(n * 3 + 1);
    if (!s) return NULL;
    size_t k = utf16_to_utf8(w, n, s, n * 3);
    s[k] = 0;
    return s;
}
static inline wchar *utf8_to_w(const char *s, size_t n)      /* allocated */
{
    if (!s) return NULL;
    if (n == (size_t)-1) n = strlen(s);
    wchar *w = proc_alloc((n + 1) * 2);
    if (!w) return NULL;
    size_t k = utf8_to_utf16(s, n, w, n);
    w[k] = 0;
    return w;
}
static inline char *str_dup(const char *s) { size_t n = strlen(s); char *d = proc_alloc(n + 1); if (d) memcpy(d, s, n + 1); return d; }

/* ---- crypt32 internals (win32/crypt32/user/crypt32.c) ---- */
const x509_store *crypt32_roots(void);           /* trust anchors: certs.pem + registry Root stores (loaded once) */
void crypt32_roots_changed(void);                /* reload on next use */
const void *crypt32_ctx_new(const u8 *der, size_t len);   /* a PCCERT_CONTEXT (reference count 1) or NULL */
const x509 *crypt32_ctx_x509(const void *ctx);  /* the parsed certificate behind a context */
const void *crypt32_ctx_dup(const void *ctx);   /* one more reference */
void crypt32_ctx_free(const void *ctx);
tls_privkey *crypt32_ctx_key(const void *ctx);   /* its private key if this user has it, to be freed (privkey_free, proc_free); NULL */
int  crypt32_ctx_chain(const void *ctx, x509 **out, int max);         /* it and its issuers (copies), without the root */
void crypt32_ctx_add_extra(const void *ctx, x509 *const *chain, int n);   /* certificates sent with it (for chain building) */
HRESULT crypt32_x509_error_hr(int x509_error);  /* X509_E_* -> CERT_E_* / TRUST_E_* */
SECURITY_STATUS crypt32_x509_error_sec(int x509_error);   /* X509_E_* -> SEC_E_* (Schannel) */
void crypt32_log(const char *fmt, ...);          /* "[crypt32] ..." to the debug log */

#endif
